/*
 * Synaptics RMI4 I2C touchscreen driver for Google Pixel 3a (sargo, SDM670).
 *
 * Hardware (verified from mainline sdm670-google-sargo.dts and sargo-stock.dtb):
 *   Bus:     qupv3_se9_i2c @ 0x00a84000 (QUPv3 Wrapper 1, Serial Engine 1; gpio6/gpio7, func qup9)
 *   Clocks:  GCC @ 0x00100000, wrap_1_s_ahb halt 0x18010 (vote 0x5200c bit 21),
 *            wrap1_s1_clk halt 0x18144 (vote 0x5200c bit 23)
 *   Chip:    syna,rmi4-i2c @ 0x20, 400 kHz, F01 (control) + F12 (2D multitouch)
 *   Panel:   1080 x 2220 logical display
 *
 * Safety-first design:
 *   - Disabled unless boot-arg touchscreen=1 (active) or touchscreen=-1 (read-only probe).
 *   - Checks GCC clock branch halt registers BEFORE accessing 0x00a84000 to avoid bus hangs.
 *   - Reuses HakiOS's polled GENI I2C engine (board/geni_i2c.h).
 *   - Scans the RMI4 Page Description Table (PDT) on page 0x00 to discover F01 and F12 dynamically.
 *   - Posts decoded touch records to /dev/hakios-touch via hakios_touch_post().
 */
#include <kern/clock.h>
#include <kern/thread.h>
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
#include "geni_i2c.h"

#define SARGO_QUPV3_SE9_PA          0x00a84000UL
#define SARGO_QUPV3_SE_SIZE         0x00004000UL
#define SARGO_GCC_PA                0x00100000UL
#define SARGO_GCC_SIZE              0x00060000UL
#define SARGO_TLMM_NORTH_PA         0x03900000UL  /* pinctrl@03400000 + NORTH (0x500000) */
#define SARGO_TLMM_NORTH_SIZE       0x00010000UL
#define SARGO_GPIO_CFG(n)           ((uint32_t)(n) * 0x1000u)
#define SARGO_GPIO_IO(n)            (SARGO_GPIO_CFG(n) + 0x4u)
#define SARGO_GPIO6_SDA             6u
#define SARGO_GPIO7_SCL             7u
#define SARGO_GPIO_MUX_QUP9_2MA     (1u << 2)     /* func=1 (qup9), drive=0 (2mA), pull=0 (bias-disable) */

#define SARGO_GCC_WRAP1_S_AHB_CBCR  0x18010u
#define SARGO_GCC_WRAP1_S1_CBCR     0x18144u
#define SARGO_GCC_WRAP1_VOTE_REG    0x5200cu
#define SARGO_GCC_WRAP1_S_AHB_BIT   (1u << 21)
#define SARGO_GCC_WRAP1_S1_BIT      (1u << 23)
#define SARGO_GCC_CLK_OFF           (1u << 31)

#define RMI4_I2C_ADDR               0x20u
#define RMI4_BUS_HZ                 400000u
#define RMI4_PAGE_SELECT_REG        0xffu
#define RMI4_PDT_START              0xe9u
#define RMI4_PDT_END                0xc0u
#define RMI4_PDT_ENTRY_SIZE         6u

#define RMI4_FUNC_F01               0x01u
#define RMI4_FUNC_F12               0x12u

#define RMI4_MAX_FINGERS            10u
#define RMI4_F12_OBJ_BYTES          8u
#define RMI4_F12_OBJ_FINGER         1u
#define RMI4_F12_OBJ_GLOVED         6u

#define RMI4_MAX_X                  1080u
#define RMI4_MAX_Y                  2220u

#define RMI4_POLL_IDLE_US           16000u   /* ~60 Hz when idle */
#define RMI4_POLL_ACTIVE_US         8000u    /* 125 Hz while fingers are down */

struct rmi4_func {
	uint8_t query_base;
	uint8_t cmd_base;
	uint8_t ctrl_base;
	uint8_t data_base;
	uint8_t int_sources;
	uint8_t number;
};

struct rmi4_state {
	struct hakios_geni_i2c i2c;
	struct rmi4_func f01;
	struct rmi4_func f12;
	uint8_t cur_page;
	bool page_valid;
	bool probe_only;
	bool flip_x;
	bool flip_y;
	uint32_t max_x;
	uint32_t max_y;
	bool down[RMI4_MAX_FINGERS];
	uint32_t last_x[RMI4_MAX_FINGERS];
	uint32_t last_y[RMI4_MAX_FINGERS];
};

static struct rmi4_state g_rmi4;
static bool g_rmi4_started;

static inline uint32_t
gcc_rd(vm_offset_t gcc, uint32_t off)
{
	return *(volatile uint32_t *)(gcc + off);
}

static inline void
gcc_wr(vm_offset_t gcc, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(gcc + off) = val;
}

static void
rmi4_delay_us(uint64_t us)
{
	uint64_t start = mach_absolute_time();
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime(us * 1000ULL, &ticks);
	while ((mach_absolute_time() - start) < ticks) {
		__asm__ volatile("yield");
	}
}

static const char *
rmi4_select_page(struct rmi4_state *st, uint8_t page)
{
	if (st->page_valid && st->cur_page == page) {
		return NULL;
	}
	const char *err = hakios_geni_i2c_write_reg(&st->i2c, RMI4_I2C_ADDR, RMI4_PAGE_SELECT_REG, &page, 1);
	if (err == NULL) {
		st->cur_page = page;
		st->page_valid = true;
	}
	return err;
}

static const char *
rmi4_read_block(struct rmi4_state *st, uint16_t addr, uint8_t *buf, uint32_t len)
{
	uint8_t page = (uint8_t)(addr >> 8);
	uint8_t reg = (uint8_t)(addr & 0xffu);
	const char *err = rmi4_select_page(st, page);
	if (err != NULL) {
		return err;
	}
	return hakios_geni_i2c_read_reg(&st->i2c, RMI4_I2C_ADDR, reg, buf, len);
}

static bool
rmi4_scan_pdt(struct rmi4_state *st)
{
	bzero(&st->f01, sizeof(st->f01));
	bzero(&st->f12, sizeof(st->f12));

	for (uint8_t reg = RMI4_PDT_START; reg >= RMI4_PDT_END; reg -= RMI4_PDT_ENTRY_SIZE) {
		uint8_t ent[RMI4_PDT_ENTRY_SIZE];
		const char *err = rmi4_read_block(st, reg, ent, sizeof(ent));
		if (err != NULL) {
			printf("SARGO RMI4: PDT @0x%02x err: %s\n", reg, err);
			return false;
		}
		uint8_t fn = ent[5];
		if (fn == 0) {
			break;
		}
		struct rmi4_func f = {
			.query_base = ent[0],
			.cmd_base = ent[1],
			.ctrl_base = ent[2],
			.data_base = ent[3],
			.int_sources = ent[4] & 0x07u,
			.number = fn,
		};
		if (fn == RMI4_FUNC_F01) {
			st->f01 = f;
		} else if (fn == RMI4_FUNC_F12) {
			st->f12 = f;
		}
	}

	hakios_say("sargo-rmi4: PDT scan: F01(data=0x%02x ctrl=0x%02x) F12(data=0x%02x ctrl=0x%02x)\n",
	    st->f01.data_base, st->f01.ctrl_base, st->f12.data_base, st->f12.ctrl_base);
	return st->f01.number == RMI4_FUNC_F01 && st->f12.number == RMI4_FUNC_F12;
}

static uint32_t
rmi4_scale(uint32_t val, uint32_t max_val, bool flip)
{
	if (max_val == 0) {
		return 0;
	}
	if (val > max_val) {
		val = max_val;
	}
	uint32_t scaled = (uint32_t)(((uint64_t)val * 65535u) / max_val);
	return flip ? (65535u - scaled) : scaled;
}

static bool
rmi4_ensure_clocks(vm_offset_t gcc)
{
	uint32_t ahb = gcc_rd(gcc, SARGO_GCC_WRAP1_S_AHB_CBCR);
	uint32_t se1 = gcc_rd(gcc, SARGO_GCC_WRAP1_S1_CBCR);

	if ((ahb & SARGO_GCC_CLK_OFF) == 0 && (se1 & SARGO_GCC_CLK_OFF) == 0) {
		return true;
	}
	/* Read-only probe mode never touches GCC votes. */
	if (g_rmi4.probe_only) {
		printf("SARGO RMI4: clocks ahb=%#x se1=%#x (off; skipping vote in probe mode)\n", ahb, se1);
		return false;
	}
	printf("SARGO RMI4: enabling clocks (was ahb=%#x se1=%#x)\n", ahb, se1);
	uint32_t vote = gcc_rd(gcc, SARGO_GCC_WRAP1_VOTE_REG);
	gcc_wr(gcc, SARGO_GCC_WRAP1_VOTE_REG, vote | SARGO_GCC_WRAP1_S_AHB_BIT | SARGO_GCC_WRAP1_S1_BIT);
	for (unsigned i = 0; i < 50; i++) {
		rmi4_delay_us(100);
		ahb = gcc_rd(gcc, SARGO_GCC_WRAP1_S_AHB_CBCR);
		se1 = gcc_rd(gcc, SARGO_GCC_WRAP1_S1_CBCR);
		if ((ahb & SARGO_GCC_CLK_OFF) == 0 && (se1 & SARGO_GCC_CLK_OFF) == 0) {
			printf("SARGO RMI4: clocks ON (ahb=%#x se1=%#x)\n", ahb, se1);
			return true;
		}
	}
	printf("SARGO RMI4: clocks STILL OFF (ahb=%#x se1=%#x)\n", ahb, se1);
	return false;
}

static int
rmi4_poll_once(struct rmi4_state *st)
{
	/* F12 data1 (at data_base + 0 on S3706B) holds up to 10 object records (8 bytes each). */
	uint8_t buf[RMI4_MAX_FINGERS * RMI4_F12_OBJ_BYTES];
	const char *err = rmi4_read_block(st, st->f12.data_base, buf, sizeof(buf));
	if (err != NULL) {
		return -1;
	}

	bool any_down = false;
	for (uint32_t i = 0; i < RMI4_MAX_FINGERS; i++) {
		const uint8_t *obj = &buf[i * RMI4_F12_OBJ_BYTES];
		uint8_t kind = obj[0];
		bool present = (kind == RMI4_F12_OBJ_FINGER || kind == RMI4_F12_OBJ_GLOVED);
		if (present) {
			uint32_t raw_x = (uint32_t)obj[1] | ((uint32_t)obj[2] << 8);
			uint32_t raw_y = (uint32_t)obj[3] | ((uint32_t)obj[4] << 8);
			uint32_t sx = rmi4_scale(raw_x, st->max_x, st->flip_x);
			uint32_t sy = rmi4_scale(raw_y, st->max_y, st->flip_y);
			if (!st->down[i]) {
				st->down[i] = true;
				hakios_touch_post(HAKIOS_TOUCH_DOWN, i, sx, sy);
			} else if (sx != st->last_x[i] || sy != st->last_y[i]) {
				hakios_touch_post(HAKIOS_TOUCH_MOVE, i, sx, sy);
			}
			st->last_x[i] = sx;
			st->last_y[i] = sy;
			any_down = true;
		} else if (st->down[i]) {
			st->down[i] = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, st->last_x[i], st->last_y[i]);
		}
	}

	/* Clear pending F01 interrupt status by reading data_base+1. */
	uint8_t irq_sts = 0;
	(void)rmi4_read_block(st, st->f01.data_base + 1u, &irq_sts, 1);
	return any_down ? 1 : 0;
}

static void
rmi4_release_all(struct rmi4_state *st)
{
	for (uint32_t i = 0; i < RMI4_MAX_FINGERS; i++) {
		if (st->down[i]) {
			st->down[i] = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, st->last_x[i], st->last_y[i]);
		}
	}
}

static void
rmi4_poll_loop(__unused void *arg, __unused wait_result_t wr)
{
	struct rmi4_state *st = &g_rmi4;
	uint32_t fails = 0;
	for (;;) {
		int rc = rmi4_poll_once(st);
		if (rc < 0) {
			fails++;
			if (fails == 1 || fails == 10) {
				hakios_say("sargo-rmi4: F12 read error (%u in a row)\n", fails);
			}
			if (fails >= 50) {
				hakios_say("sargo-rmi4: too many consecutive read errors (%u); releasing bus\n", fails);
				rmi4_release_all(st);
				hakios_geni_i2c_release(&st->i2c);
				return;
			}
			rmi4_delay_us(100000); /* 100 ms backoff on bus errors */
		} else {
			fails = 0;
			rmi4_delay_us(rc > 0 ? RMI4_POLL_ACTIVE_US : RMI4_POLL_IDLE_US);
		}
	}
}

#define SARGO_PM660_GPIO12_ID       0x00cbu       /* slave 0, peripheral 0xcb (ts_1p8_supply) */
#define PMIC_GPIO_REG_TYPE          0x04u
#define PMIC_GPIO_REG_SUBTYPE       0x05u
#define PMIC_GPIO_REG_RT_STATUS     0x10u
#define PMIC_GPIO_REG_MODE_CTL      0x40u         /* [1:0] 1 = digital output */
#define PMIC_GPIO_REG_DIG_OUT_SRC   0x44u         /* bit 7 = output high (LV/MV subtype) */
#define PMIC_GPIO_REG_DIG_OUT_CTL   0x45u
#define PMIC_GPIO_REG_EN_CTL        0x46u         /* bit 7 = enabled */

static void
rmi4_enable_ts_power(void)
{
	const struct hakios_board *board = hakios_board();
	struct hakios_spmi arb;
	bool ours = false;

	if (board == NULL || board->spmi.core == 0 || board->spmi.channels == 0) {
		printf("SARGO RMI4: no SPMI write config for ts_1p8_supply\n");
		return;
	}
	bzero(&arb, sizeof(arb));
	if (!hakios_spmi_map(&arb)) {
		printf("SARGO RMI4: cannot map SPMI arbiter\n");
		return;
	}
	int ch = hakios_spmi_find(&arb, SARGO_PM660_GPIO12_ID, &ours);
	if (ch < 0) {
		printf("SARGO RMI4: PM660 GPIO12 (0x00cb) channel not found\n");
		return;
	}
	vm_offset_t rd_ch = hakios_spmi_observer(&arb, (uint32_t)ch);
	uint8_t meta[2] = { 0 }, rt = 0, regs[7] = { 0 };
	hakios_spmi_lock();
	const char *e1 = hakios_spmi_read(rd_ch, PMIC_GPIO_REG_TYPE, meta, 2);
	const char *e2 = hakios_spmi_read(rd_ch, PMIC_GPIO_REG_RT_STATUS, &rt, 1);
	const char *e3 = hakios_spmi_read(rd_ch, PMIC_GPIO_REG_MODE_CTL, regs, 7);
	hakios_spmi_unlock();
	if (e1 || e2 || e3) {
		printf("SARGO RMI4: PM660 GPIO12 read err: %s\n", e1 ? e1 : (e2 ? e2 : e3));
		return;
	}
	printf("SARGO RMI4: ts1p8 ch=%d ours=%d type=%#x/%#x rt=%#x mode=%#x out=%#x en=%#x\n",
	    ch, ours ? 1 : 0, meta[0], meta[1], rt, regs[0], regs[4], regs[6]);
	if (g_rmi4.probe_only || !ours) {
		return;
	}
	vm_offset_t wr_ch = ml_io_map(board->spmi.channels + (uint32_t)ch * 0x10000UL, 0x1000UL);
	if (wr_ch == 0) {
		printf("SARGO RMI4: cannot map SPMI write channel %d\n", ch);
		return;
	}
	hakios_spmi_lock();
	const char *w1 = hakios_spmi_write(wr_ch, PMIC_GPIO_REG_MODE_CTL, (uint8_t)((regs[0] & ~0x03u) | 0x01u));
	const char *w2 = hakios_spmi_write(wr_ch, PMIC_GPIO_REG_DIG_OUT_SRC, (uint8_t)(regs[4] | 0x80u));
	const char *w3 = hakios_spmi_write(wr_ch, PMIC_GPIO_REG_EN_CTL, (uint8_t)(regs[6] | 0x80u));
	hakios_spmi_unlock();
	printf("SARGO RMI4: ts1p8 enable w=%s/%s/%s\n",
	    w1 ? w1 : "ok", w2 ? w2 : "ok", w3 ? w3 : "ok");
	rmi4_delay_us(50000); /* 50 ms for 1.8V rail + RMI4 startup */
}

static void
rmi4_configure_pins(void)
{
	vm_offset_t tlmm_n = ml_io_map(SARGO_TLMM_NORTH_PA, SARGO_TLMM_NORTH_SIZE);
	if (tlmm_n == 0) {
		printf("SARGO RMI4: cannot map TLMM NORTH\n");
		return;
	}
	uint32_t old6 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO6_SDA));
	uint32_t old7 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO7_SCL));
	uint32_t io_before6 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_IO(SARGO_GPIO6_SDA)) & 1u;
	uint32_t io_before7 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_IO(SARGO_GPIO7_SCL)) & 1u;
	printf("SARGO RMI4: gpio6=%#x(in=%u) gpio7=%#x(in=%u) before\n", old6, io_before6, old7, io_before7);
	if (!g_rmi4.probe_only) {
		*(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO6_SDA)) = SARGO_GPIO_MUX_QUP9_2MA;
		*(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO7_SCL)) = SARGO_GPIO_MUX_QUP9_2MA;
		rmi4_delay_us(500);
		uint32_t new6 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO6_SDA));
		uint32_t new7 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_CFG(SARGO_GPIO7_SCL));
		uint32_t io6 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_IO(SARGO_GPIO6_SDA)) & 1u;
		uint32_t io7 = *(volatile uint32_t *)(tlmm_n + SARGO_GPIO_IO(SARGO_GPIO7_SCL)) & 1u;
		printf("SARGO RMI4: gpio6=%#x(in=%u) gpio7=%#x(in=%u) qup9\n", new6, io6, new7, io7);
	}
}

static bool
rmi4_probe_and_start(struct rmi4_state *st)
{
	rmi4_enable_ts_power();
	rmi4_configure_pins();

	vm_offset_t gcc = ml_io_map(SARGO_GCC_PA, SARGO_GCC_SIZE);
	if (gcc == 0) {
		printf("SARGO RMI4: cannot map GCC\n");
		return false;
	}
	if (!rmi4_ensure_clocks(gcc)) {
		return false;
	}

	vm_offset_t se_base = ml_io_map(SARGO_QUPV3_SE9_PA, SARGO_QUPV3_SE_SIZE);
	if (se_base == 0) {
		printf("SARGO RMI4: cannot map QUPv3 SE9 @%#lx\n", SARGO_QUPV3_SE9_PA);
		return false;
	}

	st->i2c.se.base = se_base;
	st->i2c.se.name = "qupv3-se9";
	st->i2c.source_hz = 19200000u;
	st->i2c.clock_select = 0;

	uint32_t fw = hakios_geni_se_rd(&st->i2c.se, GENI_SE_FW_REVISION_RO);
	uint32_t proto = (fw >> 8) & 0xffu;
	printf("SARGO RMI4: SE9 fw=%#x proto=%u\n", fw, proto);

	if (st->probe_only) {
		printf("SARGO RMI4: probe complete\n");
		return false;
	}

	const char *err = hakios_geni_i2c_setup(&st->i2c, RMI4_BUS_HZ);
	if (err != NULL) {
		printf("SARGO RMI4: I2C setup FAILED: %s\n", err);
		return false;
	}
	printf("SARGO RMI4: I2C setup OK\n");

	if (!rmi4_scan_pdt(st)) {
		printf("SARGO RMI4: SE sts=%#x m_irq=%#x m_clk=%#x scl=%#x if_dis=%#x\n",
		    hakios_geni_se_rd(&st->i2c.se, GENI_SE_STATUS),
		    hakios_geni_se_rd(&st->i2c.se, GENI_SE_M_IRQ_STATUS),
		    hakios_geni_se_rd(&st->i2c.se, GENI_SE_M_CLK_CFG),
		    hakios_geni_se_rd(&st->i2c.se, GENI_I2C_SCL_COUNTERS),
		    hakios_geni_se_rd(&st->i2c.se, GENI_SE_IF_DISABLE_RO));
		printf("SARGO RMI4: PDT F01/F12 NOT FOUND @0x%02x\n", RMI4_I2C_ADDR);
		hakios_geni_i2c_release(&st->i2c);
		return false;
	}
	printf("SARGO RMI4: FOUND F01=0x%02x F12=0x%02x\n", st->f01.data_base, st->f12.data_base);

	uint8_t prod[10];
	if (rmi4_read_block(st, st->f01.query_base + 11u, prod, sizeof(prod)) == NULL) {
		char name[11];
		memcpy(name, prod, 10);
		name[10] = '\0';
		printf("SARGO RMI4: product='%s' max=%ux%u polling started\n", name, st->max_x, st->max_y);
	}

	/* Wake F01 out of sleep/doze and mark configured=1 (Linux rmi_f01.c). */
	uint8_t f01_ctrl = 0;
	if (rmi4_read_block(st, st->f01.ctrl_base, &f01_ctrl, 1) == NULL) {
		uint8_t wake = (uint8_t)((f01_ctrl & ~0x03u) | 0x80u);
		const char *we = hakios_geni_i2c_write_reg(&st->i2c, RMI4_I2C_ADDR, st->f01.ctrl_base, &wake, 1);
		printf("SARGO RMI4: F01 ctrl 0x%02x -> 0x%02x (%s)\n", f01_ctrl, wake, we ? we : "ok");
		/* Clear any latched interrupt status once after wake. */
		uint8_t sts[2] = { 0 };
		(void)rmi4_read_block(st, st->f01.data_base, sts, 2);
		printf("SARGO RMI4: F01 sts=0x%02x irq=0x%02x\n", sts[0], sts[1]);
	}
	return true;
}

static void
rmi4_thread(__unused void *arg, __unused wait_result_t wr)
{
	if (rmi4_probe_and_start(&g_rmi4)) {
		rmi4_poll_loop(NULL, 0);
	}
}

void
hakios_rmi4_init(void)
{
	const struct hakios_board *board = hakios_board();
	int32_t asked = 0;
	uint32_t flip = 0;

	if (g_rmi4_started || board == NULL || strcmp(board->name, "sargo") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	printf("SARGO RMI4: init board=%s asked=%d\n", board->name, asked);

	g_rmi4_started = true;
	bzero(&g_rmi4, sizeof(g_rmi4));
	g_rmi4.probe_only = (asked < 0);
	g_rmi4.max_x = RMI4_MAX_X;
	g_rmi4.max_y = RMI4_MAX_Y;
	if (PE_parse_boot_argn("touch_flip", &flip, sizeof(flip))) {
		g_rmi4.flip_x = (flip & 1u) != 0;
		g_rmi4.flip_y = (flip & 2u) != 0;
	}

	/* Run initial probe synchronously so SARGO RMI4: lines stay visible before SpringBoard starts. */
	uint32_t pause_s = 0;
	if (PE_parse_boot_argn("rmi4_pause", &pause_s, sizeof(pause_s)) && pause_s > 0) {
		bool ok = rmi4_probe_and_start(&g_rmi4);
		if (pause_s > 30) {
			pause_s = 30;
		}
		printf("SARGO RMI4: pausing %us so you can read the lines above\n", pause_s);
		rmi4_delay_us((uint64_t)pause_s * 1000000ULL);
		if (ok) {
			thread_t th = THREAD_NULL;
			if (kernel_thread_start(rmi4_poll_loop, NULL, &th) == KERN_SUCCESS) {
				thread_deallocate(th);
			}
		}
		return;
	}

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(rmi4_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		hakios_say("sargo-rmi4: started (touchscreen=%d)\n", asked);
	} else {
		hakios_say("sargo-rmi4: failed to start polling thread\n");
	}
}
