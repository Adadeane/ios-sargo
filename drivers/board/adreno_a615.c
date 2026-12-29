/*
 * Adreno 615 (Pixel 3a / sargo, SDM670) bring-up driver.
 *
 * Step 1 (current): Safe read-only probe gated by boot-arg `gpu=1` on board `sargo`.
 *   - Reads QFPROM (0x00780000): hw_rev (0x414c [4:2]) and gpu speed_bin (0x41a0 [28:21])
 *   - Reads GPUCC (0x05090000): CX/GX GDSC status and GMU/AHB/CXO clock branches
 *   - Only reads GMU (0x0506a000) if GPUCC CX GDSC is already ON (no bus hangs)
 *   - Supports `a615_pause=N` (max 30s) to hold output on screen with mach_absolute_time()
 *
 * Hardware map verified from dtb/sargo-stock.dtb (see notes/adreno-615-bringup.md).
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "spmi.h"

#if __has_include("a630_gmu_fw.h")
#include "a630_gmu_fw.h"
#endif

#define SARGO_QFPROM_PA             0x00780000UL
#define SARGO_QFPROM_SIZE           0x00007000UL
#define SARGO_QFPROM_HW_REV_OFF     0x414cu   /* mask 0x1c, shift 3 (from sargo-stock.dtb) */
#define SARGO_QFPROM_SPEED_BIN_OFF  0x41a0u   /* mask 0x1fe00000, shift 21 */

#define SARGO_GPUCC_PA              0x05090000UL
#define SARGO_GPUCC_SIZE            0x00009000UL
/* SDM845/SDM670 GPUCC offsets (Linux drivers/clk/qcom/gpucc-sdm845.c) */
#define GPUCC_CX_GDSCR              0x106cu
#define GPUCC_GX_GDSCR              0x100cu
#define GPUCC_CX_GMU_CBCR           0x1098u
#define GPUCC_CXO_CBCR              0x109cu
#define GPUCC_AHB_CBCR              0x1078u
#define GPUCC_CXO_AON_CBCR          0x1004u
#define GPUCC_GDSCR_SW_COLLAPSE     (1u << 0)
#define GPUCC_GDSCR_PWR_ON          (1u << 31)
#define GPUCC_CBCR_ENABLE           (1u << 0)
#define GPUCC_CBCR_CLK_OFF          (1u << 31)

#define SARGO_GPU_PA                0x05000000UL
#define SARGO_GPU_SIZE              0x00040000UL
#define RBBM_STATUS                 (0x0210u * 4u)
#define RBBM_INT_0_STATUS           (0x0201u * 4u)
#define CP_STAT                     (0x0828u * 4u)
#define CP_SQE_STAT                 (0x0808u * 4u)

#define SARGO_GMU_PA                0x0506a000UL
#define SARGO_GMU_SIZE              0x00031000UL
/* A6xx GMU word offsets (bytes = word * 4; verified against drivers/board/adreno.c) */
#define GMU_ITCM                    (0x0c00u * 4u)
#define GMU_DTCM                    (0x1c00u * 4u)
#define GMU_ICACHE_CONFIG           (0x4c00u * 4u)
#define GMU_DCACHE_CONFIG           (0x4c01u * 4u)
#define GMU_SYS_BUS_CONFIG          (0x4c0fu * 4u)
#define GMU_CM3_SYSRESET            (0x5000u * 4u)
#define GMU_CM3_BOOT_CONFIG         (0x5001u * 4u)
#define GMU_CM3_FW_INIT_RESULT      (0x501cu * 4u)
#define GMU_CM3_CFG                 (0x502du * 4u)
#define GMU_SPTPRAC_PWR_CLK_STATUS  (0x50d0u * 4u)
#define GMU_RPMH_CTRL               (0x50e8u * 4u)
#define GMU_RPMH_POWER_STATE        (0x50ecu * 4u)
#define GMU_CX_FAL_INTF             (0x50f0u * 4u)
#define GMU_CX_FALNEXT_INTF         (0x50f1u * 4u)
#define GMU_HFI_CTRL_STATUS         (0x5180u * 4u)
#define GMU_HFI_VERSION_INFO        (0x5181u * 4u)
#define GMU_HFI_SFR_ADDR            (0x5182u * 4u)
#define GMU_HFI_QTBL_INFO           (0x5184u * 4u)
#define GMU_HFI_QTBL_ADDR           (0x5185u * 4u)
#define GMU_HFI_CTRL_INIT           (0x5186u * 4u)
#define GMU_GMU2HOST_INTR_CLR       (0x5191u * 4u)
#define GMU_GMU2HOST_INTR_INFO      (0x5192u * 4u)
#define GMU_HOST2GMU_INTR_SET       (0x5194u * 4u)
#define GMU_GENERAL_7               (0x51ccu * 4u)
#define GMU_AO_HOST_IRQ_STATUS      (0x9305u * 4u)
#define GMU_RSCC_CONTROL_REQ        (0x9307u * 4u)
#define GMU_RSCC_CONTROL_ACK        (0x9308u * 4u)
#define GMU_AO_GPU_CX_BUSY_STATUS   (0x930cu * 4u)
#define GMU_CORE_REQUEST            (1u << 30)
#define GMU_CORE_GRANTED            (1u << 31)

static bool g_a615_started;

static inline uint32_t
a615_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
a615_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static void
a615_delay_us(uint64_t us)
{
	uint64_t start = mach_absolute_time();
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime(us * 1000ULL, &ticks);
	while ((mach_absolute_time() - start) < ticks) {
		__asm__ volatile("yield");
	}
}

static bool
a615_enable_gdsc(vm_offset_t gpucc, uint32_t off, const char *name)
{
	uint32_t val = a615_rd(gpucc, off);
	if ((val & GPUCC_GDSCR_PWR_ON) != 0) {
		return true;
	}
	a615_wr(gpucc, off, val & ~GPUCC_GDSCR_SW_COLLAPSE);
	for (unsigned i = 0; i < 200; i++) {
		a615_delay_us(50);
		val = a615_rd(gpucc, off);
		if ((val & GPUCC_GDSCR_PWR_ON) != 0) {
			printf("SARGO A615: GDSC %s ON (%#x)\n", name, val);
			return true;
		}
	}
	printf("SARGO A615: GDSC %s TIMEOUT (%#x)\n", name, val);
	return false;
}

static bool
a615_enable_cbcr(vm_offset_t gpucc, uint32_t off, const char *name)
{
	uint32_t val = a615_rd(gpucc, off);
	if ((val & GPUCC_CBCR_CLK_OFF) == 0) {
		return true;
	}
	a615_wr(gpucc, off, val | GPUCC_CBCR_ENABLE);
	for (unsigned i = 0; i < 200; i++) {
		a615_delay_us(50);
		val = a615_rd(gpucc, off);
		if ((val & GPUCC_CBCR_CLK_OFF) == 0) {
			printf("SARGO A615: CLK %s ON (%#x)\n", name, val);
			return true;
		}
	}
	printf("SARGO A615: CLK %s TIMEOUT (%#x)\n", name, val);
	return false;
}

static uint32_t
a615_max_mhz_for_bin(uint32_t bin)
{
	switch (bin) {
	case 0x00u:
	case 0x5au:
		return 430u;
	case 0x92u:
		return 700u;
	case 0xa3u:
		return 780u;
	default:
		return 0u;
	}
}

static void
a615_wait_power_button(void)
{
	struct hakios_spmi arb;
	bool ours = false;

	bzero(&arb, sizeof(arb));
	if (!hakios_spmi_map(&arb)) {
		printf("SARGO A615: cannot map SPMI for power wait; falling back to 20s\n");
		a615_delay_us(20000000ULL);
		return;
	}
	int ch = hakios_spmi_find(&arb, 0x0008u, &ours); /* PM660 PON (kpdpwr/resin) */
	if (ch < 0) {
		printf("SARGO A615: PM660 PON not found; falling back to 20s\n");
		a615_delay_us(20000000ULL);
		return;
	}
	vm_offset_t rd_ch = hakios_spmi_observer(&arb, (uint32_t)ch);
	printf("SARGO A615: >>> PRESS POWER BUTTON TO CONTINUE <<<\n");

	/* Wait for release first, then wait for press (bit 0 = KPDPWR on PM660 gen2). */
	uint8_t sts = 0;
	for (;;) {
		hakios_spmi_lock();
		const char *err = hakios_spmi_read(rd_ch, 0x10u, &sts, 1);
		hakios_spmi_unlock();
		if (err == NULL && (sts & 0x01u) == 0) {
			break;
		}
		a615_delay_us(20000);
	}
	for (;;) {
		hakios_spmi_lock();
		const char *err = hakios_spmi_read(rd_ch, 0x10u, &sts, 1);
		hakios_spmi_unlock();
		if (err == NULL && (sts & 0x01u) != 0) {
			printf("SARGO A615: Power pressed — continuing boot!\n");
			break;
		}
		a615_delay_us(20000);
	}
}

void
hakios_adreno_a615_init(void)
{
	const struct hakios_board *board = hakios_board();
	int32_t gpu_mode = 0;
	uint32_t pause_s = 0;

	if (g_a615_started || board == NULL || strcmp(board->name, "sargo") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("gpu", &gpu_mode, sizeof(gpu_mode)) || gpu_mode <= 0) {
		return;
	}
	g_a615_started = true;

	printf("SARGO A615: read-only probe (gpu=%d)\n", gpu_mode);

	vm_offset_t qfprom = ml_io_map(SARGO_QFPROM_PA, SARGO_QFPROM_SIZE);
	if (qfprom != 0) {
		uint32_t rev_raw = a615_rd(qfprom, SARGO_QFPROM_HW_REV_OFF);
		uint32_t bin_raw = a615_rd(qfprom, SARGO_QFPROM_SPEED_BIN_OFF);
		uint32_t hw_rev = (rev_raw & 0x1cu) >> 3;
		uint32_t speed_bin = (bin_raw & 0x1fe00000u) >> 21;
		uint32_t chip_id = (hw_rev == 0) ? 0x06010500u : 0x06010501u;
		printf("SARGO A615: hw_rev=%u (chip_id=%#x) speed_bin=%#x max=%uMHz\n",
		    hw_rev, chip_id, speed_bin, a615_max_mhz_for_bin(speed_bin));
	} else {
		printf("SARGO A615: failed to map QFPROM\n");
	}

	vm_offset_t gpucc = ml_io_map(SARGO_GPUCC_PA, SARGO_GPUCC_SIZE);
	if (gpucc == 0) {
		printf("SARGO A615: failed to map GPUCC\n");
		return;
	}
	uint32_t cx_gdsc = a615_rd(gpucc, GPUCC_CX_GDSCR);
	uint32_t gx_gdsc = a615_rd(gpucc, GPUCC_GX_GDSCR);
	uint32_t gmu_cbcr = a615_rd(gpucc, GPUCC_CX_GMU_CBCR);
	uint32_t cxo_cbcr = a615_rd(gpucc, GPUCC_CXO_CBCR);
	uint32_t ahb_cbcr = a615_rd(gpucc, GPUCC_AHB_CBCR);
	uint32_t aon_cbcr = a615_rd(gpucc, GPUCC_CXO_AON_CBCR);
	printf("SARGO A615: GPUCC cx=%#x gx=%#x gmu=%#x cxo=%#x ahb=%#x aon=%#x\n",
	    cx_gdsc, gx_gdsc, gmu_cbcr, cxo_cbcr, ahb_cbcr, aon_cbcr);

	if (gpu_mode >= 2) {
		bool cx_ok = a615_enable_gdsc(gpucc, GPUCC_CX_GDSCR, "CX");
		bool ahb_ok = cx_ok && a615_enable_cbcr(gpucc, GPUCC_AHB_CBCR, "AHB");
		bool cxo_ok = cx_ok && a615_enable_cbcr(gpucc, GPUCC_CXO_CBCR, "CXO");
		bool gmu_ok = cx_ok && a615_enable_cbcr(gpucc, GPUCC_CX_GMU_CBCR, "GMU");
		cx_gdsc = a615_rd(gpucc, GPUCC_CX_GDSCR);
		gmu_cbcr = a615_rd(gpucc, GPUCC_CX_GMU_CBCR);
		printf("SARGO A615: power-up cx=%d ahb=%d cxo=%d gmu=%d\n", cx_ok, ahb_ok, cxo_ok, gmu_ok);
	}

	if ((cx_gdsc & GPUCC_GDSCR_PWR_ON) != 0 && (gmu_cbcr & GPUCC_CBCR_CLK_OFF) == 0) {
		vm_offset_t gmu = ml_io_map(SARGO_GMU_PA, SARGO_GMU_SIZE);
		if (gmu != 0) {
			printf("SARGO A615: GMU rst=%#x boot=%#x fw_init=%#x cfg=%#x hfi=%#x/%#x irq=%#x\n",
			    a615_rd(gmu, GMU_CM3_SYSRESET),
			    a615_rd(gmu, GMU_CM3_BOOT_CONFIG),
			    a615_rd(gmu, GMU_CM3_FW_INIT_RESULT),
			    a615_rd(gmu, GMU_CM3_CFG),
			    a615_rd(gmu, GMU_HFI_CTRL_STATUS),
			    a615_rd(gmu, GMU_HFI_VERSION_INFO),
			    a615_rd(gmu, GMU_AO_HOST_IRQ_STATUS));
			if (gpu_mode >= 3) {
				/* Hold CM3 in reset and verify ITCM + DTCM read/write. */
				a615_wr(gmu, GMU_CM3_SYSRESET, 1u);
				uint32_t old_i = a615_rd(gmu, GMU_ITCM);
				uint32_t old_d = a615_rd(gmu, GMU_DTCM);
				a615_wr(gmu, GMU_ITCM, 0x12345678u);
				a615_wr(gmu, GMU_DTCM, 0xdeadbeefu);
				uint32_t got_i = a615_rd(gmu, GMU_ITCM);
				uint32_t got_d = a615_rd(gmu, GMU_DTCM);
				a615_wr(gmu, GMU_ITCM, old_i);
				a615_wr(gmu, GMU_DTCM, old_d);
				printf("SARGO A615: TCM test ITCM=%#x(%s) DTCM=%#x(%s)\n",
				    got_i, got_i == 0x12345678u ? "OK" : "FAIL",
				    got_d, got_d == 0xdeadbeefu ? "OK" : "FAIL");
			}
#ifdef SARGO_HAVE_A630_GMU_FW
			if (gpu_mode >= 4) {
				/* Load raw 32 KB a630_gmu.bin: 16 KB ITCM + 16 KB DTCM. */
				a615_wr(gmu, GMU_CM3_SYSRESET, 1u);
				for (uint32_t i = 0; i < 4096u; i++) {
					a615_wr(gmu, GMU_ITCM + i * 4u, a630_gmu_fw_words[i]);
				}
				for (uint32_t i = 0; i < 4096u; i++) {
					a615_wr(gmu, GMU_DTCM + i * 4u, a630_gmu_fw_words[4096u + i]);
				}
				uint32_t v0 = a615_rd(gmu, GMU_ITCM + 0x3ffcu);
				uint32_t v1 = a615_rd(gmu, GMU_ITCM + 0x3ff8u);
				uint32_t sp = a615_rd(gmu, GMU_ITCM);
				uint32_t pc = a615_rd(gmu, GMU_ITCM + 4u);
				printf("SARGO A615: FW loaded sp=%#x pc=%#x ver=%#x/%#x\n", sp, pc, v1, v0);

				a615_wr(gmu, GMU_CM3_FW_INIT_RESULT, 0u);
				a615_wr(gmu, GMU_CM3_BOOT_CONFIG, 0x2u);
				a615_wr(gmu, GMU_CM3_CFG, 0x4052u);
				if (gpu_mode >= 6) {
					a615_wr(gmu, GMU_CX_FALNEXT_INTF, 1u);
					a615_wr(gmu, GMU_CX_FAL_INTF, 1u);
					a615_wr(gmu, GMU_GENERAL_7, 1u);
					a615_wr(gmu, GMU_HFI_SFR_ADDR, 0x06010501u);
					a615_wr(gmu, GMU_SYS_BUS_CONFIG, 1u);
					a615_wr(gmu, GMU_ICACHE_CONFIG, 1u);
					a615_wr(gmu, GMU_DCACHE_CONFIG, 1u);
					a615_wr(gmu, GMU_RPMH_CTRL, 0xf11u);
					a615_wr(gmu, GMU_GMU2HOST_INTR_CLR, 0xffffffffu);
				}
				a615_wr(gmu, GMU_CM3_SYSRESET, 0u);

				uint32_t init_res = 0;
				for (unsigned i = 0; i < 500; i++) {
					a615_delay_us(1000);
					init_res = a615_rd(gmu, GMU_CM3_FW_INIT_RESULT);
					if (init_res == 0xbabefaceu || (init_res & 0x80000000u) != 0) {
						break;
					}
				}
				printf("SARGO A615: GMU BOOT fw_init=%#x hfi=%#x/%#x irq=%#x\n",
				    init_res,
				    a615_rd(gmu, GMU_HFI_CTRL_STATUS),
				    a615_rd(gmu, GMU_HFI_VERSION_INFO),
				    a615_rd(gmu, GMU_AO_HOST_IRQ_STATUS));
			}
#endif
			if (gpu_mode >= 7) {
				uint32_t ack0 = a615_rd(gmu, GMU_RSCC_CONTROL_ACK);
				uint32_t busy0 = a615_rd(gmu, GMU_AO_GPU_CX_BUSY_STATUS);
				a615_wr(gmu, GMU_RSCC_CONTROL_REQ, 2u);
				uint32_t ack1 = 0;
				for (unsigned i = 0; i < 100; i++) {
					a615_delay_us(100);
					ack1 = a615_rd(gmu, GMU_RSCC_CONTROL_ACK);
					if ((ack1 & 2u) != 0) {
						break;
					}
				}
				a615_wr(gmu, GMU_RSCC_CONTROL_REQ, 0u);
				printf("SARGO A615: RSCC ack=%#x->%#x busy=%#x\n", ack0, ack1, busy0);

				a615_wr(gmu, GMU_HFI_CTRL_INIT, 1u);
				uint32_t hfi_sts = 0;
				for (unsigned i = 0; i < 500; i++) {
					a615_delay_us(1000);
					hfi_sts = a615_rd(gmu, GMU_HFI_CTRL_STATUS);
					if ((hfi_sts & 1u) != 0) {
						break;
					}
				}
				printf("SARGO A615: HFI_INIT sts=%#x ver=%#x fw_init=%#x intr=%#x\n",
				    hfi_sts,
				    a615_rd(gmu, GMU_HFI_VERSION_INFO),
				    a615_rd(gmu, GMU_CM3_FW_INIT_RESULT),
				    a615_rd(gmu, GMU_GMU2HOST_INTR_INFO));
			}
			if (gpu_mode >= 6) {
				uint32_t spt0 = a615_rd(gmu, GMU_SPTPRAC_PWR_CLK_STATUS);
				uint32_t rpmh0 = a615_rd(gmu, GMU_RPMH_POWER_STATE);
				uint32_t gx0 = a615_rd(gpucc, GPUCC_GX_GDSCR);
				uint32_t info0 = a615_rd(gmu, GMU_GMU2HOST_INTR_INFO);
				printf("SARGO A615: pre-OOB spt=%#x rpmh=%#x gx=%#x intr=%#x\n",
				    spt0, rpmh0, gx0, info0);

				a615_wr(gmu, GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
				uint32_t granted = 0;
				for (unsigned i = 0; i < 500; i++) {
					a615_delay_us(1000);
					granted = a615_rd(gmu, GMU_GMU2HOST_INTR_INFO);
					if ((granted & GMU_CORE_GRANTED) != 0) {
						break;
					}
				}
				a615_wr(gmu, GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
				uint32_t spt1 = a615_rd(gmu, GMU_SPTPRAC_PWR_CLK_STATUS);
				uint32_t rpmh1 = a615_rd(gmu, GMU_RPMH_POWER_STATE);
				uint32_t gx1 = a615_rd(gpucc, GPUCC_GX_GDSCR);
				printf("SARGO A615: post-OOB intr=%#x spt=%#x rpmh=%#x gx=%#x irq=%#x\n",
				    granted, spt1, rpmh1, gx1, a615_rd(gmu, GMU_AO_HOST_IRQ_STATUS));

				if ((gx1 & GPUCC_GDSCR_PWR_ON) != 0) {
					vm_offset_t gpu = ml_io_map(SARGO_GPU_PA, SARGO_GPU_SIZE);
					if (gpu != 0) {
						printf("SARGO A615: GPU RBBM_STATUS=%#x INT0=%#x CP_STAT=%#x SQE_STAT=%#x\n",
						    a615_rd(gpu, RBBM_STATUS),
						    a615_rd(gpu, RBBM_INT_0_STATUS),
						    a615_rd(gpu, CP_STAT),
						    a615_rd(gpu, CP_SQE_STAT));
					}
				} else {
					printf("SARGO A615: GX still OFF after OOB (need RSCC/PDC + HFI start)\n");
				}
			} else if (gpu_mode == 5) {
				bool gx_ok = a615_enable_gdsc(gpucc, GPUCC_GX_GDSCR, "GX");
				if (gx_ok) {
					vm_offset_t gpu = ml_io_map(SARGO_GPU_PA, SARGO_GPU_SIZE);
					if (gpu != 0) {
						printf("SARGO A615: GPU RBBM_STATUS=%#x INT0=%#x CP_STAT=%#x SQE_STAT=%#x\n",
						    a615_rd(gpu, RBBM_STATUS),
						    a615_rd(gpu, RBBM_INT_0_STATUS),
						    a615_rd(gpu, CP_STAT),
						    a615_rd(gpu, CP_SQE_STAT));
					}
				}
			}
		}
	} else {
		printf("SARGO A615: CX/GMU domain off (safe skip; no GMU MMIO read)\n");
	}

	uint32_t wait_pwr = 0;
	if (PE_parse_boot_argn("a615_wait_pwr", &wait_pwr, sizeof(wait_pwr)) && wait_pwr != 0) {
		a615_wait_power_button();
	} else if (PE_parse_boot_argn("a615_pause", &pause_s, sizeof(pause_s)) && pause_s > 0) {
		if (pause_s > 30) {
			pause_s = 30;
		}
		printf("SARGO A615: pausing %us so you can read the lines above\n", pause_s);
		a615_delay_us((uint64_t)pause_s * 1000000ULL);
	}
}
