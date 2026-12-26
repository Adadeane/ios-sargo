/*
 * SARGO internal eMMC root device (read-only, polled ADMA2).
 *
 * The Pixel 3a is eMMC 5.1, not UFS: the SDHCI host is sdhci@7c4000
 * (compatible qcom,sdhci-msm-v5, regs 0x7c4000/0x1000 + 0x7c5000/0x1000
 * cmdq, GIC_SPI 641/644, 8-bit bus, HS400/HS200/DDR). The bootloader
 * chain (XBL -> ABL) reads from this eMMC, and fastboot reads partition
 * info from it, so the host is left enabled with clocks and power on.
 * This driver reuses that state: it does NOT reset the host (a reset
 * would drop the power/clock setup ABL left behind), it only sets the
 * bus to 1-bit, the clock to 400 kHz, and runs the standard eMMC init
 * sequence (CMD0 -> CMD1 -> CMD2 -> CMD3 -> CMD9 -> CMD7 -> CMD16)
 * before issuing polled CMD17 single-block reads through the SDHCI
 * ADMA2. It finds one GPT partition by name (boot-arg
 * sdhciroot=, default "userdata") and exposes it as the BSD disk
 * sdhciroot0 (rsdhciroot0), with 512-byte sectors. Root on it with
 * rd=sdhciroot0.
 *
 * Reads use a static 512-byte bounce buffer and a polled ADMA2 transfer.
 * The 25 MHz mode and 400 kHz fallback both require on-device validation.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>

/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern addr64_t kvtophys(vm_offset_t va);
__attribute__((weak)) void sweet_sample_start(void) {}
extern const char *vnode_getname(struct vnode *vp);
extern void vnode_putname(const char *name);

static inline void
sargo_clean_dcache(vm_offset_t va, vm_size_t size)
{
	vm_offset_t line = va & ~63ULL;
	vm_offset_t end = (va + size + 63ULL) & ~63ULL;
	__asm__ volatile("dmb sy" ::: "memory");
	while (line < end) {
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
		line += 64;
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
}

static inline void
sargo_inval_dcache(vm_offset_t va, vm_size_t size)
{
	vm_offset_t line = va & ~63ULL;
	vm_offset_t end = (va + size + 63ULL) & ~63ULL;
	__asm__ volatile("dmb sy" ::: "memory");
	while (line < end) {
		__asm__ volatile("dc ivac, %0" : : "r"(line) : "memory");
		line += 64;
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
}


static inline void
sargo_delay_us(uint64_t us)
{
	uint64_t ticks, end;
	nanoseconds_to_absolutetime(us * 1000ULL, &ticks);
	end = mach_absolute_time() + ticks;
	while (mach_absolute_time() < end) {
		__asm__ volatile("yield" ::: "memory");
	}
}
#define delay(us) sargo_delay_us(us)

/* SDHCI standard register offsets (SD Host Controller spec). */
#define REG_DMA_ADDR        0x00
#define REG_BLOCK_SIZE      0x04
#define REG_BLOCK_COUNT     0x06
#define REG_ARGUMENT        0x08
#define REG_TRANSFER_MODE   0x0c
#define REG_COMMAND         0x0e
#define REG_RESPONSE0       0x10
#define REG_RESPONSE1       0x14
#define REG_RESPONSE2       0x18
#define REG_RESPONSE3       0x1c
#define REG_BUFFER          0x20
#define REG_PRESENT_STATE   0x24
#define REG_HOST_CONTROL    0x28
#define REG_POWER_CONTROL   0x29
#define REG_CLOCK_CONTROL   0x2c
#define REG_TIMEOUT_CONTROL 0x2e
#define REG_SOFTWARE_RESET  0x2f
#define REG_INT_STATUS      0x30    /* normal (low 16) + error (high 16) */
#define REG_INT_STATUS_EN   0x34    /* interrupt status enable (must be set for status bits to latch) */
#define REG_INT_SIGNAL_EN   0x38    /* interrupt signal enable */
#define REG_HOST_CONTROL2   0x3e
#define REG_CAPABILITIES    0x40
#define REG_ADMA_ERROR      0x54
#define REG_ADMA_ADDR_LO    0x58
#define REG_ADMA_ADDR_HI    0x5c
#define SDHCI_CTRL_ADMA64   0x18u

/*
 * SDHCI 64-bit ADMA2 Descriptor (12 bytes, 96-bit).
 * Standard SD Host Controller Specification v3.0 / v4.10 (non-v4_mode).
 * SDCC v5 expects 12-byte descriptors prior to CQE initialization.
 */
struct __attribute__((packed, aligned(4))) sdhci_adma2_desc64 {
	uint16_t cmd;      /* attr: VALID (0x01) | END (0x02) | TRAN (0x20) = 0x0023 */
	uint16_t len;      /* length in bytes: SDHCI_BLOCK = 512 = 0x0200 */
	uint32_t addr_lo;  /* physical buffer address [31:0] */
	uint32_t addr_hi;  /* physical buffer address [63:32] */
};

static struct sdhci_adma2_desc64 ss_adma[2] __attribute__((aligned(64)));
#define REG_CORE_DLL_CONFIG      0x200
#define REG_CORE_VENDOR_SPEC     0x20c
#define REG_CORE_MCI_FIFO_CNT    0x308
#define REG_CORE_MCI_DATA_CNT    0x35c

/* CQHCI & ICE block (separate mapping at 0x7c5000). */
#define CQHCI_CFG                0x08
#define CQHCI_ENABLE             0x01
#define ICE_NONCQ_CRYPTO_PARAMS  0x70
#define ICE_NONCQ_CRYPTO_DUN     0x74
#define CORE_CLK_PWRSAVE    (1u << 1)
#define CORE_HC_MCLK_SEL_DFLT (2u << 8)
#define CORE_HC_MCLK_SEL_MASK (3u << 8)
#define CORE_HC_SELECT_IN_EN   (1u << 18)
#define CORE_HC_SELECT_IN_MASK (7u << 19)
#define CORE_DLL_RST        (1u << 30)
#define CORE_DLL_PDN        (1u << 29)

/* Normal interrupt status bits. */
#define INT_CMD_COMPLETE    0x0001
#define INT_XFER_COMPLETE   0x0002
#define INT_BUF_READ_READY  0x0020
#define INT_ERROR           0x8000
/* Error interrupt status bits. */
#define EINT_CMD_TIMEOUT    0x0001
#define EINT_DATA_TIMEOUT   0x0010

/* Command response types (low 2 bits of the command register). */
#define CMD_RESP_NONE       0x00
#define CMD_RESP_LONG       0x01
#define CMD_RESP_SHORT      0x02
#define CMD_RESP_SHORT_BUSY 0x03
#define CMD_FLAG_CRC        0x08
#define CMD_FLAG_INDEX      0x10
#define CMD_FLAG_DATA       0x20

#define SDHCI_BLOCK         512u
#define SDHCI_BOUNCE_BLOCKS 128u
#define SDHCI_BOUNCE_BYTES  (SDHCI_BLOCK * SDHCI_BOUNCE_BLOCKS)
#define CMD_TIMEOUT_NS      (1ull * NSEC_PER_SEC)
#define INIT_TIMEOUT_NS     (2ull * NSEC_PER_SEC)

static struct {
	vm_offset_t regs;
	vm_offset_t cq_regs;                    /* CQHCI block at 0x7c5000 */
	uint16_t rca;
	uint8_t hostctl;                        /* 0x18 (1-bit ADMA64) or 0x38 (8-bit ADMA64) */
	uint64_t first_block, nblocks;          /* partition, in 512-byte blocks */
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
	const char *fail;                       /* diagnostic: last init step reached */
	uint32_t caps, present;                 /* diagnostic: controller state at init */
	uint16_t clkctl;                        /* diagnostic: clock control after set_clock */
	uint16_t last_nint, last_eint;          /* diagnostic: last interrupt status seen */
	uint32_t last_resp0;                    /* diagnostic: RESPONSE0 of the last command */
	uint32_t last_pres;                     /* diagnostic: PRESENT_STATE at a data timeout */
	uint32_t last_dcnt, last_fcnt;          /* diagnostic: data/FIFO counts at a data timeout */
	const char *data_fail;                  /* diagnostic: which data-phase step failed */
	uint32_t bounce[SDHCI_BOUNCE_BYTES / sizeof(uint32_t)] __attribute__((aligned(64)));
} ss;

static LCK_GRP_DECLARE(sargo_sdhci_grp, "sargo_sdhci");
static LCK_MTX_DECLARE(sargo_sdhci_lock, &sargo_sdhci_grp);

static inline uint8_t
sdhci_rd8(uint32_t off)
{
	return *(volatile uint8_t *)(ss.regs + off);
}

static inline void
sdhci_wr8(uint32_t off, uint8_t v)
{
	*(volatile uint8_t *)(ss.regs + off) = v;
}

static inline uint16_t
sdhci_rd16(uint32_t off)
{
	return *(volatile uint16_t *)(ss.regs + off);
}

static inline void
sdhci_wr16(uint32_t off, uint16_t v)
{
	*(volatile uint16_t *)(ss.regs + off) = v;
}

static inline uint32_t
sdhci_rd32(uint32_t off)
{
	return *(volatile uint32_t *)(ss.regs + off);
}

static inline void
sdhci_wr32(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(ss.regs + off) = v;
}

static inline void
sdhci_set_host_pwr(uint8_t hostctl, uint8_t pwrctl)
{
	sdhci_wr32(REG_HOST_CONTROL, (uint32_t)hostctl | ((uint32_t)pwrctl << 8));
}

static inline void
sdhci_set_clk_timeout_reset(uint16_t clk, uint8_t timeout, uint8_t sw_reset)
{
	sdhci_wr32(REG_CLOCK_CONTROL, (uint32_t)clk | ((uint32_t)timeout << 16) | ((uint32_t)sw_reset << 24));
}

static inline void
sdhci_set_reset(uint8_t sw_reset)
{
	sdhci_set_clk_timeout_reset(ss.clkctl, 0x0e, sw_reset);
}

static inline uint8_t
sdhci_get_reset(void)
{
	return (uint8_t)(sdhci_rd32(REG_CLOCK_CONTROL) >> 24);
}

/*
 * Reset the SDHCI command and data lines. The controller leaves the
 * command line inhibited after a command timeout; without a reset the
 * next command fails with EBUSY and the retry loop is useless (build
 * 10: CMD2 attempt 1 timed out, then attempts 2, 3 and the no-CRC
 * fallback all died with EBUSY). The reset bits are self-clearing;
 * poll for them with a short timeout. This only resets the CMD/DAT
 * lines, not the host, so the clock and power ABL left behind are
 * untouched.
 */
static void
sdhci_reset_cmd_data(void)
{
	uint64_t deadline;
	sdhci_set_reset(0x06);        /* reset CMD + DAT lines without killing clock */
	nanoseconds_to_absolutetime(100000000ULL, &deadline);
	deadline += mach_absolute_time();
	while (sdhci_get_reset() & 0x06) {
		if (mach_absolute_time() > deadline) {
			break;
		}
		delay(10);
	}
	sdhci_set_reset(0x00);
}

/*
 * Set the SD clock to hz. SDCLK = base / (2 * divider); divider 0 means
 * the base clock. On Qualcomm SDCC v5, the host base clock from GCC PLL
 * is 200 MHz if the Capabilities register does not declare one.
 * Returns 0 on success, or ETIMEDOUT if internal clock fails to stabilise.
 */
static int
sdhci_set_clock(uint32_t hz)
{
	uint32_t caps = sdhci_rd32(REG_CAPABILITIES);
	uint32_t base_mhz = (caps >> 8) & 0xff;
	uint32_t div;
	uint16_t clk;
	uint64_t deadline;

	if (base_mhz < 10 || base_mhz > 500) {
		base_mhz = 200; /* Qualcomm SDCC v5 base clock is 200 MHz */
	}
	div = (uint32_t)(((uint64_t)base_mhz * 1000000ull + (2ull * hz) - 1) / (2ull * hz));
	if (div == 0) {
		div = 1;
	}
	if (div > 1023) {
		div = 1023;
	}
	uint32_t cur_clk = sdhci_rd32(REG_CLOCK_CONTROL) & 0xffff;
	if (hz == 400000 && (cur_clk & 0x7u) == 0x7u) {
		ss.clkctl = (uint16_t)cur_clk;
		printf("SARGO SDHCI: keeping ABL clkctl 0x%04x (already running)\n", ss.clkctl);
		return 0;
	}
	/* SD clock off, internal clock on with the new divider. Preserving timeout 0x0e. */
	clk = (uint16_t)(((div & 0xff) << 8) | (((div >> 8) & 0x3) << 6) | 0x1);
	printf("SARGO SDHCI: set_clock hz=%u base=%uMHz div=%u clk=0x%04x\n", hz, base_mhz, div, clk);
	sdhci_set_clk_timeout_reset(clk, 0x0e, 0x00);
	printf("SARGO SDHCI: clkctl after wr=0x%08x t0=%llu\n",
	    sdhci_rd32(REG_CLOCK_CONTROL), (unsigned long long)mach_absolute_time());
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	for (int spin = 0; !(sdhci_rd32(REG_CLOCK_CONTROL) & 0x2); spin++) {
		if (mach_absolute_time() > deadline || spin > 200000) {
			printf("SARGO SDHCI: internal clock never stabilised (div %u spin %d t=%llu clkctl=0x%08x)\n",
			    div, spin, (unsigned long long)mach_absolute_time(), sdhci_rd32(REG_CLOCK_CONTROL));
			return ETIMEDOUT;
		}
		delay(10);
	}
	printf("SARGO SDHCI: internal clock stable, enabling SDCLK (t1=%llu)\n",
	    (unsigned long long)mach_absolute_time());
	clk |= 0x4;      /* SD clock enable */
	sdhci_set_clk_timeout_reset(clk, 0x0e, 0x00);
	printf("SARGO SDHCI: SDCLK write done, settling 2ms\n");
	delay(2000);     /* 2 ms settle */
	ss.clkctl = clk;
	printf("SARGO SDHCI: clock %u Hz (base %u MHz, divider %u, clkctl 0x%04x)\n",
	    (uint32_t)((uint64_t)base_mhz * 1000000ull / (2ull * div)), base_mhz, div, ss.clkctl);
	return 0;
}

/*
 * Issue one MMC command. flags is the low byte of the command register
 * (response type | CRC | index | data). If data is set, one 512-byte
 * block is read into ss.bounce. resp, if given, receives the response
 * words (resp[0] = RESPONSE0). Returns 0 or an errno.
 */
static int
sdhci_cmd(uint8_t idx, uint32_t arg, uint8_t flags, int data, uint32_t *resp)
{
	uint64_t deadline;
	uint16_t nint, eint;
	int error = 0;

	ss.data_fail = NULL;

	/* Wait until the command line is free, and the data line for data or busy commands. */
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	while (sdhci_rd32(REG_PRESENT_STATE) & ((data || (flags & 0x03) == CMD_RESP_SHORT_BUSY) ? 0x3u : 0x1u)) {
		if (mach_absolute_time() > deadline) {
			printf("SARGO SDHCI: CMD%u: command/data line busy (pres 0x%08x)\n",
			    idx, sdhci_rd32(REG_PRESENT_STATE));
			sdhci_reset_cmd_data();
			return EBUSY;
		}
		delay(10);
	}

	/* Block Size (0x04) and Block Count (0x06) form a single 32-bit
	 * register; Transfer Mode (0x0c) and Command (0x0e) form another.
	 * On the Qualcomm 32-bit AHB bus, separate 16-bit writes to the
	 * two halves can wipe the other half back to 0, so both pairs
	 * must be written as single atomic 32-bit dwords. */
	if (data) {
		uint32_t xfer_bytes = (uint32_t)data * SDHCI_BLOCK;
		/* Reset the DAT line state machine and FIFO (SDHCI 2.2.13) atomically
		 * without wiping the SD clock! */
		sdhci_set_reset(0x04);        /* SW_RESET_DAT */
		nanoseconds_to_absolutetime(100000000ULL, &deadline);
		deadline += mach_absolute_time();
		while (sdhci_get_reset() & 0x04) {
			if (mach_absolute_time() > deadline) {
				break;
			}
			delay(10);
		}
		sdhci_set_reset(0x00);
		sdhci_wr32(REG_BLOCK_SIZE, ((uint32_t)data << 16) | SDHCI_BLOCK);

		/* Configure 64-bit ADMA2 with current bus width (0x18 = 1-bit, 0x38 = 8-bit) */
		sdhci_set_host_pwr(ss.hostctl ? ss.hostctl : 0x18, 0x0f);

		/* Populate 64-bit ADMA2 descriptor table */
		uint64_t bounce_phys = (uint64_t)kvtophys((vm_offset_t)ss.bounce);
		uint64_t desc_phys = (uint64_t)kvtophys((vm_offset_t)ss_adma);

		memset(ss_adma, 0, sizeof(ss_adma));
		ss_adma[0].cmd = 0x0023u; /* ADMA2_TRAN_VALID (0x21) | ADMA2_END (0x02) */
		/* In ADMA2, length 0 means 65536 bytes (128 * 512) */
		ss_adma[0].len = (xfer_bytes >= 65536u) ? 0u : (uint16_t)xfer_bytes;
		ss_adma[0].addr_lo = (uint32_t)(bounce_phys & 0xffffffffu);
		ss_adma[0].addr_hi = (uint32_t)(bounce_phys >> 32);

		ss_adma[1].cmd = 0x0003u; /* ADMA2_NOP_END_VALID */
		ss_adma[1].len = 0;
		ss_adma[1].addr_lo = 0;
		ss_adma[1].addr_hi = 0;

		/* Flush descriptor to RAM and invalidate bounce buffer */
		sargo_clean_dcache((vm_offset_t)ss_adma, sizeof(ss_adma));
		sargo_inval_dcache((vm_offset_t)ss.bounce, xfer_bytes);

		/* Program 64-bit ADMA descriptor table pointer */
		sdhci_wr32(REG_ADMA_ADDR_LO, (uint32_t)(desc_phys & 0xffffffffu));
		sdhci_wr32(REG_ADMA_ADDR_HI, (uint32_t)(desc_phys >> 32));
	}
	sdhci_wr32(REG_INT_STATUS, 0xffffffffu);        /* clear stale status */
	sdhci_wr32(REG_ARGUMENT, arg);
	/* Transfer Mode:
	 *   data == 1 (CMD17): DMA (0x01) | BLKCNT_EN (0x02) | READ (0x10) = 0x0013
	 *   data >  1 (CMD18): DMA (0x01) | BLKCNT_EN (0x02) | AUTO_CMD12 (0x04) | READ (0x10) | MULTI (0x20) = 0x0037
	 */
	sdhci_wr32(REG_TRANSFER_MODE,
	    ((((uint32_t)idx << 8) | flags) << 16) | (data > 1 ? 0x0037u : (data ? 0x0013u : 0x0000u)));
	__builtin_arm_dsb(0xf);

	/* Wait for command complete or an error. */
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	for (;;) {
		uint32_t st = sdhci_rd32(REG_INT_STATUS);
		nint = (uint16_t)(st & 0xffff);
		eint = (uint16_t)(st >> 16);
		if (nint & INT_CMD_COMPLETE) {
			break;
		}
		if (eint || (nint & INT_ERROR)) {
			error = (eint & EINT_CMD_TIMEOUT) ? ETIMEDOUT : EIO;
			printf("SARGO SDHCI: CMD%u: error nint 0x%04x eint 0x%04x\n",
			    idx, nint, eint);
			ss.data_fail = "cmd-err";
			goto out;
		}
		if (mach_absolute_time() > deadline) {
			printf("SARGO SDHCI: CMD%u: command complete timeout\n", idx);
			error = ETIMEDOUT;
			ss.data_fail = "cmd-timeout";
			goto out;
		}
		delay(10);
	}

	if (resp) {
		resp[0] = sdhci_rd32(REG_RESPONSE0);
		resp[1] = sdhci_rd32(REG_RESPONSE1);
		resp[2] = sdhci_rd32(REG_RESPONSE2);
		resp[3] = sdhci_rd32(REG_RESPONSE3);
		ss.last_resp0 = resp[0];
	}

	/* R1 error flags. R3 (CMD1) and R6 (CMD3) carry no R1 error bits. */
	if (resp && ((flags & 0x03) == CMD_RESP_SHORT ||
	    (flags & 0x03) == CMD_RESP_SHORT_BUSY) &&
	    idx != 1 && idx != 3 && (resp[0] & 0xfff80000u)) {
		printf("SARGO SDHCI: CMD%u: card status error 0x%08x\n", idx, resp[0]);
		error = EIO;
		goto out;
	}

	/* R1b commands hold DAT0 busy after command-complete. Wait for the
	 * controller's transfer-complete event before issuing another command. */
	if (resp && idx == 6 && (resp[0] & (1u << 7))) {
		printf("SARGO SDHCI: CMD6 switch error, card status 0x%08x\n", resp[0]);
		error = EIO;
		goto out;
	}
	if (!data && (flags & 0x03) != CMD_RESP_SHORT_BUSY) {
		goto out;
	}

	/* W1C: clear command-complete status ONLY. */
	sdhci_wr32(REG_INT_STATUS, INT_CMD_COMPLETE);

	/* Wait for data transfer or R1b busy completion, or an error. */
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	for (;;) {
		uint32_t st = sdhci_rd32(REG_INT_STATUS);
		nint = (uint16_t)(st & 0xffff);
		eint = (uint16_t)(st >> 16);

		if (nint & INT_XFER_COMPLETE) {
			if (data) {
				/* ADMA2 has finished writing the bounce buffer. */
				sargo_inval_dcache((vm_offset_t)ss.bounce, (uint32_t)data * SDHCI_BLOCK);
				__builtin_arm_dsb(0xf);
			}
			sdhci_wr32(REG_INT_STATUS, INT_XFER_COMPLETE);
			break;
		}

		if (eint || (nint & INT_ERROR)) {
			uint32_t adma_err = sdhci_rd32(REG_ADMA_ERROR);
			error = (eint & EINT_DATA_TIMEOUT) ? ETIMEDOUT : EIO;
			printf("SARGO SDHCI: CMD%u: data error nint 0x%04x eint 0x%04x adma_err 0x%08x\n",
			    idx, nint, eint, adma_err);
			ss.data_fail = "adma-err";
			sdhci_set_reset(0x04);        /* reset DAT line */
			goto out;
		}

		if (mach_absolute_time() > deadline) {
			uint32_t pres = sdhci_rd32(REG_PRESENT_STATE);
			uint32_t fcnt = sdhci_rd32(REG_CORE_MCI_FIFO_CNT) & 0xffff;
			uint32_t adma_err = sdhci_rd32(REG_ADMA_ERROR);
			printf("SARGO SDHCI: CMD%u: transfer timeout (pres 0x%08x fcnt %u adma_err 0x%08x)\n",
			    idx, pres, fcnt, adma_err);
			ss.last_pres = pres;
			ss.last_dcnt = sdhci_rd32(REG_CORE_MCI_DATA_CNT) & 0xffff;
			ss.last_fcnt = fcnt;
			error = ETIMEDOUT;
			ss.data_fail = "xfer-timeout";
			sdhci_set_reset(0x04);        /* reset DAT line */
			goto out;
		}
		delay(10);
	}
out:
	ss.last_nint = nint;
	ss.last_eint = eint;
	if (error) {
		sdhci_reset_cmd_data();
	}
	sdhci_wr32(REG_INT_STATUS, 0xffffffffu);        /* clear for the next command */
	return error;
}

/* Read nblks (1..SDHCI_BOUNCE_BLOCKS) 512-byte blocks at lba into ss.bounce. */
static int
sdhci_read_blocks(uint64_t lba, uint32_t nblks)
{
	uint32_t resp[4];
	if (lba > UINT32_MAX || nblks == 0 || nblks > SDHCI_BOUNCE_BLOCKS) {
		return EINVAL;
	}
	uint8_t cmd = (nblks > 1) ? 18 : 17;
	return sdhci_cmd(cmd, (uint32_t)lba,
	    CMD_RESP_SHORT | CMD_FLAG_CRC | CMD_FLAG_INDEX | CMD_FLAG_DATA, (int)nblks, resp);
}

/* CMD17: read one 512-byte block at lba into the bounce buffer. */
static int
sdhci_read_block(uint64_t lba)
{
	return sdhci_read_blocks(lba, 1);
}

/* Standard eMMC init: CMD0 -> CMD1 -> CMD2 -> CMD3 -> CMD9 -> CMD7 -> CMD16. */
static int
sdhci_init_card(void)
{
	uint32_t resp[4];
	uint32_t caps, present;
	uint32_t host_pwr, clk_timeout;
	int error;

	/* Log the state ABL left behind; the first boot log is the only
	 * way to learn it. */
	ss.fail = "caps";
	caps = sdhci_rd32(REG_CAPABILITIES);
	present = sdhci_rd32(REG_PRESENT_STATE);
	host_pwr = sdhci_rd32(REG_HOST_CONTROL);
	clk_timeout = sdhci_rd32(REG_CLOCK_CONTROL);
	ss.caps = caps;
	ss.present = present;
	ss.clkctl = (uint16_t)(clk_timeout & 0xffff);

	printf("SARGO SDHCI: caps 0x%08x clkctl 0x%04x pwr 0x%02x hostctl 0x%02x present 0x%08x\n",
	    caps, ss.clkctl, (uint8_t)(host_pwr >> 8), (uint8_t)host_pwr, present);

	/* Enable the interrupt status bits we poll. */
	sdhci_wr32(REG_INT_STATUS_EN, 0xffffffffu);
	sdhci_wr32(REG_INT_SIGNAL_EN, 0);  /* polled driver: do not raise unhandled IRQs */

	/* 1-bit bus, 64-bit ADMA2 (0x18), power on 3.3V: 32-bit atomic writes! */
	ss.hostctl = 0x18;
	sdhci_set_host_pwr(ss.hostctl, 0x0f);
	sdhci_wr32(0x3c, 0x00000000u); /* clear Auto CMD Status and HOST_CONTROL2 */
	sdhci_wr32(REG_INT_STATUS, 0xffffffffu);

	/* Drain any residual buffer words left over from ABL. */
	sdhci_reset_cmd_data();
	for (int i = 0; i < 512; i++) {
		if (!(sdhci_rd32(REG_PRESENT_STATE) & 0x0800)) {
			break;
		}
		(void)sdhci_rd32(REG_BUFFER);
	}

	ss.fail = "cqhci";
	if (ss.cq_regs) {
		uint32_t cq_cfg = *(volatile uint32_t *)(ss.cq_regs + CQHCI_CFG);
		if (cq_cfg & CQHCI_ENABLE) {
			*(volatile uint32_t *)(ss.cq_regs + CQHCI_CFG) =
			    cq_cfg & ~CQHCI_ENABLE;
			printf("SARGO SDHCI: CQHCI disabled (was 0x%08x)\n", cq_cfg);
		}
	}
	ss.fail = "vendor";
	{
		uint32_t vspec = sdhci_rd32(REG_CORE_VENDOR_SPEC);
		vspec &= ~CORE_CLK_PWRSAVE;
		vspec &= ~CORE_HC_SELECT_IN_EN;
		vspec &= ~CORE_HC_SELECT_IN_MASK;
		vspec = (vspec & ~CORE_HC_MCLK_SEL_MASK) | CORE_HC_MCLK_SEL_DFLT;
		sdhci_wr32(REG_CORE_VENDOR_SPEC, vspec);
		printf("SARGO SDHCI: vendor spec 0x%08x\n",
		    sdhci_rd32(REG_CORE_VENDOR_SPEC));
	}

	/* Power down DLL for SDR operation */
	sdhci_wr32(REG_CORE_DLL_CONFIG, CORE_DLL_RST | CORE_DLL_PDN);

	/* Bypass Qualcomm Inline Crypto Engine (ICE) in cq_regs (0x7c5000) */
	if (ss.cq_regs) {
		*(volatile uint32_t *)(ss.cq_regs + ICE_NONCQ_CRYPTO_PARAMS) = 0x00000000u;
		*(volatile uint32_t *)(ss.cq_regs + ICE_NONCQ_CRYPTO_DUN) = 0x00000000u;
		sdhci_wr32(0x260, sdhci_rd32(0x260) | (1u << 15)); /* DISABLE_CRYPTO */
		__builtin_arm_dsb(0xf);
		printf("SARGO SDHCI: ICE bypassed in cq_regs\n");
	}

	ss.fail = "clock";
	error = sdhci_set_clock(400000);
	if (error) {
		return error;
	}

	/* CMD0: reset the card to idle. No response. */
	ss.fail = "CMD0";
	error = sdhci_cmd(0, 0, CMD_RESP_NONE, 0, NULL);
	if (error) {
		return error;
	}
	delay(1000);                                    /* 1 ms */

	/* CMD1: poll the OCR until the card is ready (busy bit set). */
	ss.fail = "CMD1";
	{
		uint64_t deadline;
		nanoseconds_to_absolutetime(INIT_TIMEOUT_NS, &deadline);
		deadline += mach_absolute_time();
		for (;;) {
			error = sdhci_cmd(1, 0x40ff8080u, CMD_RESP_SHORT, 0, resp);
			if (error) {
				return error;
			}
			if (resp[0] & 0x80000000u) {
				break;
			}
			if (mach_absolute_time() > deadline) {
				printf("SARGO SDHCI: CMD1: card never became ready (ocr 0x%08x)\n",
				    resp[0]);
				return ETIMEDOUT;
			}
			delay(10000);                       /* 10 ms */
		}
		printf("SARGO SDHCI: CMD1 ready, ocr 0x%08x\n", resp[0]);
	}
	delay(50000);                                   /* 50 ms: let the card settle from Init to Ready before CMD2 */

	/* CMD2: CID (136-bit). Retry, then fall back to no CRC check
	 * (Qualcomm R2 CRC quirk). */
	ss.fail = "CMD2";
	for (int retry = 0; retry < 3; retry++) {
		error = sdhci_cmd(2, 0, CMD_RESP_LONG | CMD_FLAG_CRC, 0, resp);
		if (!error) {
			break;
		}
		delay(5000);                            /* 5 ms */
	}
	if (error) {
		error = sdhci_cmd(2, 0, CMD_RESP_LONG, 0, resp);
	}
	if (error) {
		return error;
	}
	printf("SARGO SDHCI: CID %08x %08x %08x %08x\n", resp[0], resp[1], resp[2], resp[3]);

	/*
	 * CMD3: assign RCA 2.
	 * On eMMC (JESD84-B51 6.5.3), CMD3 is SET_RELATIVE_ADDR: the host
	 * assigns the RCA via argument [31:16] and the card replies with
	 * R1 (Device Status), NOT R6 (the SD RCA response). Bits 31:16
	 * of R1 are error flags; 0 means no error. Build 8 panicked here
	 * precisely because the card reported 100% success: the old code
	 * read resp[0] >> 16 as the RCA and treated 0 as failure.
	 */
	ss.fail = "CMD3";
	{
		const uint16_t assigned_rca = 2;
		error = sdhci_cmd(3, (uint32_t)assigned_rca << 16,
		    CMD_RESP_SHORT | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
		if (error) {
			return error;
		}
		if (resp[0] & 0xFDF98000u) {
			printf("SARGO SDHCI: CMD3 R1 device error flags: 0x%08x\n", resp[0]);
			return EIO;
		}
		ss.rca = assigned_rca;
		printf("SARGO SDHCI: assigned RCA %u (R1 status 0x%08x)\n", ss.rca, resp[0]);
	}

	/* CMD9: CSD (136-bit). */
	ss.fail = "CMD9";
	error = sdhci_cmd(9, (uint32_t)ss.rca << 16, CMD_RESP_LONG | CMD_FLAG_CRC, 0, resp);
	if (error) {
		return error;
	}
	printf("SARGO SDHCI: CSD %08x %08x %08x %08x\n", resp[0], resp[1], resp[2], resp[3]);

	printf("SARGO SDHCI: CMD7 select card...\n");
	/* CMD7: select the card (TRAN state). */
	ss.fail = "CMD7";
	error = sdhci_cmd(7, (uint32_t)ss.rca << 16,
	    CMD_RESP_SHORT_BUSY | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
	if (error) {
		printf("SARGO SDHCI: CMD7 select card failed: %d\n", error);
		return error;
	}
	delay(5000);                                    /* 5 ms: let the card settle into TRAN */

	printf("SARGO SDHCI: CMD6 switch to default timing...\n");
	/* CMD6: SWITCH EXT_CSD[185] (HS_TIMING) to 0 (Default Speed / Backward Compatible).
	 * ABL leaves the card in HS400 mode (HS_TIMING=3). To safely exit HS400,
	 * the JEDEC specification requires setting HS_TIMING to 0 before switching
	 * bus width, so the card stops using Data Strobe and HS400 output drivers. */
	ss.fail = "CMD6-timing";
	error = sdhci_cmd(6, 0x03B90000u,
	    CMD_RESP_SHORT_BUSY | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
	if (error) {
		printf("SARGO SDHCI: CMD6 switch to default timing failed: %d\n", error);
		return error;
	}
	delay(5000);                                    /* 5 ms settle after timing switch */

	printf("SARGO SDHCI: CMD6 switch to 1-bit bus...\n");
	/* CMD6: SWITCH EXT_CSD[183] (BUS_WIDTH) to 0 (1-bit SDR).
	 * Force the card to agree with REG_HOST_CONTROL 0x00 (1-bit). */
	ss.fail = "CMD6-width";
	error = sdhci_cmd(6, 0x03B70000u,
	    CMD_RESP_SHORT_BUSY | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
	if (error) {
		printf("SARGO SDHCI: CMD6 switch to 1-bit bus failed: %d\n", error);
		return error;
	}
	delay(5000);                                    /* 5 ms settle after bus switch */

	printf("SARGO SDHCI: CMD16 512-byte blocks...\n");
	/* CMD16: 512-byte blocks. */
	ss.fail = "CMD16";
	error = sdhci_cmd(16, 512,
	    CMD_RESP_SHORT | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
	if (error) {
		printf("SARGO SDHCI: CMD16 failed: %d\n", error);
		return error;
	}

	printf("SARGO SDHCI: card in TRAN, RCA %u, 512-byte blocks\n", ss.rca);

	/*
	 * Elevate clock from 400 kHz identification frequency to 25 MHz
	 * high-speed default SDR mode (~3.1 MB/s throughput, 62.5x speedup).
	 * Verify with a test read; if it fails, fall back to 400 kHz.
	 */
	error = sdhci_set_clock(25000000);
	if (!error) {
		error = sdhci_read_block(0);
		if (error) {
			printf("SARGO SDHCI: 25 MHz read verify failed (%d), falling back to 400 kHz\n", error);
			error = sdhci_set_clock(400000);
			if (error) {
				return error;
			}
		} else {
			printf("SARGO SDHCI: 25 MHz high-speed transfer mode enabled and verified OK\n");
		}
	} else {
		printf("SARGO SDHCI: 25 MHz clock setup failed (%d), remaining at 400 kHz\n", error);
		error = sdhci_set_clock(400000);
		if (error) {
			return error;
		}
	}

	/* Try upgrading from 1-bit to 8-bit SDR bus width (8x speedup).
	 * Verify with LBA 0 MBR signature; fall back cleanly to 1-bit on any error. */
	if (sdhci_cmd(6, 0x03B70200u,
	    CMD_RESP_SHORT_BUSY | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp) == 0) {
		delay(2000);
		ss.hostctl = 0x38; /* 8-bit bus + 64-bit ADMA2 */
		sdhci_set_host_pwr(ss.hostctl, 0x0f);
		const uint8_t *b0 = (const uint8_t *)ss.bounce;
		if (sdhci_read_block(0) == 0 && *(const uint16_t *)&b0[510] == 0xaa55) {
			printf("SARGO SDHCI: 8-bit bus width enabled and verified OK (CMD18 multi-block active)\n");
		} else {
			printf("SARGO SDHCI: 8-bit verify failed, falling back to 1-bit bus\n");
			ss.hostctl = 0x18;
			sdhci_set_host_pwr(ss.hostctl, 0x0f);
			(void)sdhci_cmd(6, 0x03B70000u,
			    CMD_RESP_SHORT_BUSY | CMD_FLAG_CRC | CMD_FLAG_INDEX, 0, resp);
			delay(2000);
		}
	}
	return 0;
}

static int
sdhci_find_partition(const char *want)
{
	const uint8_t *b = (const uint8_t *)ss.bounce;
	uint64_t entry_lba, first, last;
	uint32_t nent, esz;
	uint16_t mbr_sig;
	int error;

	/* Test read: LBA 0 (protective MBR). If the PIO read path works,
	 * the signature at offset 510 is 0xaa55. If it reads zeros, the
	 * FIFO is returning nothing. */
	printf("SARGO SDHCI: reading LBA 0 (MBR)...\n");
	error = sdhci_read_block(0);
	if (error) {
		panic("SARGO: LBA 0 read failed error %d (%s)\n"
		      "pres 0x%08x dcnt %u fcnt %u b0 0x%08x sig 0x%04x",
		      error, ss.data_fail ? ss.data_fail : "?",
		      ss.last_pres, ss.last_dcnt, ss.last_fcnt,
		      ss.bounce[0], *(const uint16_t *)&b[510]);
	}
	mbr_sig = *(const uint16_t *)&b[510];
	printf("SARGO SDHCI: LBA 0 MBR sig 0x%04x (b0 0x%08x)\n", mbr_sig, ss.bounce[0]);
	if (mbr_sig != 0xaa55) {
		panic("SARGO: LBA 0 sig 0x%04x b0 0x%08x\n"
		      "pres 0x%08x dcnt %u fcnt %u blk 0x%08x xfer 0x%08x",
		      mbr_sig, ss.bounce[0],
		      sdhci_rd32(REG_PRESENT_STATE),
		      sdhci_rd32(REG_CORE_MCI_DATA_CNT) & 0xffff,
		      sdhci_rd32(REG_CORE_MCI_FIFO_CNT) & 0xffff,
		      sdhci_rd32(REG_BLOCK_SIZE), sdhci_rd32(REG_TRANSFER_MODE));
	}

	printf("SARGO SDHCI: reading LBA 1 (GPT Header)...\n");
	error = sdhci_read_block(1);
	if (error) {
		return error;
	}
	if (memcmp(b, "EFI PART", 8) != 0) {
		panic("SARGO SDHCI: no GPT, b0 0x%08x b1 0x%08x b510 0x%04x",
		      ss.bounce[0], ss.bounce[1], *(const uint16_t *)&b[510]);
	}
	memcpy(&entry_lba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	/* CMD17 uses a 32-bit sector address; bound the table before scanning. */
	if (esz != 128 || nent == 0 || nent > 16384 ||
	    entry_lba > UINT32_MAX ||
	    ((uint64_t)nent * esz - 1) / SDHCI_BLOCK > UINT32_MAX - entry_lba) {
		printf("SARGO SDHCI: unsupported GPT entries %u x %u\n", nent, esz);
		return ENXIO;
	}
	/* Scan the entry array one 512-byte block at a time (4 entries each). */
	{
		uint64_t cur_block = (uint64_t)-1;
		for (uint32_t i = 0; i < nent; i++) {
			uint64_t off = (uint64_t)i * esz;
			uint64_t blk = entry_lba + off / SDHCI_BLOCK;
			uint32_t boff = (uint32_t)(off % SDHCI_BLOCK);
			const uint8_t *e;
			char name[37];
			unsigned c;
			if (blk != cur_block) {
				error = sdhci_read_block(blk);
				if (error) {
					return error;
				}
				cur_block = blk;
			}
			e = b + boff;
			for (c = 0; c < 36; c++) {
				uint16_t ch = (uint16_t)(e[56 + 2 * c] | (e[57 + 2 * c] << 8));
				if (ch == 0 || ch > 0x7f) {
					break;
				}
				name[c] = (char)ch;
			}
			name[c] = 0;
			if (strcmp(name, want) != 0) {
				continue;
			}
			memcpy(&first, e + 32, 8);
			memcpy(&last, e + 40, 8);
			if (first == 0 || last < first || last > UINT32_MAX) {
				return ENXIO;
			}
			ss.first_block = first;
			ss.nblocks = last - first + 1;
			return 0;
		}
	}
	printf("SARGO SDHCI: no GPT partition named \"%s\"\n", want);
	return ENOENT;
}

static int
sargo_sdhci_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	if (!ss.ready) {
		return ENXIO;
	}
	return 0;
}

static int
sargo_sdhci_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
sargo_sdhci_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = ss.nblocks * SDHCI_BLOCK;

	buf_setresid(bp, count);
	if (!(buf_flags(bp) & B_READ)) {
		error = EROFS;
		goto done;
	}
	if (buf_blkno(bp) < 0 || (uint64_t)buf_blkno(bp) > UINT64_MAX / ss.secsize) {
		error = EINVAL;
		goto done;
	}
	off = (uint64_t)buf_blkno(bp) * ss.secsize;
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if (buf_map(bp, &vaddr)) {
		error = EIO;
		goto done;
	}

	lck_mtx_lock(&sargo_sdhci_lock);
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint64_t lba = pos / SDHCI_BLOCK;
		uint32_t skip = (uint32_t)(pos % SDHCI_BLOCK);
		uint32_t rem = count - done;
		uint32_t nblks = (skip + rem + SDHCI_BLOCK - 1) / SDHCI_BLOCK;
		if (nblks > SDHCI_BOUNCE_BLOCKS) {
			nblks = SDHCI_BOUNCE_BLOCKS;
		}
		if (lba + nblks > ss.nblocks) {
			nblks = (uint32_t)(ss.nblocks - lba);
		}
		error = sdhci_read_blocks(ss.first_block + lba, nblks);
		if (error) {
			break;
		}
		uint32_t avail = nblks * SDHCI_BLOCK - skip;
		uint32_t want = MIN(rem, avail);
		memcpy(vaddr + done, (const uint8_t *)ss.bounce + skip, want);
		done += want;
		buf_setresid(bp, count - done);
	}
	lck_mtx_unlock(&sargo_sdhci_lock);
	buf_unmap(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
sargo_sdhci_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = ss.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > SDHCI_BLOCK || (*f & (*f - 1))) {
			return EINVAL;
		}
		ss.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = SDHCI_BLOCK;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = ss.nblocks * SDHCI_BLOCK / ss.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = 0;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = 256;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = 256;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
sargo_sdhci_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sargo_sdhci_ioctl(dev, cmd, data, flag, p, 0);
}

static int
sargo_sdhci_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sargo_sdhci_ioctl(dev, cmd, data, flag, p, 1);
}

static int
sargo_sdhci_psize(__unused dev_t dev)
{
	return ss.ready ? (int)ss.secsize : -1;
}

static int
sargo_sdhci_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(sargo_sdhci_strategy, NULL, dev, B_READ, minphys, uio, (int)ss.secsize);
}

static int
sargo_sdhci_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	(void)uio;
	return EROFS;
}

static const struct bdevsw sargo_sdhci_bdevsw = {
	.d_open     = sargo_sdhci_open,
	.d_close    = sargo_sdhci_close,
	.d_strategy = sargo_sdhci_strategy,
	.d_ioctl    = sargo_sdhci_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = sargo_sdhci_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw sargo_sdhci_cdevsw = {
	.d_open       = sargo_sdhci_open,
	.d_close      = sargo_sdhci_close,
	.d_read       = sargo_sdhci_read,
	.d_write      = sargo_sdhci_write,
	.d_ioctl      = sargo_sdhci_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* Fixed SDHCI host base (live FDT sdhci@7c4000). The address is a
 * hardware constant, so it is hardcoded: a /sargo-sdhci DT node stalls
 * early boot (the kernel touches the node's reg region before this
 * driver runs, and the SDHCI clock is gated after ABL hands off, so
 * the access hangs). No DT node for it, no lookup here. */
#define SARGO_SDHCI_BASE	0x7c4000u
#define SARGO_SDHCI_SIZE	0x1000u
#define SARGO_CQHCI_BASE	0x7c5000u
#define SARGO_CQHCI_SIZE	0x1000u

static int
sargo_sdhci_init(void)
{
	char want[64] = "userdata";
	int error;

	PE_parse_boot_argn("sdhciroot", want, sizeof(want));

	ss.regs = ml_io_map(SARGO_SDHCI_BASE, SARGO_SDHCI_SIZE);
	ss.cq_regs = ml_io_map(SARGO_CQHCI_BASE, SARGO_CQHCI_SIZE);
	ss.secsize = DEV_BSIZE;
	if (!ss.regs || !ss.cq_regs) {
		ss.fail = "register mapping";
		return ENXIO;
	}

	lck_mtx_lock(&sargo_sdhci_lock);
	error = sdhci_init_card();
	if (!error) {
		ss.fail = "GPT";
		error = sdhci_find_partition(want);
	}
	lck_mtx_unlock(&sargo_sdhci_lock);
	if (error) {
		return error;
	}

	ss.bmajor = bdevsw_add(-1, &sargo_sdhci_bdevsw);
	if (ss.bmajor < 0) {
		return ENXIO;
	}
	ss.cmajor = cdevsw_add_with_bdev(-1, &sargo_sdhci_cdevsw, ss.bmajor);
	if (ss.cmajor < 0) {
		(void)bdevsw_remove(ss.bmajor, &sargo_sdhci_bdevsw);
		return ENXIO;
	}
	ss.bdev = makedev(ss.bmajor, 0);
	devfs_make_node(ss.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "sdhciroot0");
	devfs_make_node(makedev(ss.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rsdhciroot0");
	devfs_make_node(ss.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
	devfs_make_node(makedev(ss.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");
	ss.ready = true;
	printf("SARGO SDHCI: \"%s\": first block 0x%llx, %llu MiB, read-only\n",
	    want, ss.first_block, ss.nblocks * SDHCI_BLOCK >> 20);
	{
		static const uint64_t probe_lbas[] = { 0, 1, 2, 8 };
		lck_mtx_lock(&sargo_sdhci_lock);
		for (size_t p = 0; p < 4; p++) {
			uint64_t rel = probe_lbas[p];
			if (sdhci_read_block(ss.first_block + rel) == 0) {
				const uint8_t *d = (const uint8_t *)ss.bounce;
				printf("SARGO PROBE lba=%llu (off=0x%llx): %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x | @0x20=%02x%02x%02x%02x (\"%.4s\")\n",
				    (unsigned long long)rel, (unsigned long long)(rel * 512),
				    d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
				    d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15],
				    d[0x20], d[0x21], d[0x22], d[0x23], (const char *)&d[0x20]);
			} else {
				printf("SARGO PROBE lba=%llu read failed\n", (unsigned long long)rel);
			}
		}
		lck_mtx_unlock(&sargo_sdhci_lock);
	}
	printf("SARGO SDHCI: sargo_clean_dcache active\n");
	sweet_sample_start();
	return 0;
}

/* Root device for rd=sdhciroot0 (IOFindBSDRoot). */
int sargo_sdhci_rootdev(dev_t *dev);

int
sargo_sdhci_rootdev(dev_t *dev)
{
	if (!ss.ready) {
		int error = sargo_sdhci_init();
		if (error) {
			/* Diagnostic panic (2026-11-06): the first real boot
			 * failed here with error 60 (ETIMEDOUT) and the
			 * driver's printf lines had scrolled off the
			 * framebuffer. Panic with the exact step so the
			 * screen shows where it stopped. Remove once the
			 * init failure is understood. */
			panic("SARGO SDHCI: init failed at %s, error %d, resp0 0x%08x nint 0x%04x eint 0x%04x caps 0x%08x present 0x%08x clkctl 0x%04x",
			    ss.fail ? ss.fail : "?", error, ss.last_resp0, ss.last_nint, ss.last_eint, ss.caps, ss.present, ss.clkctl);
		}
	}
	*dev = ss.bdev;
	return 0;
}

