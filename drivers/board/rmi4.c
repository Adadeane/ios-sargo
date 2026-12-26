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
#include "mmio.h"
#include "geni_i2c.h"
#include "kernel.h"
#include "log.h"

#define SARGO_QUPV3_SE9_PA          0x00a84000UL
#define SARGO_QUPV3_SE_SIZE         0x00004000UL
#define SARGO_GCC_PA                0x00100000UL
#define SARGO_GCC_SIZE              0x00060000UL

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
			hakios_say("sargo-rmi4: PDT read @0x%02x failed: %s\n", reg, err);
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
		hakios_say("sargo-rmi4: QUPv3 SE9 clocks off (ahb=%#x se1=%#x); skipping in probe mode\n", ahb, se1);
		return false;
	}
	uint32_t vote = gcc_rd(gcc, SARGO_GCC_WRAP1_VOTE_REG);
	gcc_wr(gcc, SARGO_GCC_WRAP1_VOTE_REG, vote | SARGO_GCC_WRAP1_S_AHB_BIT | SARGO_GCC_WRAP1_S1_BIT);
	for (unsigned i = 0; i < 50; i++) {
		delay(100);
		ahb = gcc_rd(gcc, SARGO_GCC_WRAP1_S_AHB_CBCR);
		se1 = gcc_rd(gcc, SARGO_GCC_WRAP1_S1_CBCR);
		if ((ahb & SARGO_GCC_CLK_OFF) == 0 && (se1 & SARGO_GCC_CLK_OFF) == 0) {
			hakios_say("sargo-rmi4: enabled QUPv3 SE9 clocks (ahb=%#x se1=%#x)\n", ahb, se1);
			return true;
		}
	}
	hakios_say("sargo-rmi4: QUPv3 SE9 clocks did not start (ahb=%#x se1=%#x); disabled safely\n", ahb, se1);
	return false;
}

static int
rmi4_poll_once(struct rmi4_state *st)
{
	/* F12 data1 holds up to 10 object records (8 bytes each). */
	uint8_t buf[RMI4_MAX_FINGERS * RMI4_F12_OBJ_BYTES];
	const char *err = rmi4_read_block(st, st->f12.data_base + 1u, buf, sizeof(buf));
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
rmi4_thread(__unused void *arg, __unused wait_result_t wr)
{
	struct rmi4_state *st = &g_rmi4;
	vm_offset_t gcc = ml_io_map(SARGO_GCC_PA, SARGO_GCC_SIZE);
	if (gcc == 0) {
		hakios_say("sargo-rmi4: cannot map GCC\n");
		return;
	}
	if (!rmi4_ensure_clocks(gcc)) {
		return;
	}

	vm_offset_t se_base = ml_io_map(SARGO_QUPV3_SE9_PA, SARGO_QUPV3_SE_SIZE);
	if (se_base == 0) {
		hakios_say("sargo-rmi4: cannot map QUPv3 SE9 @%#lx\n", SARGO_QUPV3_SE9_PA);
		return;
	}

	st->i2c.se.base = se_base;
	st->i2c.se.name = "qupv3-se9";
	st->i2c.source_hz = 19200000u;
	st->i2c.clock_select = 0;

	uint32_t fw = hakios_geni_se_rd(&st->i2c.se, GENI_SE_FW_REVISION_RO);
	uint32_t proto = (fw >> 8) & 0xffu;
	hakios_say("sargo-rmi4: QUPv3 SE9 fw=%#x proto=%u\n", fw, proto);

	if (st->probe_only) {
		hakios_say("sargo-rmi4: probe complete (touchscreen=-1)\n");
		return;
	}

	const char *err = hakios_geni_i2c_setup(&st->i2c, RMI4_BUS_HZ);
	if (err != NULL) {
		hakios_say("sargo-rmi4: GENI I2C setup failed: %s\n", err);
		return;
	}

	if (!rmi4_scan_pdt(st)) {
		hakios_say("sargo-rmi4: Synaptics RMI4 F01/F12 not found at 0x%02x; leaving bus released\n", RMI4_I2C_ADDR);
		hakios_geni_i2c_release(&st->i2c);
		return;
	}

	uint8_t prod[10];
	if (rmi4_read_block(st, st->f01.query_base + 11u, prod, sizeof(prod)) == NULL) {
		char name[11];
		memcpy(name, prod, 10);
		name[10] = '\0';
		hakios_say("sargo-rmi4: product='%s' max=%ux%u polling started\n", name, st->max_x, st->max_y);
	}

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
			delay(100000); /* 100 ms backoff on bus errors */
		} else {
			fails = 0;
			delay(rc > 0 ? RMI4_POLL_ACTIVE_US : RMI4_POLL_IDLE_US);
		}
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

	g_rmi4_started = true;
	bzero(&g_rmi4, sizeof(g_rmi4));
	g_rmi4.probe_only = (asked < 0);
	g_rmi4.max_x = RMI4_MAX_X;
	g_rmi4.max_y = RMI4_MAX_Y;
	if (PE_parse_boot_argn("touch_flip", &flip, sizeof(flip))) {
		g_rmi4.flip_x = (flip & 1u) != 0;
		g_rmi4.flip_y = (flip & 2u) != 0;
	}

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(rmi4_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		hakios_say("sargo-rmi4: started (touchscreen=%d)\n", asked);
	} else {
		hakios_say("sargo-rmi4: failed to start polling thread\n");
	}
}
