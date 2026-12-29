/*
 * Persistent ramoops log mirror for Google Pixel 3a (sargo, SDM670).
 *
 * Writes XNU's loader_log[] continuously into Pixel 3a's dedicated ramoops DRAM
 * region (0xa1800000, preserved across warm reboots). On the next boot, U-Boot's
 * `hakios log` command dumps the entire saved log straight over the already-working
 * USB ACM serial console (/dev/cu.usbmodem*) — zero photos, zero DWC3 debugging.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"

#define HKLG_PA         0xa1800000UL
#define HKLG_MAP_SIZE   0x00110000UL   /* 1 MiB log + 64 KiB headroom */
#define HKLG_MAGIC      0x474c4b48u    /* "HKLG" */
#define HKLG_MAX        (1024u * 1024u)

static volatile uint32_t *g_hklg_hdr;
static volatile char *g_hklg_buf;
static uint32_t g_hklg_pos;
static bool g_hklg_ready;

static inline void
hklg_flush(const void *addr, size_t len)
{
	uintptr_t p = (uintptr_t)addr & ~63ULL;
	uintptr_t end = (uintptr_t)addr + len;
	while (p < end) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
		p += 64;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

void
sargo_ramoops_putc(char c)
{
	if (!g_hklg_ready || g_hklg_pos >= HKLG_MAX) {
		return;
	}
	g_hklg_buf[g_hklg_pos++] = c;
	/* Flush on newline so every complete line survives sudden hangs or resets. */
	if (c == '\n') {
		g_hklg_hdr[1] = g_hklg_pos;
		g_hklg_hdr[0] = HKLG_MAGIC;
		hklg_flush((const void *)g_hklg_hdr, 16);
		size_t line_start = g_hklg_pos > 256 ? g_hklg_pos - 256 : 0;
		hklg_flush((const void *)(g_hklg_buf + line_start), g_hklg_pos - line_start);
	}
}

void
hakios_ramoops_log_init(void)
{
	const struct hakios_board *board = hakios_board();
	if (g_hklg_ready || board == NULL || strcmp(board->name, "sargo") != 0) {
		return;
	}
	vm_offset_t base = ml_io_map(HKLG_PA, HKLG_MAP_SIZE);
	if (base == 0) {
		return;
	}
	g_hklg_hdr = (volatile uint32_t *)base;
	g_hklg_buf = (volatile char *)(base + 16);
	g_hklg_pos = 0;

	/* Seed with any early boot log bytes already collected in loader_log[]. */
	extern char loader_log[];
	extern uint32_t loader_log_len;
	uint32_t n = loader_log_len;
	if (n > HKLG_MAX) {
		n = HKLG_MAX;
	}
	if (n > 0) {
		memcpy((void *)g_hklg_buf, loader_log, n);
		g_hklg_pos = n;
	}
	g_hklg_hdr[0] = HKLG_MAGIC;
	g_hklg_hdr[1] = g_hklg_pos;
	g_hklg_hdr[2] = 1;
	g_hklg_hdr[3] = 0;
	hklg_flush((const void *)g_hklg_hdr, 16 + g_hklg_pos);
	g_hklg_ready = true;
}
