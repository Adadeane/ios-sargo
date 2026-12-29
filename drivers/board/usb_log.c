/*
 * Polled DWC3 USB CDC-ACM live kernel log driver for Google Pixel 3a (sargo, SDM670).
 *
 * Streams XNU's entire loader_log[] buffer (from byte 0 onward, then live) straight
 * to /dev/cu.usbmodem* on the host Mac over the existing USB-C cable — no UART, no
 * screen pauses, and no photos required.
 *
 * Hardware (verified from dtb/sargo-stock.dtb):
 *   Controller: snps,dwc3 @ 0x0a600000 (size 0x0000d000), qcom,smmu-s1-bypass
 *   Clocks/PHY: kept alive by U-Boot (HakiOS does not call ExitBootServices)
 *
 * Gated by boot-arg `usb_log=1` on board `sargo`.
 * Uses a single background polling thread (1 ms period) and direct DMA buffers
 * with explicit cache maintenance (dc civac / dsb sy) — zero IRQ dependency.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

/* Access XNU's persistent boot/runtime log buffer (osfmk/arm64/loader_return.c). */
extern char loader_log[];
extern uint32_t loader_log_len;

#define SARGO_DWC3_PA               0x0a600000UL
#define SARGO_DWC3_SIZE             0x0000d000UL
#define SARGO_QSCRATCH_PA           0x0a6f8800UL
#define SARGO_QSCRATCH_SIZE         0x00000400UL
#define QSCRATCH_GENERAL_CFG        0x08u
#define PIPE_UTMI_CLK_SEL           (1u << 0)
#define PIPE3_PHYSTATUS_SW          (1u << 3)
#define PIPE_UTMI_CLK_DIS           (1u << 8)
#define QSCRATCH_HS_PHY_CTRL        0x10u
#define UTMI_OTG_VBUS_VALID         (1u << 20)
#define SW_SESSVLD_SEL              (1u << 28)
#define QSCRATCH_SS_PHY_CTRL        0x30u
#define LANE0_PWR_PRESENT           (1u << 24)

/* DWC3 global registers */
#define DWC3_GCTL                   0xc110u
#define DWC3_GSTS                   0xc118u
#define DWC3_GSNPSID                0xc120u
#define DWC3_GUSB2PHYCFG0           0xc200u
#define DWC3_GUSB3PIPECTL0          0xc2c0u
#define DWC3_GEVNTADRLO             0xc400u
#define DWC3_GEVNTADRHI             0xc404u
#define DWC3_GEVNTSIZ               0xc408u
#define DWC3_GEVNTCOUNT             0xc40cu

/* DWC3 device registers */
#define DWC3_DCFG                   0xc700u
#define DWC3_DCTL                   0xc704u
#define DWC3_DEVTEN                 0xc708u
#define DWC3_DSTS                   0xc70cu
#define DWC3_DALEPENA               0xc720u
#define DWC3_DEPCMDPAR2(ep)         (0xc800u + (uint32_t)(ep) * 0x10u)
#define DWC3_DEPCMDPAR1(ep)         (0xc804u + (uint32_t)(ep) * 0x10u)
#define DWC3_DEPCMDPAR0(ep)         (0xc808u + (uint32_t)(ep) * 0x10u)
#define DWC3_DEPCMD(ep)             (0xc80cu + (uint32_t)(ep) * 0x10u)

#define DWC3_GCTL_PRTCAPDIR_MASK    (3u << 12)
#define DWC3_GCTL_PRTCAP_DEVICE     (2u << 12)
#define DWC3_DCTL_CSFTRST           (1u << 30)
#define DWC3_DCTL_RUN_STOP          (1u << 31)
#define DWC3_DCTL_KEEP_CONNECT      (1u << 19)
#define DWC3_DSTS_SPEED_MASK        0x7u
#define DWC3_DSTS_HIGHSPEED         0u
#define DWC3_DSTS_FULLSPEED         1u

#define DWC3_DEVTEN_DISCONNEVT      (1u << 0)
#define DWC3_DEVTEN_USBRST          (1u << 1)
#define DWC3_DEVTEN_CONNECTDONE     (1u << 2)

/* DWC3 endpoint commands */
#define DWC3_DEPCMD_DEPSTARTCFG     0x09u
#define DWC3_DEPCMD_SETEPCONFIG     0x01u
#define DWC3_DEPCMD_SETTRANSFRES    0x02u
#define DWC3_DEPCMD_SETEPSTATE      0x03u
#define DWC3_DEPCMD_STARTTRANSFER   0x06u
#define DWC3_DEPCMD_ENDTRANSFER     0x08u
#define DWC3_DEPCMD_CMDACT          (1u << 10)
#define DWC3_DEPCMD_CMDIOC          (1u << 8)
#define DWC3_DEPCMD_HIPRI_FORCERM   (1u << 11)
#define DWC3_DEPCMD_PARAM(x)        ((uint32_t)(x) << 16)

/* Physical endpoint numbers */
#define EP0_OUT                     0u
#define EP0_IN                      1u
#define EP_BULK_OUT                 2u  /* USB EP1 OUT */
#define EP_BULK_IN                  3u  /* USB EP1 IN (live log TX) */
#define EP_INT_IN                   5u  /* USB EP2 IN (CDC notification) */

/* TRB types and flags */
#define TRB_CTRL_HWO                (1u << 0)
#define TRB_CTRL_LST                (1u << 1)
#define TRB_CTRL_IOC                (1u << 11)
#define TRB_TYPE_NORMAL             (1u << 4)
#define TRB_TYPE_CONTROL_SETUP      (2u << 4)
#define TRB_TYPE_CONTROL_STATUS2    (3u << 4)
#define TRB_TYPE_CONTROL_STATUS3    (4u << 4)
#define TRB_TYPE_CONTROL_DATA       (5u << 4)

/* Event types (Synopsys DWC3 databook):
 *   ev[0] == 0: endpoint event (DEPEVT)
 *   ev[0] == 1: non-endpoint event; ev[7:1] == 0 is device event (DEVT)
 */
#define DWC3_EVENT_TYPE_DEV         0u
#define DWC3_DEVICE_EVENT_DISCONNECT 0u
#define DWC3_DEVICE_EVENT_RESET     1u
#define DWC3_DEVICE_EVENT_CONNECT   2u

#define DWC3_DEPEVT_XFERCOMPLETE    1u
#define DWC3_DEPEVT_XFERNOTREADY    3u

#define EVT_BUF_SIZE                1024u
#define TX_CHUNK_MAX                512u
#define LIVE_RING_SIZE              (64u * 1024u)
#define LIVE_RING_MASK              (LIVE_RING_SIZE - 1u)

struct dwc3_trb {
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
} __attribute__((aligned(16)));

struct usb_ctrlrequest {
	uint8_t bRequestType;
	uint8_t bRequest;
	uint16_t wValue;
	uint16_t wIndex;
	uint16_t wLength;
} __attribute__((packed));

/* Shared lock-free live log ring fed by loader_log_putc(). */
static char g_live_ring[LIVE_RING_SIZE];
static volatile uint32_t g_live_head;
static volatile uint32_t g_live_tail;
static volatile bool g_usb_log_hook_on;
static bool g_usb_log_started;

/* Contiguous DMA region mapped via kmem_alloc_contig. */
struct usb_dma {
	uint32_t evt_buf[EVT_BUF_SIZE / 4];
	struct dwc3_trb ep0_setup_trb;
	struct dwc3_trb ep0_data_trb;
	struct dwc3_trb ep0_status_trb;
	struct dwc3_trb tx_trb;
	struct dwc3_trb rx_trb;
	struct usb_ctrlrequest setup_pkt;
	uint8_t ep0_buf[256];
	uint8_t tx_buf[TX_CHUNK_MAX];
	uint8_t rx_buf[512];
} __attribute__((aligned(4096)));

static struct usb_dma g_dma_storage __attribute__((aligned(4096)));
_Static_assert(sizeof(struct usb_dma) <= 4096, "usb_dma must fit in one 4 KiB physical page");

static vm_offset_t g_dwc3;
static struct usb_dma *g_dma;
static uint64_t g_dma_pa;
static uint32_t g_evt_pos;
static uint32_t g_tx_rsc_idx;
static bool g_tx_busy;
static bool g_configured;
static bool g_dtr;
static bool g_is_hs = true;
static bool g_ep0_in_data;
static bool g_ep0_status_out;
static bool g_ep0_out_data;
static uint32_t g_boot_sent;
static bool g_boot_dumped;
static uint32_t g_evt_total;
static uint32_t g_setup_total;
static uint32_t g_rst_total;
static uint8_t g_line_coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0x00, 0x00, 0x08 }; /* 115200 8N1 */

/* Standard USB 2.0 CDC-ACM descriptors (macOS AppleUSBCDCACMData binds natively). */
static const uint8_t usb_dev_desc[18] = {
	18, 0x01, 0x00, 0x02,       /* USB 2.0 */
	0x02, 0x00, 0x00,           /* CDC Communications */
	64,                         /* bMaxPacketSize0 */
	0x6b, 0x1d,                 /* VID 0x1d6b (Linux Foundation / gadget) */
	0x04, 0x01,                 /* PID 0x0104 (CDC ACM) */
	0x00, 0x01,                 /* bcdDevice 1.00 */
	1, 2, 3,                    /* iManufacturer, iProduct, iSerial */
	1,                          /* bNumConfigurations */
};

static const uint8_t usb_cfg_desc_hs[67] = {
	/* Configuration descriptor */
	9, 0x02, 67, 0, 2, 1, 0, 0xc0, 250,
	/* Interface 0: CDC Communication (ACM) */
	9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
	/* CDC Header Functional Descriptor */
	5, 0x24, 0x00, 0x10, 0x01,
	/* CDC Call Management Functional Descriptor */
	5, 0x24, 0x01, 0x00, 1,
	/* CDC ACM Functional Descriptor */
	4, 0x24, 0x02, 0x02,
	/* CDC Union Functional Descriptor */
	5, 0x24, 0x06, 0, 1,
	/* EP2 IN (Interrupt notification) */
	7, 0x05, 0x82, 0x03, 16, 0, 16,
	/* Interface 1: CDC Data */
	9, 0x04, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
	/* EP1 OUT (Bulk) */
	7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
	/* EP1 IN (Bulk - live log TX) */
	7, 0x05, 0x81, 0x02, 0x00, 0x02, 0,
};

static const uint8_t usb_str0[] = { 4, 0x03, 0x09, 0x04 };
static const uint8_t usb_str1[] = { 14, 0x03, 'H', 0, 'a', 0, 'k', 0, 'i', 0, 'O', 0, 'S', 0 };
static const uint8_t usb_str2[] = { 26, 0x03, 'P', 0, 'i', 0, 'x', 0, 'e', 0, 'l', 0, ' ', 0, '3', 0, 'a', 0, ' ', 0, 'L', 0, 'o', 0, 'g', 0 };
static const uint8_t usb_str3[] = { 14, 0x03, 's', 0, 'a', 0, 'r', 0, 'g', 0, 'o', 0, '1', 0 };

/* Non-blocking writer called from loader_log_putc() (interrupts disabled). */
void
sargo_usb_log_putc(char c)
{
	if (!g_usb_log_hook_on) {
		return;
	}
	uint32_t head = g_live_head;
	uint32_t next = (head + 1u) & LIVE_RING_MASK;
	if (next == g_live_tail) {
		/* Drop oldest byte instead of stalling the kernel. */
		g_live_tail = (g_live_tail + 1u) & LIVE_RING_MASK;
	}
	g_live_ring[head] = c;
	g_live_head = next;
}

static inline uint32_t
dwc_rd(uint32_t off)
{
	return *(volatile uint32_t *)(g_dwc3 + off);
}

static inline void
dwc_wr(uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(g_dwc3 + off) = val;
}

static void
usb_delay_us(uint64_t us)
{
	uint64_t start = mach_absolute_time();
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime(us * 1000ULL, &ticks);
	while ((mach_absolute_time() - start) < ticks) {
		__asm__ volatile("yield");
	}
}

static void
dcache_clean(const void *addr, size_t len)
{
	uintptr_t p = (uintptr_t)addr & ~63ULL;
	uintptr_t end = (uintptr_t)addr + len;
	while (p < end) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
		p += 64;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
dcache_inv(const void *addr, size_t len)
{
	uintptr_t p = (uintptr_t)addr & ~63ULL;
	uintptr_t end = (uintptr_t)addr + len;
	while (p < end) {
		__asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
		p += 64;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t
dma_pa(const void *ptr)
{
	return g_dma_pa + (uint64_t)((uintptr_t)ptr - (uintptr_t)g_dma);
}

static int
dwc_ep_cmd(uint32_t ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwc_wr(DWC3_DEPCMDPAR2(ep), p2);
	dwc_wr(DWC3_DEPCMDPAR1(ep), p1);
	dwc_wr(DWC3_DEPCMDPAR0(ep), p0);
	dwc_wr(DWC3_DEPCMD(ep), cmd | DWC3_DEPCMD_CMDACT);
	for (unsigned i = 0; i < 10000; i++) {
		if ((dwc_rd(DWC3_DEPCMD(ep)) & DWC3_DEPCMD_CMDACT) == 0) {
			return (int)((dwc_rd(DWC3_DEPCMD(ep)) >> 12) & 0xfu);
		}
		usb_delay_us(1);
	}
	return -1;
}

static void
dwc_ep_cfg(uint32_t ep, uint32_t type, uint32_t mps, uint32_t fifo_num, uint32_t usb_ep, uint32_t action)
{
	uint32_t p0 = (type << 1) | (mps << 3) | (fifo_num << 17) | (action << 30);
	uint32_t p1 = (1u << 8) | (1u << 10) | (usb_ep << 25); /* XferComplete + XferNotReady */
	(void)dwc_ep_cmd(ep, DWC3_DEPCMD_SETEPCONFIG, p0, p1, 0);
}

static void
dwc_ep0_start_setup(void)
{
	uint64_t pa = dma_pa(&g_dma->setup_pkt);
	g_dma->ep0_setup_trb.bpl = (uint32_t)pa;
	g_dma->ep0_setup_trb.bph = (uint32_t)(pa >> 32);
	g_dma->ep0_setup_trb.size = 8u;
	g_dma->ep0_setup_trb.ctrl = TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_TYPE_CONTROL_SETUP;
	dcache_clean(&g_dma->ep0_setup_trb, sizeof(g_dma->ep0_setup_trb));
	dcache_inv(&g_dma->setup_pkt, sizeof(g_dma->setup_pkt));
	uint64_t tpa = dma_pa(&g_dma->ep0_setup_trb);
	(void)dwc_ep_cmd(EP0_OUT, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
dwc_ep0_send(const void *data, uint32_t len)
{
	if (len > sizeof(g_dma->ep0_buf)) {
		len = sizeof(g_dma->ep0_buf);
	}
	if (len > 0) {
		memcpy(g_dma->ep0_buf, data, len);
		dcache_clean(g_dma->ep0_buf, len);
	}
	uint64_t pa = dma_pa(g_dma->ep0_buf);
	g_dma->ep0_data_trb.bpl = (uint32_t)pa;
	g_dma->ep0_data_trb.bph = (uint32_t)(pa >> 32);
	g_dma->ep0_data_trb.size = len;
	g_dma->ep0_data_trb.ctrl = TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_TYPE_CONTROL_DATA;
	dcache_clean(&g_dma->ep0_data_trb, sizeof(g_dma->ep0_data_trb));
	uint64_t tpa = dma_pa(&g_dma->ep0_data_trb);
	(void)dwc_ep_cmd(EP0_IN, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
dwc_ep0_status(uint32_t ep, bool has_data)
{
	g_dma->ep0_status_trb.bpl = 0;
	g_dma->ep0_status_trb.bph = 0;
	g_dma->ep0_status_trb.size = 0;
	g_dma->ep0_status_trb.ctrl = TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC |
	    (has_data ? TRB_TYPE_CONTROL_STATUS3 : TRB_TYPE_CONTROL_STATUS2);
	dcache_clean(&g_dma->ep0_status_trb, sizeof(g_dma->ep0_status_trb));
	uint64_t tpa = dma_pa(&g_dma->ep0_status_trb);
	(void)dwc_ep_cmd(ep, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
dwc_configure_data_eps(void)
{
	uint32_t mps = g_is_hs ? 512u : 64u;
	(void)dwc_ep_cmd(EP0_OUT, DWC3_DEPCMD_PARAM(2) | DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0);
	dwc_ep_cfg(EP_BULK_OUT, 2, mps, 0, 2, 0);   /* EP1 OUT, bulk */
	dwc_ep_cfg(EP_BULK_IN,  2, mps, 1, 3, 0);   /* EP1 IN,  bulk */
	dwc_ep_cfg(EP_INT_IN,   3, 16,  2, 5, 0);   /* EP2 IN,  intr */
	(void)dwc_ep_cmd(EP_BULK_OUT, DWC3_DEPCMD_SETTRANSFRES, 1, 0, 0);
	(void)dwc_ep_cmd(EP_BULK_IN,  DWC3_DEPCMD_SETTRANSFRES, 1, 0, 0);
	(void)dwc_ep_cmd(EP_INT_IN,   DWC3_DEPCMD_SETTRANSFRES, 1, 0, 0);
	dwc_wr(DWC3_DALEPENA, (1u << EP0_OUT) | (1u << EP0_IN) | (1u << EP_BULK_OUT) | (1u << EP_BULK_IN) | (1u << EP_INT_IN));
	g_tx_busy = false;
	g_configured = true;
}

static void
dwc_ep0_recv_data(uint32_t len)
{
	if (len > sizeof(g_dma->ep0_buf)) {
		len = sizeof(g_dma->ep0_buf);
	}
	uint64_t pa = dma_pa(g_dma->ep0_buf);
	g_dma->ep0_data_trb.bpl = (uint32_t)pa;
	g_dma->ep0_data_trb.bph = (uint32_t)(pa >> 32);
	g_dma->ep0_data_trb.size = len;
	g_dma->ep0_data_trb.ctrl = TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_TYPE_CONTROL_DATA;
	dcache_clean(&g_dma->ep0_data_trb, sizeof(g_dma->ep0_data_trb));
	g_ep0_out_data = true;
	uint64_t tpa = dma_pa(&g_dma->ep0_data_trb);
	(void)dwc_ep_cmd(EP0_OUT, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
dwc_handle_setup(void)
{
	dcache_inv(&g_dma->setup_pkt, sizeof(g_dma->setup_pkt));
	struct usb_ctrlrequest *r = &g_dma->setup_pkt;
	uint8_t type = r->bRequestType & 0x60u;
	bool in = (r->bRequestType & 0x80u) != 0;

	if (type == 0x00u) {
		/* Standard request */
		switch (r->bRequest) {
		case 0x06u: { /* GET_DESCRIPTOR */
			uint8_t dtype = (uint8_t)(r->wValue >> 8);
			uint8_t didx = (uint8_t)(r->wValue & 0xffu);
			const uint8_t *p = NULL;
			uint32_t plen = 0;
			if (dtype == 0x01u) {
				p = usb_dev_desc; plen = sizeof(usb_dev_desc);
			} else if (dtype == 0x02u) {
				p = usb_cfg_desc_hs; plen = sizeof(usb_cfg_desc_hs);
				if (!g_is_hs) {
					memcpy(g_dma->ep0_buf, usb_cfg_desc_hs, sizeof(usb_cfg_desc_hs));
					g_dma->ep0_buf[57] = 64; g_dma->ep0_buf[58] = 0;
					g_dma->ep0_buf[64] = 64; g_dma->ep0_buf[65] = 0;
					p = g_dma->ep0_buf;
				}
			} else if (dtype == 0x03u) {
				if (didx == 0) { p = usb_str0; plen = sizeof(usb_str0); }
				else if (didx == 1) { p = usb_str1; plen = sizeof(usb_str1); }
				else if (didx == 2) { p = usb_str2; plen = sizeof(usb_str2); }
				else if (didx == 3) { p = usb_str3; plen = sizeof(usb_str3); }
			}
			if (p != NULL) {
				if (plen > r->wLength) plen = r->wLength;
				g_ep0_in_data = true;
				dwc_ep0_send(p, plen);
				return;
			}
			break;
		}
		case 0x05u: { /* SET_ADDRESS */
			uint32_t dcfg = dwc_rd(DWC3_DCFG) & ~(0x7fu << 3);
			dwc_wr(DWC3_DCFG, dcfg | ((uint32_t)(r->wValue & 0x7fu) << 3));
			g_ep0_in_data = false;
			dwc_ep0_status(EP0_IN, false);
			return;
		}
		case 0x09u: /* SET_CONFIGURATION */
			dwc_configure_data_eps();
			g_ep0_in_data = false;
			dwc_ep0_status(EP0_IN, false);
			return;
		default:
			break;
		}
	} else if (type == 0x20u) {
		/* CDC ACM class requests */
		if (r->bRequest == 0x20u) { /* SET_LINE_CODING */
			if (r->wLength > 0 && r->wLength <= sizeof(g_line_coding)) {
				dwc_ep0_recv_data(r->wLength);
				return;
			}
			g_ep0_in_data = false;
			dwc_ep0_status(EP0_IN, false);
			return;
		} else if (r->bRequest == 0x21u) { /* GET_LINE_CODING */
			g_ep0_in_data = true;
			dwc_ep0_send(g_line_coding, r->wLength < 7 ? r->wLength : 7);
			return;
		} else if (r->bRequest == 0x22u) { /* SET_CONTROL_LINE_STATE */
			g_dtr = (r->wValue & 0x01u) != 0;
			g_ep0_in_data = false;
			dwc_ep0_status(EP0_IN, false);
			return;
		}
	}

	/* Default ZLP status ack for unhandled benign requests. */
	g_ep0_in_data = false;
	g_ep0_status_out = (in && r->wLength != 0);
	dwc_ep0_status(in ? EP0_OUT : EP0_IN, r->wLength != 0);
}

static void
dwc_init_ep0(void)
{
	(void)dwc_ep_cmd(EP0_OUT, DWC3_DEPCMD_DEPSTARTCFG, 0, 0, 0);
	dwc_ep_cfg(EP0_OUT, 0, 64, 0, 0, 0);
	dwc_ep_cfg(EP0_IN,  0, 64, 0, 1, 0);
	(void)dwc_ep_cmd(EP0_OUT, DWC3_DEPCMD_SETTRANSFRES, 1, 0, 0);
	(void)dwc_ep_cmd(EP0_IN,  DWC3_DEPCMD_SETTRANSFRES, 1, 0, 0);
	dwc_wr(DWC3_DALEPENA, (1u << EP0_OUT) | (1u << EP0_IN));
	dwc_ep0_start_setup();
}

static void
dwc_tx_submit(const void *buf, uint32_t len)
{
	memcpy(g_dma->tx_buf, buf, len);
	dcache_clean(g_dma->tx_buf, len);
	uint64_t pa = dma_pa(g_dma->tx_buf);
	g_dma->tx_trb.bpl = (uint32_t)pa;
	g_dma->tx_trb.bph = (uint32_t)(pa >> 32);
	g_dma->tx_trb.size = len;
	g_dma->tx_trb.ctrl = TRB_CTRL_HWO | TRB_CTRL_LST | TRB_CTRL_IOC | TRB_TYPE_NORMAL;
	dcache_clean(&g_dma->tx_trb, sizeof(g_dma->tx_trb));
	uint64_t tpa = dma_pa(&g_dma->tx_trb);
	if (dwc_ep_cmd(EP_BULK_IN, DWC3_DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0) == 0) {
		g_tx_rsc_idx = (dwc_rd(DWC3_DEPCMD(EP_BULK_IN)) >> 16) & 0x7fu;
		g_tx_busy = true;
	}
}

static void
dwc_pump_tx(void)
{
	if (!g_configured || !g_dtr || g_tx_busy) {
		return;
	}
	uint8_t chunk[TX_CHUNK_MAX];
	uint32_t n = 0;

	/* First dump the entire early boot log stored in loader_log[]. */
	if (!g_boot_dumped) {
		uint32_t total = loader_log_len;
		if (g_boot_sent < total) {
			uint32_t rem = total - g_boot_sent;
			n = rem > TX_CHUNK_MAX ? TX_CHUNK_MAX : rem;
			memcpy(chunk, &loader_log[g_boot_sent], n);
			g_boot_sent += n;
			dwc_tx_submit(chunk, n);
			return;
		}
		g_boot_dumped = true;
	}

	/* Then stream every new byte from g_live_ring live. */
	while (n < TX_CHUNK_MAX && g_live_tail != g_live_head) {
		chunk[n++] = (uint8_t)g_live_ring[g_live_tail];
		g_live_tail = (g_live_tail + 1u) & LIVE_RING_MASK;
	}
	if (n > 0) {
		dwc_tx_submit(chunk, n);
	}
}

static void
dwc_poll_events(void)
{
	uint32_t cnt = dwc_rd(DWC3_GEVNTCOUNT) & 0xfffcu;
	if (cnt == 0) {
		return;
	}
	dcache_inv(g_dma->evt_buf, EVT_BUF_SIZE);
	for (uint32_t i = 0; i < cnt; i += 4) {
		uint32_t ev = g_dma->evt_buf[g_evt_pos / 4];
		g_evt_pos = (g_evt_pos + 4u) & (EVT_BUF_SIZE - 1u);
		g_evt_total++;

		if ((ev & 1u) == 0u) {
			/* Endpoint event (DEPEVT) */
			uint32_t ep = (ev >> 1) & 0x1fu;
			uint32_t etype = (ev >> 6) & 0xfu;
			uint32_t status = (ev >> 12) & 0xfu;
			if (etype == DWC3_DEPEVT_XFERCOMPLETE) {
				if (ep == EP0_OUT) {
					if (g_ep0_out_data) {
						g_ep0_out_data = false;
						dcache_inv(g_dma->ep0_buf, 7);
						memcpy(g_line_coding, g_dma->ep0_buf, 7);
						g_ep0_in_data = false;
						dwc_ep0_status(EP0_IN, true);
					} else if (g_ep0_status_out) {
						g_ep0_status_out = false;
						dwc_ep0_start_setup();
					} else if (status == 0) {
						g_setup_total++;
						dwc_handle_setup();
					} else {
						dwc_ep0_start_setup();
					}
				} else if (ep == EP0_IN) {
					if (g_ep0_in_data) {
						g_ep0_in_data = false;
						g_ep0_status_out = true;
						dwc_ep0_status(EP0_OUT, true);
					} else {
						dwc_ep0_start_setup();
					}
				} else if (ep == EP_BULK_IN) {
					g_tx_busy = false;
				}
			}
		} else if (((ev >> 1) & 0x7fu) == DWC3_EVENT_TYPE_DEV) {
			/* Device event (DEVT) */
			uint32_t dev_ev = (ev >> 8) & 0xfu;
			if (dev_ev == DWC3_DEVICE_EVENT_DISCONNECT) {
				g_configured = false;
				g_dtr = false;
				g_tx_busy = false;
			} else if (dev_ev == DWC3_DEVICE_EVENT_RESET) {
				g_rst_total++;
				g_configured = false;
				g_dtr = false;
				g_tx_busy = false;
				g_ep0_in_data = false;
				g_ep0_status_out = false;
				g_ep0_out_data = false;
				uint32_t dcfg = dwc_rd(DWC3_DCFG) & ~(0x7fu << 3);
				dwc_wr(DWC3_DCFG, dcfg);
				dwc_init_ep0();
			} else if (dev_ev == DWC3_DEVICE_EVENT_CONNECT) {
				uint32_t spd = dwc_rd(DWC3_DSTS) & DWC3_DSTS_SPEED_MASK;
				g_is_hs = (spd == DWC3_DSTS_HIGHSPEED);
			}
		}
	}
	dwc_wr(DWC3_GEVNTCOUNT, cnt);
}

static void
usb_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	g_dwc3 = ml_io_map(SARGO_DWC3_PA, SARGO_DWC3_SIZE);
	if (g_dwc3 == 0) {
		printf("SARGO USB: cannot map DWC3 @%#lx\n", SARGO_DWC3_PA);
		return;
	}
	uint32_t snps = dwc_rd(DWC3_GSNPSID);
	printf("SARGO USB: DWC3 id=%#x dctl=%#x dsts=%#x\n", snps, dwc_rd(DWC3_DCTL), dwc_rd(DWC3_DSTS));

	g_dma = &g_dma_storage;
	bzero(g_dma, sizeof(*g_dma));
	g_dma_pa = (uint64_t)kvtophys((vm_offset_t)g_dma);
	if (g_dma_pa == 0) {
		printf("SARGO USB: kvtophys failed\n");
		return;
	}
	dcache_clean(g_dma, sizeof(*g_dma));

	/* Disconnect cleanly so macOS tears down U-Boot's /dev/cu.usbmodem* instance. */
	dwc_wr(DWC3_DCTL, dwc_rd(DWC3_DCTL) & ~DWC3_DCTL_RUN_STOP);
	usb_delay_us(150000);

	/* Soft-reset device controller only (leave PHY & GCC clocks untouched). */
	dwc_wr(DWC3_DCTL, DWC3_DCTL_CSFTRST);
	for (unsigned i = 0; i < 1000 && (dwc_rd(DWC3_DCTL) & DWC3_DCTL_CSFTRST) != 0; i++) {
		usb_delay_us(100);
	}
	usb_delay_us(20000);

	/* Qualcomm QSCRATCH glue: select UTMI clock and assert VBUS/SESSVLD override
	 * (exact sequence from U-Boot drivers/usb/dwc3/dwc3-generic.c). */
	vm_offset_t qscratch = ml_io_map(SARGO_QSCRATCH_PA, SARGO_QSCRATCH_SIZE);
	if (qscratch != 0) {
		volatile uint32_t *gcfg = (volatile uint32_t *)(qscratch + QSCRATCH_GENERAL_CFG);
		volatile uint32_t *hs   = (volatile uint32_t *)(qscratch + QSCRATCH_HS_PHY_CTRL);
		volatile uint32_t *ss   = (volatile uint32_t *)(qscratch + QSCRATCH_SS_PHY_CTRL);
		*gcfg |= PIPE_UTMI_CLK_DIS;
		usb_delay_us(100);
		*gcfg |= (PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
		usb_delay_us(100);
		*gcfg &= ~PIPE_UTMI_CLK_DIS;
		*ss |= LANE0_PWR_PRESENT;
		*hs |= (UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
		printf("SARGO USB: QSCRATCH gcfg=%#x hs=%#x ss=%#x\n", *gcfg, *hs, *ss);
	}

	/* Device mode, High-Speed default; keep PHYs awake for polled enumeration. */
	uint32_t gctl = (dwc_rd(DWC3_GCTL) & ~DWC3_GCTL_PRTCAPDIR_MASK) | DWC3_GCTL_PRTCAP_DEVICE;
	dwc_wr(DWC3_GCTL, gctl);
	dwc_wr(DWC3_GUSB2PHYCFG0, dwc_rd(DWC3_GUSB2PHYCFG0) & ~((1u << 6) | (1u << 8)));
	dwc_wr(DWC3_GUSB3PIPECTL0, dwc_rd(DWC3_GUSB3PIPECTL0) & ~(1u << 17));
	dwc_wr(DWC3_DCFG, (dwc_rd(DWC3_DCFG) & ~DWC3_DSTS_SPEED_MASK) | DWC3_DSTS_HIGHSPEED);

	/* Install event buffer with IRQ masked (bit 31) for pure polled mode. */
	uint64_t epa = dma_pa(g_dma->evt_buf);
	dwc_wr(DWC3_GEVNTADRLO, (uint32_t)epa);
	dwc_wr(DWC3_GEVNTADRHI, (uint32_t)(epa >> 32));
	dwc_wr(DWC3_GEVNTSIZ, EVT_BUF_SIZE | (1u << 31));
	dwc_wr(DWC3_GEVNTCOUNT, 0);
	g_evt_pos = 0;

	dwc_wr(DWC3_DEVTEN, DWC3_DEVTEN_DISCONNEVT | DWC3_DEVTEN_USBRST | DWC3_DEVTEN_CONNECTDONE);
	dwc_init_ep0();

	/* Enable hook and assert RUN_STOP after settle so macOS enumerates /dev/cu.usbmodem*. */
	g_usb_log_hook_on = true;
	usb_delay_us(50000);
	dwc_wr(DWC3_DCTL, DWC3_DCTL_RUN_STOP);
	printf("SARGO USB: CDC-ACM live logger started (dma_pa=%#llx dctl=%#x dsts=%#x)\n",
	    (unsigned long long)g_dma_pa, dwc_rd(DWC3_DCTL), dwc_rd(DWC3_DSTS));

	uint32_t loops = 0;
	for (;;) {
		dwc_poll_events();
		dwc_pump_tx();
		usb_delay_us(500);
		loops++;
		if (loops == 4000) {
			printf("SARGO USB: 2s status dsts=%#x ev=%u rst=%u setup=%u cfg=%d dtr=%d\n",
			    dwc_rd(DWC3_DSTS), g_evt_total, g_rst_total, g_setup_total, g_configured, g_dtr);
		}
	}
}

void
hakios_usb_log_init(void)
{
	const struct hakios_board *board = hakios_board();
	int32_t on = 0;

	if (g_usb_log_started || board == NULL || strcmp(board->name, "sargo") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("usb_log", &on, sizeof(on)) || on == 0) {
		return;
	}
	g_usb_log_started = true;

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(usb_log_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
