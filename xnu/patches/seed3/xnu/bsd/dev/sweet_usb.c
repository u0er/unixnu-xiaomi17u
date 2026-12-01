/*
 * SWEET: USB bring-up, step 1 - read-only state probe.
 *
 * The phone's USB is a Synopsys DWC3 (USB 2.0 only, maximum-speed
 * high-speed) at 0x0a600000 behind Qualcomm's dwc-usb3-msm wrapper, with a
 * QUSB2 PHY at 0x088e2000; its power domain is the USB30_PRIM GDSC and its
 * clocks come from GCC (offsets from Linux gcc-sdmmagpie.c). ABL uses this
 * controller for fastboot; this probe only reports what state it is left
 * in after `fastboot boot`. It never writes a register, and it touches the
 * DWC3 / PHY register blocks only when the GCC status registers say their
 * power domain and clocks are on (an access to a gated block would hang).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/ether_if_module.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <net/if_media.h>
#include <net/dlil.h>
#include <sys/kern_event.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>

#include "apple_usb.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
void sweet_usb_probe(void);
static void sweet_usb_gadget_start(vm_offset_t dwc);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);

#define GCC_PA                  0x00100000
#define GCC_SIZE                0x00090000
#define GCC_USB30_PRIM_GDSCR    0x0f004         /* bit 31: power on */
#define CBCR_CLK_OFF            (1u << 31)

static const struct {
	const char *name;
	uint32_t    off;
} usb_cbcr[] = {
	{ "master", 0x0f010 },
	{ "sleep", 0x0f014 },
	{ "utmi", 0x0f018 },
	{ "cfg-noc-axi", 0x0502c },
	{ "aggre-axi", 0x8201c },
	{ "ahb2phy", 0x6a004 },
	{ "clkref", 0x8c010 },
};

#define DWC3_PA                 0x0a600000
#define DWC3_SIZE               0x0000d000
#define QUSB2_PA                0x088e2000
#define QUSB2_SIZE              0x00000400

static uint32_t
usb_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

void
sweet_usb_probe(void)
{
	int enabled = 1;

	/* sweetusb=0 off, 1 (default) report state only, 2 also start the USB device */
	PE_parse_boot_argn("sweetusb", &enabled, sizeof(enabled));
	if (!enabled) {
		return;
	}
	/* SM8850 / Nezha: the GCC clock block and the QUSB2 PHY below belong to
	 * the original Sweet board (GCC 0x100000 + 0xf004, PHY 0x88e2000).
	 * Reading them here faults with esr 0x96000010 / far = base + 0xf004.
	 * ABL already hands the DWC3 over powered, clocked and in device role,
	 * and sweet_usb_gadget_start() keeps that setup, so go straight to it. */
	(void)usb_cbcr;
	vm_offset_t dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
	if (dwc == 0) {
		printf("SWEET USB: DWC3 map failed\n");
		return;
	}
	if (enabled >= 2) {
		sweet_usb_gadget_start(dwc);
	}
}

/*
 * Step 2: USB device mode with only the default control endpoint, enough
 * for the host to enumerate the phone (boot-arg sweetusb=2). ABL leaves
 * the DWC3 powered, clocked, in device mode and halted, with the PHY set
 * up, so only the device controller is restarted: soft reset, an event
 * buffer in our memory, endpoint 0, run. Events are polled from a kernel
 * thread (no interrupt), like the UFS driver. DMA is not cache coherent
 * (DT qcom,gsi-disable-io-coherency): buffers are cleaned/invalidated.
 * Register layout and the control-transfer state machine follow the
 * Synopsys DWC3 databook as used by Linux drivers/usb/dwc3 (gadget.c,
 * ep0.c).
 */
#define GCTL            0xc110
#define GEVNTADRLO      0xc400
#define GEVNTADRHI      0xc404
#define GEVNTSIZ        0xc408
#define GEVNTCOUNT      0xc40c
#define DCFG            0xc700
#define DCTL            0xc704
#define DEVTEN          0xc708
#define DSTS            0xc70c
#define DALEPENA        0xc720
#define DEPCMDPAR2(n)   (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)   (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)   (0xc808 + 0x10 * (n))
#define DEPCMD(n)       (0xc80c + 0x10 * (n))

/*
 * Qualcomm wrapper registers ("QSCRATCH", core base + 0xf8800). The
 * controller only connects (pull-up on D+) while it sees a valid VBUS
 * session; Linux dwc3-qcom forces that in software when the charger
 * reports a cable (dwc3_qcom_vbus_override_enable).
 */
#define QSCRATCH_PA             0x0a6f8800
#define QSCRATCH_HS_PHY_CTRL    0x10
#define   UTMI_OTG_VBUS_VALID   (1u << 20)
#define   SW_SESSVLD_SEL        (1u << 28)
#define QSCRATCH_SS_PHY_CTRL    0x30
#define   LANE0_PWR_PRESENT     (1u << 24)

#define DCTL_RUN_STOP   (1u << 31)
#define DCTL_CSFTRST    (1u << 30)
#define DSTS_DEVCTRLHLT (1u << 22)

#define DEPCMD_SETEPCONFIG      1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL         4
#define DEPCMD_STARTTRANSFER    6
#define DEPCMD_DEPSTARTCFG      9
#define DEPCMD_CMDACT           (1u << 10)

#define TRB_HWO         (1u << 0)
#define TRB_LST         (1u << 1)
#define TRB_ISP_IMI     (1u << 10)
#define TRB_IOC         (1u << 11)
#define TRBCTL_SETUP    (2u << 4)
#define TRBCTL_STATUS2  (3u << 4)
#define TRBCTL_STATUS3  (4u << 4)
#define TRBCTL_DATA     (5u << 4)

/* DMA area layout */
#define UD_EVT          0x0000          /* event buffer, 4 KiB */
#define UD_EVT_SIZE     0x1000
#define UD_TRB_OUT      0x1000          /* ep0 OUT TRB */
#define UD_TRB_IN       0x1010          /* ep0 IN TRB */
#define UD_TRB_RX       0x1020          /* ep1 OUT (bulk, host -> phone) */
#define UD_TRB_TX       0x1030          /* ep1 IN (bulk, phone -> host) */
#define UD_TRB_INT      0x1050          /* ep2 IN (interrupt, notifications) */
#define UD_SETUP        0x1040          /* 8-byte setup packet */
#define UD_DATA         0x1100          /* ep0 data stage, 512 bytes */
#define UD_NOTIFY       0x1300          /* 16-byte notification */
#define UD_RX           0x2000          /* one received frame (mux / ECM / NCM) */
#define UD_TX           0x2800          /* one frame to send (mux / ECM / NCM) */
#define UD_FRAME_MAX    0x800
/*
 * UD_CARPLAY needs a second, independent set of TRBs and buffers: the mux
 * function owns EP_RX/EP_TX and UD_RX/UD_TX, the NCM function owns
 * EP_NCM_RX/EP_NCM_TX and UD_NCM_RX/UD_NCM_TX.  Sharing one buffer would let
 * an NCM NTB overwrite a mux frame (or the reverse) as soon as both functions
 * have a transfer in flight, so the two functions never touch the same byte.
 *
 * Every new region starts on a 4 KiB boundary and UD_SIZE is a whole number
 * of pages, so no page is shared between two regions.
 */
#define UD_TRB_NCM_RX   0x3000          /* ep4 OUT (NCM bulk OUT) TRB */
#define UD_TRB_NCM_TX   0x4000          /* ep9 IN (NCM bulk IN) TRB */
#define UD_TRB_NCM_INT  0x5000          /* ep7 IN (NCM notification) TRB */
#define UD_NCM_NOTIFY   0x6000          /* 16-byte NCM notification */
#define UD_NCM_RX       0x7000          /* one received NTB, 2 KiB */
#define UD_NCM_TX       0x8000          /* one NTB to send, 2 KiB */
#define UD_SIZE         0x9000          /* 9 pages: one 4 KiB page per region */

/* Physical endpoints: 2n = OUT, 2n+1 = IN */
#define EP_RX           2               /* 0x01 bulk OUT */
#define EP_TX           3               /* 0x81 bulk IN */
#define EP_INT          5               /* 0x82 interrupt IN */
#define EP_NCM_RX       4               /* 0x02 bulk OUT (UD_CARPLAY) */
#define EP_NCM_INT      7               /* 0x83 interrupt IN (UD_CARPLAY) */
#define EP_NCM_TX       9               /* 0x84 bulk IN (UD_CARPLAY) */
#define TRBCTL_NORMAL   (1u << 4)

#define UD_TXQ          32

static struct {
	vm_offset_t dwc;
	vm_offset_t dma;
	uint64_t    dma_pa;
	uint32_t    evt_pos;
	int         sleep_chan;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	bool        data_in;        /* data stage direction */
	uint32_t    events;
	bool        configured;
	uint8_t     data_alt;       /* data interface alternate setting */
	int         personality;    /* UD_ECM, UD_APPLE, UD_NCM, UD_CARPLAY or UD_IAP2 */
	bool        ncm_tx_busy;    /* NCM bulk IN in flight (composite keeps it separate) */
	/*
	 * NCM 1.1 section 9.1 wants CONNECTION_SPEED_CHANGE then NETWORK_CONNECTION.
	 * The interrupt endpoint carries one transfer at a time, so the second
	 * notification waits for the first to complete: this flag is set when
	 * the connection notification is still owed.
	 */
	bool        ncm_notify_pending;
	uint32_t    rx_req;         /* bytes the armed RX TRB asked for */
	/* network */
	ifnet_t     ifp;
	lck_mtx_t  *lock;           /* TX ring and TX endpoint */
	mbuf_t      txq[UD_TXQ];
	unsigned    txq_head, txq_count;
	bool        tx_busy;
	uint64_t    rx_frames, tx_frames;
	uint32_t    bulks;
} ud;

/*
 * /dev/iap2 producer state (sweetusb=6). The composite descriptor and the
 * NCM function are unchanged; only interface 0's bulk pipe moves to user
 * space, which then speaks the iAP2 link layer (0xFF 0x55 framing,
 * DETECT/SYN) itself. One opener owns the pipe.
 */
#define UD_IAP2_RING    0x20000         /* bytes buffered from bulk-OUT */
#define UD_IAP2_CHUNK   UD_FRAME_MAX    /* one TRB per write chunk */

static struct {
	uint8_t        *rx;
	uint8_t        *stage_rx;       /* read staging, no lock held in uiomove */
	uint8_t        *stage_tx;       /* write staging, one writer only */
	uint32_t        head;           /* read index */
	uint32_t        used;
	lck_grp_t      *grp;
	lck_mtx_t      *lock;
	struct selinfo  sel;
	bool            open;
	uint32_t        dropped;
	uint64_t        in_bytes, out_bytes;
} ia;

static inline void
dwc_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(ud.dwc + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint32_t
dwc_rd(uint32_t off)
{
	return usb_rd(ud.dwc, off);
}

static void
ud_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(ud.dma_pa + off), len, TRUE);
}

static void
ud_sleep_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&ud.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwc_wr(DEPCMDPAR0(ep), p0);
	dwc_wr(DEPCMDPAR1(ep), p1);
	dwc_wr(DEPCMDPAR2(ep), p2);
	dwc_wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = dwc_rd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT)) {
			uint32_t status = (v >> 12) & 0xf;
			if (status) {
				printf("SWEET USB: ep%u cmd 0x%x status %u\n", ep, cmd & 0xf, status);
				return -1;
			}
			return 0;
		}
		delay(1);
	}
	printf("SWEET USB: ep%u cmd 0x%x timeout\n", ep, cmd & 0xf);
	return -1;
}

/* One TRB (at DMA offset trb) on physical endpoint ep. */
static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + trb);
	uint64_t bpa = ud.dma_pa + buf;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	ud_sync(trb, 16);
	if (len) {
		ud_sync(buf, len);
	}
	uint64_t tpa = ud.dma_pa + trb;
	ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
ud_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
	ud.state = EP0_SETUP;
	ud_start(0, UD_SETUP, 8, TRBCTL_SETUP);
}

static void
ud_stall(void)
{
	ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ud_start_setup();
}

/*
 * USB descriptors: a CDC-ECM (Ethernet) function, which Linux (cdc_ether)
 * and macOS drive without extra drivers. VID 0x1209 / PID 0x0001 =
 * pid.codes test ID, not a product.
 */
static const uint8_t ud_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x02, 0x00, 0x00, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t ud_cfg_desc[80] = {
	9, 2, 80, 0, 2, 1, 0, 0x80, 250,                /* config: 2 interfaces, 500 mA */
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,             /* comm interface 0: CDC ECM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* header, CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* ethernet: MAC string 4, max segment 1514 */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes, 2^(9-1) uframes */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 0: no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,             /* data interface 1 alt 1: two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};
/* The host side's MAC (ECM iMACAddress); the phone's own is ..:02 */
static const char *const ud_strings[] = {
	NULL, "ios-sweet", "Sweet iOS (USB Ethernet)", "0001", "02005E77EE01",
};
static const uint8_t ud_phone_mac[ETHER_ADDR_LEN] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 };

/*
 * Apple personality (sweetusb>=3): the interface usbmuxd looks for.
 * usbmuxd requires idVendor 0x05ac and a product id inside 0x1290..0x12af
 * (work/references/apple-usb/usbmuxd-usb.c:754-760) and picks the function by
 * class/subclass/protocol 0xff/0xfe/0x02 (usbmuxd-usb.c:446-448).
 * A single interface with two bulk endpoints is enough; the serial number is
 * this port's own, not a copy of any real device's.
 */
#define UD_ECM          0
#define UD_APPLE        1

static const uint8_t ud_apple_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
	0xac, 0x05, 0xa8, 0x12, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t ud_apple_cfg_desc[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 250,                /* config: 1 interface, 500 mA */
	9, 4, 0, 0, 2, 0xff, 0xfe, 0x02, 0,             /* usbmux function */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};
static const char *const ud_apple_strings[] = {
	NULL, "UniXNU", "UniXNU iPhone", "F2LXUNIXNU01",
};

/*
 * NCM personality (sweetusb>=4): CDC-NCM instead of CDC-ECM.
 *
 * Why NCM and not ECM: a CarPlay head unit talks IP to the phone over NCM, not
 * ECM, and NCM is the function that Apple's own gadget stack exposes
 * (com.apple.driver.AppleUSBDeviceNCM and AppleUSBEthernetDevice's NCM-Lite
 * both speak it).  ECM cannot frame more than one Ethernet packet per USB
 * transfer, which is why the industry moved to NCM's NTB batching; presenting
 * ECM to a head unit gets us nothing at C0.
 *
 * The descriptor set below is not hand-invented here: it is the exact byte
 * sequence locked as NEZHA_NCM_EXPECTED in
 * tools/ncm_ntb.py, which validates it against what Linux's cdc_ncm and
 * Windows' UsbNcm actually require (204 self-checks, including the
 * GET_NTB_PARAMETERS reply and NTB16 framing).  Any edit here must change that
 * file too -- the two are meant to stay byte-identical.
 *
 * Endpoints are EP_RX/EP_TX/EP_INT, i.e. 0x01/0x81/0x82.  That is deliberate:
 * reusing the endpoints the other personalities already drive means the TRB and
 * DMA layout is untouched, so switching personality is a descriptor change and
 * not a plumbing change.
 */
#define UD_NCM          2

static const uint8_t ud_ncm_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t ud_ncm_cfg_desc[86] = {
	9, 2, 86, 0, 2, 1, 0, 0x80, 125,               /* config: 2 interfaces, 250 mA (bMaxPower is in 2 mA units) */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,             /* if0 alt0: comm, NCM subclass 0Dh, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* CDC header, bcdCDC 0x0110 */
	5, 0x24, 0x06, 0, 1,                            /* union: master 0, slave 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* ethernet: iMAC string 4, max segment 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, 0x00,                /* NCM: bcdNcmVersion 0x0100, caps 0x00 */
	7, 5, 0x82, 0x03, 64, 0, 1,                     /* ep 0x82 interrupt IN, 64 bytes, 1 uframe */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,             /* data alt 0: CDC data, proto 01h, no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,             /* data alt 1: same, two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};
/*
 * Index 4 is the MAC the host adopts for its own end of the link, so it must be
 * the PHONE's address: iMACAddress in the ethernet functional descriptor is what
 * Linux hands to usbnet_get_ethernet_addr().  Same value as ud_phone_mac.
 */
static const char *const ud_ncm_strings[] = {
	NULL, "UniXNU", "UniXNU iPhone (NCM)", "F2LXUNIXNU01", "02005E77EE02",
};

/*
 * Composite personality (sweetusb>=5): ONE configuration that carries BOTH the
 * usbmux/iAP2 function and the CDC-NCM function.  That is what gate C0 asks
 * for, and it is the one thing the two existing personalities cannot do:
 * UD_APPLE advertises only 05ac:12a8 FF/FE/02 and UD_NCM only 1209:0001
 * 02/0D/00, so a host sees either iAP2 or NCM, never both.
 *
 * Interface 0 is descriptor-identical to the UD_APPLE function (FF/FE/02, the
 * bulk pair 0x81/0x01) and the device keeps Apple's 05ac:12a8 with a product
 * id inside usbmuxd's 0x1290..0x12af window, so usbmuxd still binds the mux
 * function.  Interfaces 1 and 2 are the CDC-NCM function: control interface 1
 * (02/0D/00) with the 16-byte interrupt endpoint 0x83, data interface 2
 * (0A/00/01) with alt 0/alt 1 and the bulk pair 0x84/0x02.  The functional
 * descriptors are the same bytes as the UD_NCM set; only the interface numbers,
 * the endpoint addresses and the notification wIndex differ.
 *
 * Endpoint addresses follow the DWC3 2n = OUT / 2n+1 = IN rule, so the physical
 * endpoints are 0x81 -> ep3 and 0x01 -> ep2 (mux, reused from UD_APPLE) plus
 * 0x83 -> ep7, 0x84 -> ep9 and 0x02 -> ep4 (NCM, new).  The NCM function gets
 * its own TRBs and DMA buffers (UD_TRB_NCM_*, UD_NCM_*) so mux frames and NCM
 * NTBs can be in flight at the same time without sharing a buffer.
 */
#define UD_CARPLAY      3
#define UD_IAP2         4

static const uint8_t ud_carplay_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
	0xac, 0x05, 0xa8, 0x12, 0x00, 0x01, 1, 2, 3, 1,
};
/*
 * wTotalLength must equal sizeof(this array).  Sum of the bLength bytes:
 *   9                        configuration
 *   9 + 7 + 7                interface 0 (mux, 2 EPs) and its two bulk EPs
 *   9                        interface 1 (NCM control, 1 EP)
 *   5 + 5 + 13 + 6           CDC header, union, ethernet, NCM
 *   7                        interrupt EP 0x83
 *   9 + 9 + 7 + 7            interface 2 alt 0, alt 1, and their bulk EPs
 * = 109 bytes.  The array is declared without a bound so sizeof() is the exact
 * element count; the typedefs below turn a wrong count into a compile error
 * instead of a configuration a host silently rejects.
 */
static const uint8_t ud_carplay_cfg_desc[] = {
	9, 2, 109, 0, 3, 1, 0, 0x80, 125,            /* config: 3 interfaces, bMaxPower 125 (2 mA units) */
	9, 4, 0, 0, 2, 0xff, 0xfe, 0x02, 0,          /* if0: Apple mux / iAP2, 2 endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,             /* EP 0x81 bulk IN 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,             /* EP 0x01 bulk OUT 512 */
	9, 4, 1, 0, 1, 0x02, 0x0d, 0x00, 0,          /* if1 alt0: CDC-NCM control, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                   /* CDC header, bcdCDC 0x0110 */
	5, 0x24, 0x06, 1, 2,                         /* union: master if1, slave if2 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,  /* ethernet: iMAC string 4, max segment 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, 0x00,             /* NCM: bcdNcmVersion 0x0100, capabilities 0x00 */
	7, 5, 0x83, 0x03, 16, 0, 1,                  /* EP 0x83 interrupt IN, 16 bytes, 1 uframe */
	9, 4, 2, 0, 0, 0x0a, 0x00, 0x01, 0,          /* if2 alt0: CDC data, protocol 01h, no endpoints */
	9, 4, 2, 1, 2, 0x0a, 0x00, 0x01, 0,          /* if2 alt1: same, two bulk endpoints */
	7, 5, 0x84, 0x02, 0x00, 0x02, 0,             /* EP 0x84 bulk IN 512 */
	7, 5, 0x02, 0x02, 0x00, 0x02, 0,             /* EP 0x02 bulk OUT 512 */
};
/*
 * Index 4 is the MAC the host adopts for its own end of the NCM link (the
 * iMACAddress of the ethernet functional descriptor), exactly as in the UD_NCM
 * table.  Indices 1..3 are the ones usbmuxd reads.
 */
static const char *const ud_carplay_strings[] = {
	NULL, "UniXNU", "UniXNU iPhone", "F2LXUNIXNU01", "02005E77EE02",
};

typedef char ud_carplay_dev_desc_must_be_18_bytes[(sizeof(ud_carplay_dev_desc) == 18) ? 1 : -1];
typedef char ud_carplay_cfg_desc_must_be_109_bytes[(sizeof(ud_carplay_cfg_desc) == 109) ? 1 : -1];

/*
 * Personality predicates.  UD_CARPLAY runs both functions, so every place that
 * used to ask "is this the Apple personality" / "is this the NCM personality"
 * asks whether that function exists instead.  For UD_ECM / UD_APPLE / UD_NCM the
 * answer is identical to the old test, which is what keeps sweetusb=0..4
 * byte-for-byte unchanged.
 */
static inline bool
ud_has_mux(void)
{
	return ud.personality == UD_APPLE || ud.personality == UD_CARPLAY ||
	    ud.personality == UD_IAP2;
}

static inline bool
ud_has_ncm(void)
{
	return ud.personality == UD_NCM || ud.personality == UD_CARPLAY ||
	    ud.personality == UD_IAP2;
}

/*
 * UD_IAP2 is the composite descriptor with interface 0 handed to user space:
 * same three interfaces and endpoints, but the mux function on if0 is a raw
 * pipe (/dev/iap2) instead of an in-kernel usbmux connection.
 */
static inline bool
ud_is_composite(void)
{
	return ud.personality == UD_CARPLAY || ud.personality == UD_IAP2;
}

/*
 * Interface numbers of the NCM function.  The plain UD_NCM/UD_ECM sets put the
 * control interface at 0 and the data interface at 1; the composite set puts
 * them at 1 and 2 because interface 0 is the mux there.  The notification
 * wIndex and the SET_INTERFACE/GET_INTERFACE target are derived from these, so
 * there is one place to get them wrong instead of three.
 */
static unsigned
ud_ncm_ctrl_ifnum(void)
{
	return ud_is_composite() ? 1 : 0;
}

static unsigned
ud_ncm_data_ifnum(void)
{
	return ud_ncm_ctrl_ifnum() + 1;
}

/*
 * GET_NTB_PARAMETERS reply (NCM 1.1 section 6.2.1, 28 bytes).
 *
 * Field order is wLength, bmNtbFormatsSupported, dwNtbInMaxSize, wNdpInDivisor,
 * wNdpInPayloadRemainder, wNdpInAlignment, wPadding1, dwNtbOutMaxSize,
 * wNdpOutDivisor, wNdpOutPayloadRemainder, wNdpOutAlignment,
 * wNtbOutMaxDatagrams -- 10 u16s and 2 u32s, no padding.  (An earlier draft of
 * tools/ncm_ntb.py declared wNdpOutAlignment as u8 and the struct came out 27
 * bytes; that is what the layout check in that file now guards.)
 *
 * bmNtbFormatsSupported advertises NTB-16 ONLY.  Advertising NTB-32 makes
 * Windows set m_Use32BitNtb and send 32-bit NTH32/NDP32 headers we do not parse,
 * and makes Linux issue SET_NTB_FORMAT.  NTB-32 buys nothing at 2 KiB.
 *
 * 2 KiB in/out because UD_RX and UD_TX are 2 KiB each (UD_FRAME_MAX); it is the
 * NCM minimum and it is a legal value, so no DMA rework is needed.
 * Alignment 4 / remainder 0 / divisor 4 keeps datagram starts 4-byte aligned.
 */
static const uint8_t ud_ncm_ntb_params[28] = {
	28, 0,                          /* wLength */
	0x01, 0x00,                     /* bmNtbFormatsSupported: NTB-16 only */
	0x00, 0x08, 0x00, 0x00,         /* dwNtbInMaxSize 2048 */
	4, 0, 0, 0,                     /* wNdpInDivisor 4, remainder 0 */
	4, 0, 0, 0,                     /* wNdpInAlignment 4, wPadding1 0 */
	0x00, 0x08, 0x00, 0x00,         /* dwNtbOutMaxSize 2048 */
	4, 0, 0, 0,                     /* wNdpOutDivisor 4, remainder 0 */
	4, 0,                           /* wNdpOutAlignment 4 */
	8, 0,                           /* wNtbOutMaxDatagrams 8 */
};

/* NCM class requests (CDC NCM 1.1 Table 6-1) and NTB signatures. */
#define NCM_GET_NTB_PARAMETERS      0x80
#define NCM_GET_NTB_FORMAT          0x83
#define NCM_SET_NTB_FORMAT          0x84
#define NCM_GET_NTB_INPUT_SIZE      0x85
#define NCM_SET_NTB_INPUT_SIZE      0x86
#define NCM_SET_ETHERNET_PACKET_FILTER 0x43
#define NCM_NTH16_SIGNATURE         0x484d434e      /* "NCMH" */
#define NCM_NDP16_NOCRC_SIGNATURE   0x304d434e      /* "NCM0" */
#define NCM_NTH16_LEN               12
#define NCM_NDP16_LEN               8
#define NCM_DPE16_LEN               4
#define NCM_NTB_MAX                 2048
#define NCM_MAX_DATAGRAMS           8

static uint32_t ud_ncm_sequence;
static uint32_t ud_ncm_in_max = NCM_NTB_MAX;

static uint32_t
ud_string(unsigned idx, uint8_t *out)
{
	const char *const *tab;
	unsigned n;
	const char *str;

	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;   /* en-US */
		return 4;
	}
	if (ud_is_composite()) {
		/* Tested first: this set must expose both the three Apple indices
		 * usbmuxd reads and index 4, the NCM iMACAddress. */
		tab = ud_carplay_strings;
		n = sizeof(ud_carplay_strings) / sizeof(ud_carplay_strings[0]);
	} else if (ud_has_mux()) {
		tab = ud_apple_strings;
		n = sizeof(ud_apple_strings) / sizeof(ud_apple_strings[0]);
	} else if (ud_has_ncm()) {
		tab = ud_ncm_strings;
		n = sizeof(ud_ncm_strings) / sizeof(ud_ncm_strings[0]);
	} else {
		tab = ud_strings;
		n = sizeof(ud_strings) / sizeof(ud_strings[0]);
	}
	if (idx >= n) {
		return 0;
	}
	str = tab[idx];
	n = 2;
	for (; *str && n < 126; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

static void ud_rx_arm(void);
static void ud_ncm_rx_arm(void);
static void ud_tx_kick_locked(void);
static void ud_apple_tx_kick(void);
static void iap2_rx_push(const uint8_t *buf, uint32_t len);
static void iap2_quiesce(void);
static void ud_link_event(bool up);
static void ud_carrier_publish(const char *why);

/*
 * ---- CDC-NCM framing (personality UD_NCM) ----
 *
 * NCM batches several Ethernet frames into one USB transfer ("NTB").  The
 * layout is: a 12-byte NTH16 header, then one or more NDP16 datagram tables
 * (we always emit exactly one), each holding {offset,length} pairs that point
 * back into the same buffer, then the frames themselves.
 *
 * The 4-byte datagram table alignment is why the payload starts at a fixed
 * offset: the table grows with the datagram count, so if the payload began
 * right after the table we would have to know the count before copying.  A
 * fixed 56-byte header area (= 12 + 8 + (NCM_MAX_DATAGRAMS+1)*4) makes the
 * builder a single forward pass and costs 32 bytes out of 2048.
 */
#define NCM_NDP16_CRC_SIGNATURE     0x314d434e      /* "NCM1" */
#define NCM_NTB_PAYLOAD_OFF         56

/* Explicit little-endian accessors.  The wire format is little-endian for every
 * field; these avoid relying on struct packing and stay correct if the buffer
 * is not naturally aligned for a given field. */
static void
ud_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static uint16_t
ud_get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static void
ud_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static uint32_t
ud_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Hand one received Ethernet frame to the stack. Returns true if it was queued. */
static bool
ud_if_input(const uint8_t *frame, size_t len)
{
	mbuf_t m = NULL;
	struct ifnet_stat_increment_param stats = {};

	if (ud.ifp == NULL) {
		return false;
	}
	/*
	 * One mbuf with a 2 KiB cluster holds any frame. (mbuf_allocpacket may
	 * return a first mbuf of length 0: stripping the header from it panicked
	 * "Failed mbuf validity check: len -14".)
	 */
	if (mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) != 0 ||
	    mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) != 0 ||
	    !(mbuf_flags(m) & MBUF_EXT) || mbuf_maxlen(m) < len) {
		if (m != NULL) {
			mbuf_freem(m);
		}
		return false;
	}
	memcpy(mbuf_data(m), frame, len);
	mbuf_setlen(m, len);
	mbuf_pkthdr_setlen(m, len);
	void *frame_header = mbuf_data(m);
	mbuf_pkthdr_setrcvif(m, ud.ifp);
	mbuf_pkthdr_setheader(m, frame_header);
	mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
	(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
	stats.packets_in = 1;
	stats.bytes_in = len;
	ifnet_input(ud.ifp, m, &stats);
	return true;
}

/*
 * Build one NTB from the transmit queue.  Returns the number of bytes to submit
 * on the bulk-IN endpoint, or 0 when nothing was queued.  ud.lock held.
 *
 * Frames that do not fit are left in the queue for the next NTB rather than
 * dropped, so a large burst just takes more transfers.
 */
static uint32_t
ud_ncm_ntb_build(uint8_t *out, uint32_t cap)
{
	uint32_t off = NCM_NTB_PAYLOAD_OFF;
	unsigned count = 0;
	uint8_t *dpe = out + NCM_NTH16_LEN + NCM_NDP16_LEN;

	while (ud.txq_count > 0 && count < NCM_MAX_DATAGRAMS) {
		mbuf_t m = ud.txq[ud.txq_head];
		size_t len = mbuf_pkthdr_len(m);

		if (len < ETHER_HDR_LEN || len > ETHER_MAX_LEN - ETHER_CRC_LEN) {
			ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
			ud.txq_count--;
			mbuf_freem(m);
			continue;
		}
		if (off + len > cap) {
			break;
		}
		mbuf_copydata(m, 0, len, out + off);
		ud_put16(dpe + count * NCM_DPE16_LEN, (uint16_t)off);
		ud_put16(dpe + count * NCM_DPE16_LEN + 2, (uint16_t)len);
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
		ud.txq_count--;
		mbuf_freem(m);
		off += len;
		count++;
	}
	if (count == 0) {
		return 0;
	}
	/*
	 * The datagram table must end with a {0,0} pair.  This is not cosmetic:
	 * Linux's cdc_ncm_rx_verify_ndp16() computes the entry count as
	 * (wLength - 8) / 4 and then subtracts one, i.e. it never processes the
	 * last pair -- so without the terminator the final datagram is invisible
	 * to the host.
	 */
	ud_put16(dpe + count * NCM_DPE16_LEN, 0);
	ud_put16(dpe + count * NCM_DPE16_LEN + 2, 0);

	off = (off + 3u) & ~3u;         /* wBlockLength must stay 4-aligned */
	if (off > cap) {
		return 0;
	}
	ud_put32(out, NCM_NTH16_SIGNATURE);
	ud_put16(out + 4, NCM_NTH16_LEN);
	ud_put16(out + 6, (uint16_t)ud_ncm_sequence++);
	ud_put16(out + 8, (uint16_t)off);
	ud_put16(out + 10, NCM_NTH16_LEN);

	uint32_t ndp_len = NCM_NDP16_LEN + (count + 1) * NCM_DPE16_LEN;
	ud_put32(out + NCM_NTH16_LEN, NCM_NDP16_NOCRC_SIGNATURE);
	ud_put16(out + NCM_NTH16_LEN + 4, (uint16_t)ndp_len);
	ud_put16(out + NCM_NTH16_LEN + 6, 0);   /* wNextNdpIndex: single NDP */
	return off;
}

/*
 * Deliver every datagram of one received NTB.  Returns the number of frames
 * handed to the stack.
 *
 * Every index and length is checked against the received block length before it
 * is used: this buffer is filled by the host, so nothing here may be trusted.
 */
static unsigned
ud_ncm_ntb_parse(const uint8_t *ntb, uint32_t len)
{
	unsigned delivered = 0;

	if (len < NCM_NTH16_LEN + NCM_NDP16_LEN + NCM_DPE16_LEN) {
		return 0;
	}
	if (ud_get32(ntb) != NCM_NTH16_SIGNATURE) {
		return 0;
	}
	uint32_t block = ud_get16(ntb + 8);
	uint32_t ndp = ud_get16(ntb + 10);
	if (block > len) {
		block = len;
	}
	if (ndp + NCM_NDP16_LEN + NCM_DPE16_LEN > block) {
		return 0;
	}
	uint32_t sig = ud_get32(ntb + ndp);
	if (sig != NCM_NDP16_NOCRC_SIGNATURE && sig != NCM_NDP16_CRC_SIGNATURE) {
		return 0;
	}
	uint32_t nlen = ud_get16(ntb + ndp + 4);
	if (nlen < NCM_NDP16_LEN + NCM_DPE16_LEN || ndp + nlen > block) {
		return 0;
	}
	unsigned pairs = (nlen - NCM_NDP16_LEN) / NCM_DPE16_LEN;
	if (pairs == 0) {
		return 0;
	}
	unsigned usable = pairs - 1;    /* the last pair is the terminator */
	for (unsigned i = 0; i < usable; i++) {
		const uint8_t *e = ntb + ndp + NCM_NDP16_LEN + i * NCM_DPE16_LEN;
		uint32_t index = ud_get16(e);
		uint32_t dlen = ud_get16(e + 2);

		if (index == 0 && dlen == 0) {
			break;
		}
		if (dlen < ETHER_HDR_LEN || dlen > ETHER_MAX_LEN - ETHER_CRC_LEN) {
			continue;
		}
		if (index < NCM_NTB_PAYLOAD_OFF || index + dlen > block) {
			continue;
		}
		if (ud_if_input(ntb + index, dlen)) {
			delivered++;
		}
	}
	return delivered;
}

/* NETWORK_CONNECTION notification: the host brings its link up on it. */
static void
ud_notify_connected(void)
{
	bool      composite = ud_is_composite();
	uint32_t  buf = composite ? UD_NCM_NOTIFY : UD_NOTIFY;
	uint8_t  *n = (uint8_t *)(ud.dma + buf);

	n[0] = 0xa1; n[1] = 0x00;       /* NETWORK_CONNECTION */
	n[2] = 1; n[3] = 0;             /* wValue: connected */
	n[4] = (uint8_t)ud_ncm_ctrl_ifnum(); n[5] = 0; /* wIndex: control if */
	n[6] = 0; n[7] = 0;             /* wLength: no payload */
	ud_start_trb(composite ? EP_NCM_INT : EP_INT,
	    composite ? UD_TRB_NCM_INT : UD_TRB_INT, buf, 8, TRBCTL_NORMAL);
}

/*
 * CONNECTION_SPEED_CHANGE (CDC 1.2 section 6.3.3): 8-byte header plus an 8-byte payload
 * carrying the downlink rate first and the uplink rate second, both in bits/s.
 *
 * NCM 1.1 section 9.1 asks for this BEFORE NETWORK_CONNECTION.  Linux's own f_ncm does
 * the same (ncm_notify() starts in the SPEED state), and a host that never sees
 * the speed notification keeps its carrier rate at zero, which on some stacks
 * suppresses IPv6 router solicitation.
 */
static void
ud_notify_speed(uint32_t downlink, uint32_t uplink)
{
	bool      composite = ud_is_composite();
	uint32_t  buf = composite ? UD_NCM_NOTIFY : UD_NOTIFY;
	uint8_t  *n = (uint8_t *)(ud.dma + buf);

	n[0] = 0xa1; n[1] = 0x2a;       /* CONNECTION_SPEED_CHANGE */
	n[2] = 0; n[3] = 0;             /* wValue */
	n[4] = (uint8_t)ud_ncm_ctrl_ifnum(); n[5] = 0; /* wIndex: control if */
	n[6] = 8; n[7] = 0;             /* wLength: 8 */
	ud_put32(n + 8, downlink);
	ud_put32(n + 12, uplink);
	ud_start_trb(composite ? EP_NCM_INT : EP_INT,
	    composite ? UD_TRB_NCM_INT : UD_TRB_INT, buf, 16, TRBCTL_NORMAL);
}

/* SET_CONFIGURATION(1): bulk IN/OUT and the interrupt endpoint. */
static void
ud_configure(void)
{
	if (ud.configured) {
		return;
	}
	if (ud_is_composite()) {
		/*
		 * Composite: five endpoints in one configuration.  mux keeps
		 * EP_RX/EP_TX (0x01/0x81) configured exactly as the UD_APPLE path
		 * configures them; NCM adds its own bulk pair (0x02 -> ep4,
		 * 0x84 -> ep9) and the notification endpoint (0x83 -> ep7, 16-byte
		 * packets as the descriptor advertises).
		 *
		 * DEPSTARTCFG/DEPCFG use the same parameters as the UD_APPLE path:
		 * ep0 was configured when the controller started, so this is a
		 * reconfiguration of an existing configuration.
		 */
		if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
		    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
		    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
		    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
		    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
		    ud_epcmd(EP_NCM_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_NCM_RX << 25), 0) ||
		    ud_epcmd(EP_NCM_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
		    ud_epcmd(EP_NCM_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_NCM_TX << 25), 0) ||
		    ud_epcmd(EP_NCM_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
		    ud_epcmd(EP_NCM_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
		    (1u << 8) | (8u << 16) | ((uint32_t)EP_NCM_INT << 25), 0) ||
		    ud_epcmd(EP_NCM_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
			printf("SWEET USB: composite endpoints setup failed\n");
			return;
		}
		dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) |
		    (1u << EP_NCM_RX) | (1u << EP_NCM_TX) | (1u << EP_NCM_INT));
		ud.configured = true;
		/* NCM reset state (NCM 1.1 section 6.3.4), as in the UD_NCM path. */
		ud_ncm_sequence = 0;
		ud_ncm_in_max = NCM_NTB_MAX;
		ud_rx_arm();            /* mux bulk OUT on EP_RX */
		ud_ncm_rx_arm();        /* NCM bulk OUT on EP_NCM_RX */
		if (ud.personality == UD_IAP2) {
			wakeup(&ia);
			selwakeup(&ia.sel);
			printf("SWEET IAP2: if0 handed to /dev/iap2\n");
		} else {
			apple_usbmux_link_up();
		}
		printf("SWEET USB: carplay composite endpoints configured\n");
		return;
	}
	if (ud_has_mux()) {
		if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
		    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
		    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
		    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
		    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
			printf("SWEET USB: usbmux endpoints setup failed\n");
			return;
		}
		dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX));
		ud.configured = true;
		apple_usbmux_link_up();
		ud_rx_arm();
		printf("SWEET USB: usbmux endpoints configured\n");
		return;
	}
	/*
	 * UD_ECM and UD_NCM share this path: same three endpoints, same packet
	 * sizes.  Two details differ and both are driven by the descriptors.
	 *
	 * The interrupt endpoint's max packet is 64 for NCM because
	 * ud_ncm_cfg_desc declares 64 and CONNECTION_SPEED_CHANGE needs 16 bytes
	 * of notification -- a 16-byte endpoint would still fit it, but the
	 * controller must agree with what we advertised or the host's SETUP
	 * validation fails.  ECM keeps 16.
	 *
	 * DEPCFG's "action" field (bits 1..2) is 3 (modify) here rather than 2,
	 * because ep0 was already configured at SET_CONFIGURATION time and this
	 * is a reconfiguration, not a first configuration.
	 */
	unsigned int_mps = ud_has_ncm() ? 64 : 16;

	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    ud_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    ud_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | ((uint32_t)int_mps << 3) | (2u << 17),
	    (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    ud_epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("SWEET USB: data endpoints setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, dwc_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	ud.configured = true;
	if (ud_has_ncm()) {
		/* NCM reset state (NCM 1.1 section 6.3.4): sequence to 0 and the IN NTB
		 * size back to dwNtbInMaxSize.  Entering alt 0 is defined as a
		 * reset, so a host that re-selects the configuration starts clean. */
		ud_ncm_sequence = 0;
		ud_ncm_in_max = NCM_NTB_MAX;
	}
	ud_rx_arm();
	printf("SWEET USB: %s endpoints configured\n",
	    ud_has_ncm() ? "NCM" : "ECM");
}

static void
ud_setup(void)
{
	const uint8_t *st = (const uint8_t *)(ud.dma + UD_SETUP);
	uint8_t *data = (uint8_t *)(ud.dma + UD_DATA);
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)(st[2] | st[3] << 8);
	uint16_t index = (uint16_t)(st[4] | st[5] << 8);
	uint16_t length = (uint16_t)(st[6] | st[7] << 8);
	uint32_t n = 0;
	bool ok = true;

	printf("SWEET USB: setup %02x %02x %04x %04x len %u\n", type, req, value, index, length);
	ud.data_in = (type & 0x80) != 0;
	if ((type & 0x60) == 0x20) {    /* class request */
		if (ud_has_ncm()) {
			/*
			 * NCM class requests.  Only three are mandatory for
			 * Linux cdc_ncm and Windows UsbNcm to bind, and only
			 * GET_NTB_PARAMETERS has a fixed reply; everything
			 * else either has a harmless trivial answer or is
			 * genuinely optional (both hosts STALL or ignore it).
			 *
			 * Requests are accepted on BOTH interfaces.  A host
			 * is allowed to address the control requests to
			 * either the communication interface or the data
			 * interface, and Linux's f_ncm answers them
			 * regardless, so gating on `index` would only create
			 * a failure mode.
			 */
			switch (req) {
			case NCM_GET_NTB_PARAMETERS:
				memcpy(data, ud_ncm_ntb_params, sizeof(ud_ncm_ntb_params));
				n = sizeof(ud_ncm_ntb_params);
				break;
			case NCM_GET_NTB_INPUT_SIZE: {
				/* 4-byte or 8-byte form depending on the host's
				 * bmNetworkCapabilities bit D5.  We advertise
				 * D5 = 0 (4-byte), but answer a longer request
				 * with the 8-byte form anyway rather than
				 * STALLing a legal request. */
				ud_put32(data, ud_ncm_in_max);
				n = (length >= 8) ? 8 : 4;
				if (n == 8) {
					ud_put32(data + 4, 0);  /* wNtbInMaxSize hi/lo split when NTB-32 */
				}
				break;
			}
			case NCM_SET_NTB_INPUT_SIZE:
				/* wLength must be 4 or 8; anything else is a
				 * malformed request and STALL is correct. */
				if (length != 4 && length != 8) {
					ok = false;
				} else {
					/* The value arrives in the OUT data
					 * stage, which this driver does not
					 * implement for class requests: accept
					 * the request and keep our own maximum.
					 * Both hosts tolerate it because they
					 * only need it to not STALL. */
					printf("SWEET USB: NCM SET_NTB_INPUT_SIZE len %u accepted\n", length);
				}
				break;
			case NCM_GET_NTB_FORMAT:
				data[0] = 0; data[1] = 0;       /* NTB-16 */
				n = 2;
				break;
			case NCM_SET_NTB_FORMAT:
				if (length != 0 || value != 0) {
					ok = false;     /* only NTB-16 supported */
				}
				break;
			case NCM_SET_ETHERNET_PACKET_FILTER:
				/* Accept and ignore: we pass every frame up
				 * anyway, which is what the "filter not set"
				 * default in the NCM spec allows. */
				break;
			default:
				ok = false;
				break;
			}
			printf("SWEET USB: NCM request 0x%02x index %u len %u -> %s %u\n",
			    req, index, length, ok ? "ok" : "stall", n);
		} else {
			ok = (length == 0);
		}
	} else if ((type & 0x60) == 0x40) {
		/*
		 * Apple vendor requests.  usbmuxd asks GET_MODE (0x45) and switches
		 * with SET_MODE (0x52); it tolerates a STALL, but Apple's own driver
		 * probes for it, so answer the same way a phone in "initial mode"
		 * does: 3:3:3:0.  Everything stays in one configuration.
		 */
		if (req == 0x45) {
			data[0] = 3; data[1] = 3; data[2] = 3; data[3] = 0;
			n = 4;
		} else if (req == 0x52) {
			printf("SWEET USB: vendor SET_MODE %u ignored\n", index);
		} else {
			ok = false;
		}
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (req == 6) {          /* GET_DESCRIPTOR */
		const uint8_t *dd = ud_dev_desc;
		const uint8_t *cd = ud_cfg_desc;

		if (ud_is_composite()) {
			dd = ud_carplay_dev_desc;
			cd = ud_carplay_cfg_desc;
		} else if (ud_has_mux()) {
			dd = ud_apple_dev_desc;
			cd = ud_apple_cfg_desc;
		} else if (ud_has_ncm()) {
			dd = ud_ncm_dev_desc;
			cd = ud_ncm_cfg_desc;
		}
		switch (value >> 8) {
		case 1: memcpy(data, dd, 18); n = 18; break;
		case 2: memcpy(data, cd, cd[2] | (cd[3] << 8)); n = cd[2] | (cd[3] << 8); break;
		case 3: n = ud_string(value & 0xff, data); ok = n != 0; break;
		default: ok = false; break;
		}
	} else if (req == 5) {          /* SET_ADDRESS: takes effect now (DWC3 handles the timing) */
		uint32_t dcfg = dwc_rd(DCFG) & ~(0x7fu << 3);
		dwc_wr(DCFG, dcfg | ((uint32_t)(value & 0x7f) << 3));
		printf("SWEET USB: address %u\n", value & 0x7f);
	} else if (req == 9) {          /* SET_CONFIGURATION */
		if (value == 1) {
			ud_configure();
		} else {
			/* The host dropped the configuration, so every interface is
			 * back at alt 0 and the NCM link is down even though the
			 * endpoints stay enabled for the host's re-select. */
			ud.data_alt = 0;
		}
		ud_carrier_publish("set_configuration");
		printf("SWEET USB: configured (%u)\n", value);
	} else if (req == 8) {          /* GET_CONFIGURATION */
		data[0] = ud.configured ? 1 : 0; n = 1;
	} else if (req == 0) {          /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 11) {         /* SET_INTERFACE */
		/* Data interface number: 1 in the UD_ECM/UD_NCM sets, 2 in the
		 * composite set (interface 1 is the NCM control interface there). */
		if (index == ud_ncm_data_ifnum()) {
			ud.data_alt = (uint8_t)value;
			if (value == 1 && ud.configured) {
				if (ud_has_ncm()) {
					/*
					 * NCM 1.1 section 9.1: the speed notification
					 * comes FIRST, then the connection
					 * notification.  The interrupt
					 * endpoint carries one transfer at a
					 * time, so they cannot both be armed
					 * back to back -- the completion of
					 * the speed one queues the other
					 * (see the EP_INT completion path).
					 */
					ud.ncm_notify_pending = true;
					ud_notify_speed(0x00e1f505, 0x00e1f505); /* 100 Mb/s both ways */
				} else {
					ud_notify_connected();
				}
				ud_carrier_publish("set_interface alt1");
			} else if (value == 0 && ud.configured && ud_has_ncm()) {
				/* Back to alt 0 = NCM reset (section 6.3.4). */
				ud_ncm_sequence = 0;
				ud_ncm_in_max = NCM_NTB_MAX;
				ud_carrier_publish("set_interface alt0");
			}
		}
	} else if (req == 10) {         /* GET_INTERFACE */
		data[0] = index == ud_ncm_data_ifnum() ? ud.data_alt : 0; n = 1;
	} else if (req == 1 || req == 3) { /* CLEAR/SET_FEATURE (halt, remote wakeup) */
	} else {
		ok = false;
	}
	if (!ok) {
		ud_stall();
		return;
	}
	if (length == 0) {
		ud.state = EP0_WAIT_STATUS2;    /* status stage on XferNotReady */
		return;
	}
	ud.state = EP0_DATA;
	if (ud.data_in) {
		if (n > length) {
			n = length;
		}
		ud_start(1, UD_DATA, n, TRBCTL_DATA);
	} else {
		ud_start(0, UD_DATA, 64, TRBCTL_DATA);  /* OUT data is not used here */
	}
}

/* ---- network interface (ue0) ---- */

static void
ud_rx_arm(void)
{
	/* The mux function runs at packet granularity so that a bulk transfer
	 * never depends on the host appending a zero-length packet. The mux
	 * layer does the reassembly.  The composite personality follows the same
	 * rule for EP_RX; its NCM function is armed separately by ud_ncm_rx_arm. */
	if (ud_has_mux()) {
		ud.rx_req = 512;
	} else {
		/* ECM: one frame per transfer.  NCM: one OR MORE frames per
		 * transfer, so the receive buffer is the whole NTB maximum --
		 * the host sizes its NTB from dwNtbOutMaxSize, which we advertise
		 * as NCM_NTB_MAX, and a short buffer would truncate it. */
		ud.rx_req = UD_FRAME_MAX;
	}
	printf("SWEET USB: rx arm %u bytes\n", ud.rx_req);
	ud_start_trb(EP_RX, UD_TRB_RX, UD_RX, ud.rx_req, TRBCTL_NORMAL);
}

static void
ud_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_RX);
	ud_sync(UD_TRB_RX, 16);
	uint32_t len = ud.rx_req - (t[2] & 0xffffff);
	ud_sync(UD_RX, ud.rx_req);
	if (ud_has_mux()) {
		if (ud.rx_frames < 12) {
			const uint8_t *p = (const uint8_t *)(ud.dma + UD_RX);
			printf("SWEET USB: bulk rx len %u/%u %02x %02x %02x %02x "
			    "%02x %02x %02x %02x\n", len, ud.rx_req,
			    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
		}
		ud.rx_frames++;
		if (len != 0 && len <= ud.rx_req) {
			if (ud.personality == UD_IAP2) {
				iap2_rx_push((const uint8_t *)(ud.dma + UD_RX), len);
			} else {
				apple_usbmux_input((const uint8_t *)(ud.dma + UD_RX), len);
			}
		}
		if (ud.personality != UD_IAP2) {
			ud_apple_tx_kick();
		}
		ud_rx_arm();
		return;
	}
	/*
	 * A composite personality has already returned above: there EP_RX carries
	 * mux frames and the NCM NTB arrives on EP_NCM_RX instead.  So reaching
	 * here means the plain UD_NCM personality, whose NCM function owns EP_RX
	 * and UD_RX.
	 */
	if (ud_has_ncm()) {
		/*
		 * NCM: the bulk-OUT transfer carries one NTB holding zero or more
		 * Ethernet frames.  One transfer always maps to at least one
		 * datagram, so there is no per-frame re-arming to do here; the
		 * next transfer is armed after parsing.
		 */
		if (len != 0) {
			unsigned got = ud_ncm_ntb_parse((const uint8_t *)(ud.dma + UD_RX), len);
			if (ud.rx_frames < 12) {
				printf("SWEET USB: NCM rx ntb %u bytes -> %u frames\n", len, got);
			}
		}
		ud.rx_frames++;
		ud_rx_arm();
		return;
	}
	if (ud.ifp != NULL && len >= ETHER_HDR_LEN && len <= ETHER_MAX_LEN) {
		ud_if_input((const uint8_t *)(ud.dma + UD_RX), len);
	}
	ud_rx_arm();
}

/*
 * NCM bulk-OUT of the composite personality: its own endpoint, TRB and
 * buffer, so a mux frame arriving on EP_RX at the same time is untouched.
 * One NTB is at most dwNtbOutMaxSize == NCM_NTB_MAX == UD_FRAME_MAX (2048),
 * which is why the transfer is always armed with UD_FRAME_MAX.
 */
static void
ud_ncm_rx_arm(void)
{
	ud_start_trb(EP_NCM_RX, UD_TRB_NCM_RX, UD_NCM_RX, UD_FRAME_MAX, TRBCTL_NORMAL);
}

/* EP_NCM_RX completion: one NTB holding zero or more Ethernet frames. */
static void
ud_ncm_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(ud.dma + UD_TRB_NCM_RX);
	uint32_t len;

	ud_sync(UD_TRB_NCM_RX, 16);
	len = UD_FRAME_MAX - (t[2] & 0xffffff);
	ud_sync(UD_NCM_RX, UD_FRAME_MAX);
	if (len != 0) {
		unsigned got = ud_ncm_ntb_parse((const uint8_t *)(ud.dma + UD_NCM_RX), len);
		if (ud.rx_frames < 12) {
			printf("SWEET USB: NCM rx ntb %u bytes -> %u frames\n", len, got);
		}
	}
	ud.rx_frames++;
	ud_ncm_rx_arm();
}

/* Start the next queued frame if the IN endpoint is idle. ud.lock held. */
static void
ud_tx_kick_locked(void)
{
	if (ud_has_ncm()) {
		/*
		 * NCM batches: drain as many queued frames as fit into one NTB.
		 * The zero-length-packet rule changes shape here -- the NTB block
		 * length is what must not be a multiple of 512, not each frame,
		 * because the host reads the NTB in bulk transfers whose end it
		 * detects from wBlockLength.
		 *
		 * In the composite personality NCM has its own endpoint and buffer,
		 * and it must also keep its own busy flag: ud.tx_busy belongs to the
		 * mux there, and sharing it would let one transfer of the mux make
		 * NCM believe an NTB is still in flight (and the reverse), stalling
		 * one function behind the other.
		 */
		bool      composite = ud_is_composite();
		bool     *busy = composite ? &ud.ncm_tx_busy : &ud.tx_busy;
		uint32_t  buf = composite ? UD_NCM_TX : UD_TX;
		uint32_t  trb = composite ? UD_TRB_NCM_TX : UD_TRB_TX;
		unsigned  ep = composite ? EP_NCM_TX : EP_TX;
		uint32_t n;

		if (*busy || !ud.configured) {
			return;
		}
		n = ud_ncm_ntb_build((uint8_t *)(ud.dma + buf), NCM_NTB_MAX);
		if (n == 0) {
			return;
		}
		/* Force a short packet when the NTB is a multiple of 512. */
		if ((n % 512) == 0 && n < NCM_NTB_MAX) {
			((uint8_t *)(ud.dma + buf))[n++] = 0;
		}
		*busy = true;
		ud.tx_frames++;
		ud_start_trb(ep, trb, buf, n, TRBCTL_NORMAL);
		return;
	}
	while (!ud.tx_busy && ud.txq_count > 0 && ud.configured) {
		mbuf_t m = ud.txq[ud.txq_head];
		ud.txq_head = (ud.txq_head + 1) % UD_TXQ;
		ud.txq_count--;
		size_t len = mbuf_pkthdr_len(m);
		if (len > ETHER_MAX_LEN - ETHER_CRC_LEN) {
			mbuf_freem(m);
			continue;
		}
		mbuf_copydata(m, 0, len, (void *)(ud.dma + UD_TX));
		mbuf_freem(m);
		/* A frame of a multiple of 512 bytes would need a zero-length
		 * packet to end it; one pad byte does the same (IP ignores it). */
		if ((len % 512) == 0) {
			((uint8_t *)(ud.dma + UD_TX))[len++] = 0;
		}
		ud.tx_busy = true;
		ud.tx_frames++;
		ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, (uint32_t)len, TRBCTL_NORMAL);
	}
}

/* Apple function: one mux frame per bulk-IN transfer, packet sized. */
static void
ud_apple_tx_kick(void)
{
	uint32_t n;

	if (ud.personality == UD_IAP2 || !ud_has_mux() ||
	    !ud.configured || ud.tx_busy) {
		return;
	}
	n = apple_usbmux_next_tx((uint8_t *)(ud.dma + UD_TX), 512);
	if (n == 0) {
		return;
	}
	ud.tx_busy = true;
	ud.tx_frames++;
	printf("SWEET USB: bulk tx submit %u bytes\n", n);
	ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, n, TRBCTL_NORMAL);
}

static errno_t
ud_if_output(ifnet_t ifp, mbuf_t m)
{
	lck_mtx_lock(ud.lock);
	if (ud.personality == UD_APPLE) {
		/* Apple personality owns the TX buffer for mux frames;
		 * drop Ethernet output from ue0 so the two don't collide.
		 * Deliberately NOT ud_has_mux(): in the composite personality the
		 * NCM function has its own buffer, so Ethernet output from ue0 is
		 * queued for the NCM bulk-IN endpoint by the code below. */
		lck_mtx_unlock(ud.lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	if (ud.txq_count == UD_TXQ || !ud.configured) {
		lck_mtx_unlock(ud.lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, mbuf_pkthdr_len(m), 0);
	ud.txq[(ud.txq_head + ud.txq_count) % UD_TXQ] = m;
	ud.txq_count++;
	ud_tx_kick_locked();
	lck_mtx_unlock(ud.lock);
	return 0;
}

/*
 * Link state for configd (KernelEventMonitor reads SIOCGIFMEDIA and the
 * KEV_DL_LINK_ON/OFF events; IPMonitor does not route through a service
 * whose interface has no active link).
 */
static void
ud_link_event(bool up)
{
	if (ud.ifp != NULL) {
		dlil_post_msg(ud.ifp, KEV_DL_SUBCLASS, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF, NULL, 0, FALSE);
	}
}

/*
 * Carrier has exactly ONE source of truth: ud_carrier_up().  SIOCGIFMEDIA (what
 * configd's KernelEventMonitor reads), the KEV_DL_LINK_ON/OFF event and the
 * console line all call it, so the ring cannot disagree with the state the
 * stack acts on.
 *
 * It is a LINK property, not a traffic property: ue0 carries frames whenever
 * ud.configured is true (ud_if_output only checks that), and a host that
 * leaves the NCM data interface at alt 0 still hands us NTBs.  That is why
 * "rx/tx frames" could never prove the link was up.
 */
static bool
ud_carrier_up(void)
{
	if (!ud.configured) {
		return false;
	}
	/* NCM 1.1 section 6.2.2: alt 0 is the reset state of the data interface,
	 * so the NCM link only exists at alt 1.  ECM and the Apple mux have a
	 * single altsetting, where "configured" is the whole answer. */
	if (ud_has_ncm()) {
		return ud.data_alt == 1;
	}
	return true;
}

/*
 * Publish a carrier transition once: the console line whose boot-time
 * acceptance token is "ue0 carrier=1", plus the link event that belongs with
 * it.  A repeated state prints nothing, so re-selects and re-enumerations
 * cannot fake a second link-up.
 */
static void
ud_carrier_publish(const char *why)
{
	static int last = -1;
	int        up = ud_carrier_up() ? 1 : 0;

	if (up == last) {
		return;
	}
	last = up;
	ud_link_event(up != 0);
	printf("SWEET USB: ue0 carrier=%d (configured %u data_alt %u, %s)\n",
	    up, ud.configured ? 1 : 0, (unsigned)ud.data_alt, why);
}

static errno_t
ud_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		struct ifmediareq *ifmr = (struct ifmediareq *)data;
		user_addr_t list = (cmd == SIOCGIFMEDIA64) ?
		    ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		int media = IFM_ETHER | IFM_AUTO;
		ifmr->ifm_current = media;
		ifmr->ifm_active = ud_carrier_up() ? (IFM_ETHER | IFM_1000_T | IFM_FDX) : media;
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (ud_carrier_up() ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			ifmr->ifm_count = 1;
			return copyout(&media, list, sizeof(media));
		}
		ifmr->ifm_count = 1;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
ud_if_detach(ifnet_t ifp __unused)
{
}

/* ue0, 192.168.7.2/24 (the host side is 192.168.7.1). */
static void
ud_if_create(void)
{
	struct ifnet_init_eparams init;
	static lck_grp_t *grp;

	grp = lck_grp_alloc_init("sweet_usb", LCK_GRP_ATTR_NULL);
	ud.lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);

	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "sweet-usb-ecm";
	init.uniqueid_len = sizeof("sweet-usb-ecm") - 1;
	init.name = "ue";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.type = IFT_ETHER;
	init.output = ud_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = ud_if_ioctl;
	init.detach = ud_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	if (ifnet_allocate_extended(&init, &ud.ifp) != 0) {
		printf("SWEET USB: ifnet_allocate failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(ud.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(ud.ifp, sizeof(struct ether_header));
	ifnet_set_mtu(ud.ifp, ETHERMTU);
	ifnet_set_baudrate(ud.ifp, 480000000);
	ifnet_set_flags(ud.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	if (ifnet_attach(ud.ifp, NULL) != 0) {
		printf("SWEET USB: ifnet_attach failed\n");
		ud.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(ud.ifp, ud_phone_mac, ETHER_ADDR_LEN);

	errno_t err = proto_plumb(PF_INET, ud.ifp);
	socket_t so = NULL;
	if (err == 0) {
		err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	}
	if (err == 0) {
		struct ifaliasreq ifra;
		bzero(&ifra, sizeof(ifra));
		snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "ue0");
		struct sockaddr_in *a = (struct sockaddr_in *)&ifra.ifra_addr;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xc0a80702);         /* 192.168.7.2 */
		a = (struct sockaddr_in *)&ifra.ifra_mask;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xffffff00);
		a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xc0a807ff);
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	ifnet_set_flags(ud.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	printf("SWEET USB: ue0 192.168.7.2/24 %s (err %d)\n", err ? "NOT configured" : "up", err);
}


/* ---- /dev/iap2: raw if0 producer (sweetusb=6) ---- */

static void
iap2_rx_push(const uint8_t *buf, uint32_t len)
{
	uint32_t tail, first;

	lck_mtx_lock(ia.lock);
	if (!ia.open) {
		ia.dropped += len;
		lck_mtx_unlock(ia.lock);
		return;
	}
	if (UD_IAP2_RING - ia.used < len) {
		if (ia.dropped == 0) {
			printf("SWEET IAP2: rx ring full, dropping (reader stalled)\n");
		}
		ia.dropped += len;
		lck_mtx_unlock(ia.lock);
		return;
	}
	tail = (ia.head + ia.used) % UD_IAP2_RING;
	first = MIN(len, UD_IAP2_RING - tail);
	memcpy(ia.rx + tail, buf, first);
	if (len > first) {
		memcpy(ia.rx, buf + first, len - first);
	}
	ia.used += len;
	ia.in_bytes += len;
	lck_mtx_unlock(ia.lock);
	wakeup(&ia);
	selwakeup(&ia.sel);
}

/* Bus reset: the endpoint dropped our TRB, so the writer must not wait on it. */
static void
iap2_quiesce(void)
{
	lck_mtx_lock(ia.lock);
	ud.tx_busy = false;
	ia.head = ia.used = 0;
	lck_mtx_unlock(ia.lock);
	wakeup(&ia);
	selwakeup(&ia.sel);
}

static int
iap2_open(dev_t dev __unused, int flags __unused, int devtype __unused,
    proc_t p __unused)
{
	lck_mtx_lock(ia.lock);
	if (ia.open) {
		lck_mtx_unlock(ia.lock);
		return EBUSY;
	}
	ia.open = true;
	ia.head = ia.used = 0;
	ia.dropped = 0;
	ia.in_bytes = ia.out_bytes = 0;
	lck_mtx_unlock(ia.lock);
	printf("SWEET IAP2: producer opened /dev/iap2\n");
	return 0;
}

static int
iap2_close(dev_t dev __unused, int flags __unused, int devtype __unused,
    proc_t p __unused)
{
	uint64_t in, out;
	uint32_t dropped;

	lck_mtx_lock(ia.lock);
	ia.open = false;
	in = ia.in_bytes;
	out = ia.out_bytes;
	dropped = ia.dropped;
	ia.head = ia.used = 0;
	lck_mtx_unlock(ia.lock);
	wakeup(&ia);
	selwakeup(&ia.sel);
	printf("SWEET IAP2: producer closed, in %llu out %llu dropped %u\n",
	    in, out, dropped);
	return 0;
}

static int
iap2_read(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	int err = 0;

	while (uio_resid(uio) > 0) {
		uint32_t n, i;

		lck_mtx_lock(ia.lock);
		while (ia.used == 0) {
			if (!ia.open) {
				lck_mtx_unlock(ia.lock);
				return 0;
			}
			err = msleep(&ia, ia.lock, PRIBIO | PCATCH, "iap2rd", NULL);
			if (err) {
				lck_mtx_unlock(ia.lock);
				return err;
			}
		}
		n = MIN(ia.used, (uint32_t)uio_resid(uio));
		n = MIN(n, UD_IAP2_CHUNK);
		for (i = 0; i < n; i++) {
			ia.stage_rx[i] = ia.rx[(ia.head + i) % UD_IAP2_RING];
		}
		ia.head = (ia.head + n) % UD_IAP2_RING;
		ia.used -= n;
		lck_mtx_unlock(ia.lock);
		if ((err = uiomove((caddr_t)ia.stage_rx, (int)n, uio)) != 0) {
			return err;
		}
	}
	return 0;
}

static int
iap2_write(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	int err = 0;

	while (uio_resid(uio) > 0) {
		uint32_t n = MIN((uint32_t)uio_resid(uio), UD_IAP2_CHUNK);

		if ((err = uiomove((caddr_t)ia.stage_tx, (int)n, uio)) != 0) {
			break;
		}
		lck_mtx_lock(ia.lock);
		while (!err && ia.open && (!ud.configured || ud.tx_busy)) {
			/* A bus reset clears configured/tx_busy outside this lock, so
			 * a wakeup can be lost; the timeout keeps the writer making
			 * progress instead of sleeping on a transfer that will never
			 * complete. */
			struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };

			err = msleep(&ia, ia.lock, PRIBIO | PCATCH, "iap2wr", &ts);
			if (err == EWOULDBLOCK) {
				err = 0;
			}
		}
		if (!err && !ia.open) {
			err = EIO;
		}
		if (!err) {
			memcpy((void *)(ud.dma + UD_TX), ia.stage_tx, n);
			ud.tx_busy = true;
			ia.out_bytes += n;
			ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, n, TRBCTL_NORMAL);
		}
		lck_mtx_unlock(ia.lock);
		if (err) {
			printf("SWEET IAP2: write %u failed, err %d\n", n, err);
			break;
		}
	}
	return err;
}

static int
iap2_select(dev_t dev __unused, int which, void *wql, proc_t p)
{
	int ready = 0;

	lck_mtx_lock(ia.lock);
	if (which == FREAD) {
		ready = ia.used != 0;
	} else if (which == FWRITE) {
		ready = ud.configured && !ud.tx_busy;
	}
	if (!ready) {
		selrecord(p, &ia.sel, wql);
	}
	lck_mtx_unlock(ia.lock);
	return ready;
}

static const struct cdevsw iap2_cdevsw = {
	.d_open     = iap2_open,
	.d_close    = iap2_close,
	.d_read     = iap2_read,
	.d_write    = iap2_write,
	.d_ioctl    = eno_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_ttys     = NULL,
	.d_select   = iap2_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

static int
iap2_dev_init(void)
{
	vm_offset_t va = 0;
	int major;

	if (ia.lock != NULL) {
		return 0;
	}
	ia.grp = lck_grp_alloc_init("sweet_iap2", LCK_GRP_ATTR_NULL);
	ia.lock = lck_mtx_alloc_init(ia.grp, LCK_ATTR_NULL);
	if (kmem_alloc(kernel_map, &va, round_page(UD_IAP2_RING),
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		printf("SWEET IAP2: no rx ring\n");
		return ENOMEM;
	}
	ia.rx = (uint8_t *)va;
	if (kmem_alloc(kernel_map, &va, round_page(2 * UD_IAP2_CHUNK),
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		printf("SWEET IAP2: no staging buffer\n");
		return ENOMEM;
	}
	ia.stage_rx = (uint8_t *)va;
	ia.stage_tx = ia.stage_rx + UD_IAP2_CHUNK;
	major = cdevsw_add(-1, &iap2_cdevsw);
	if (major < 0) {
		printf("SWEET IAP2: cdevsw_add failed\n");
		return ENXIO;
	}
	if (devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
	    0660, "iap2") == NULL) {
		printf("SWEET IAP2: devfs node failed\n");
		return ENXIO;
	}
	printf("SWEET IAP2: /dev/iap2 producer node ready\n");
	return 0;
}

static void
ud_event(uint32_t ev)
{
	if (ev & 1) {                   /* device event */
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 1) {        /* USB reset */
			dwc_wr(DCFG, dwc_rd(DCFG) & ~(0x7fu << 3));
			/*
			 * A reset drops every non-EP0 endpoint the controller had.
			 * Clearing ud.configured is what makes the next
			 * SET_CONFIGURATION rebuild them: without it the gadget
			 * answers on EP0 only and bulk never comes back (seen in
			 * the field when Windows re-enumerated the device after
			 * the driver install).  The mux link goes down with it so
			 * the host starts from a fresh version handshake.
			 */
			ud.configured = false;
			ud.data_alt = 0;         /* a USB reset returns every interface to alt 0 */
			ud.tx_busy = false;
			ud.ncm_tx_busy = false;
			ud.rx_req = 0;
			ud.state = EP0_SETUP;
			ud.ncm_notify_pending = false;
			ud_ncm_sequence = 0;
			ud_ncm_in_max = NCM_NTB_MAX;
			if (ud_has_mux()) {
				if (ud.personality == UD_IAP2) {
					iap2_quiesce();
				} else {
					apple_usbmux_link_down();
				}
			}
			ud_carrier_publish("bus_reset");
			printf("SWEET USB: bus reset (endpoints rebuilt on next SET_CONFIGURATION)\n");
		} else if (type == 2) { /* connect done */
			uint32_t speed = dwc_rd(DSTS) & 7;
			/* ep0 max packet: 64 at high/full speed (modify action) */
			ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (0u << 25), 0);
			ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
			    (1u << 8) | (1u << 10) | (1u << 25), 0);
			printf("SWEET USB: connected, speed %u\n", speed);
		} else if (type == 0) {
			printf("SWEET USB: disconnect\n");
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f;
	unsigned type = (ev >> 6) & 0xf;
	unsigned status = (ev >> 12) & 0xf;

	/* bulk endpoints are where the mux traffic lives; log every event for
	 * them (they are rare) so a stuck pipe shows up as a missing event */
	if ((ep == EP_RX || ep == EP_TX) && ud.events < 4000) {
		printf("SWEET USB: bulk ev ep%u type%u status%u\n", ep, type, status);
	}

	if (ep == EP_RX && type == 1) {
		ud_rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		if (ud_has_mux()) {
			if (ud.personality == UD_IAP2) {
				lck_mtx_lock(ia.lock);
				ud.tx_busy = false;
				lck_mtx_unlock(ia.lock);
				wakeup(&ia);
				selwakeup(&ia.sel);
			} else {
				ud.tx_busy = false;
				ud_apple_tx_kick();
			}
			return;
		}
		lck_mtx_lock(ud.lock);
		ud.tx_busy = false;
		ud_tx_kick_locked();
		lck_mtx_unlock(ud.lock);
		return;
	}
	/*
	 * Composite personality: the NCM function owns a second endpoint
	 * triplet, so its completions are dispatched apart from the mux ones.
	 * The mux never generates these endpoint numbers, so the branches are
	 * dead for the other personalities.
	 */
	if (ep == EP_NCM_RX && type == 1) {
		ud_ncm_rx_done();
		return;
	}
	if (ep == EP_NCM_TX && type == 1) {
		lck_mtx_lock(ud.lock);
		ud.ncm_tx_busy = false;
		ud_tx_kick_locked();
		lck_mtx_unlock(ud.lock);
		return;
	}
	if (ep == EP_NCM_INT && type == 1) {
		if (ud.ncm_notify_pending) {
			ud.ncm_notify_pending = false;
			ud_notify_connected();
		}
		return;
	}
	/*
	 * Interrupt endpoint completion.  Used only by NCM, which owes the host a
	 * NETWORK_CONNECTION after the CONNECTION_SPEED_CHANGE that SET_INTERFACE
	 * queued (NCM 1.1 section 9.1 order).
	 */
	if (ep == EP_INT && type == 1) {
		if (ud.ncm_notify_pending) {
			ud.ncm_notify_pending = false;
			ud_notify_connected();
		}
		return;
	}
	if (ep > 1) {
		return;
	}
	/*
	 * Control transfer state machine (Linux dwc3 ep0.c): SETUP completes ->
	 * request handled; the data stage (if any) is started right away; the
	 * status stage is started when the controller reports XferNotReady
	 * with status "control status"; its completion re-arms SETUP.
	 */
	if (type == 1) {                /* XferComplete */
		switch (ud.state) {
		case EP0_SETUP:
			ud_sync(UD_SETUP, 8);
			ud_setup();
			break;
		case EP0_DATA:
			ud.state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			ud_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2) { /* XferNotReady, control status phase */
		if (ud.state == EP0_WAIT_STATUS2 || ud.state == EP0_WAIT_STATUS3) {
			uint32_t ctl = ud.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
			ud.state = EP0_STATUS;
			ud_start(ep, UD_DATA, 0, ctl);
		}
	}
}

static void
ud_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t ticks = 0;
	for (;;) {
		uint32_t count = dwc_rd(GEVNTCOUNT) & 0xffff;
		if (count) {
			ud_sync(UD_EVT, UD_EVT_SIZE);
			for (uint32_t done = 0; done < count; done += 4) {
				uint32_t ev = *(volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos);
				ud.evt_pos = (ud.evt_pos + 4) % UD_EVT_SIZE;
				if (ud.events++ < 200) {
					printf("SWEET USB: event 0x%08x\n", ev);
				}
				ud_event(ev);
			}
			dwc_wr(GEVNTCOUNT, count);
		}
		if (ud_has_mux()) {
			ud_apple_tx_kick();
		}
		if ((++ticks % 30000) == 0) {
			printf("SWEET USB: ue0 rx %llu tx %llu frames\n", ud.rx_frames, ud.tx_frames);
		}
		ud_sleep_ms(1);
	}
}

/*
 * Live console log over USB Ethernet: every 100 ms the new bytes of the
 * console ring (bsd/dev/sweet_ufs.c) go as UDP datagrams to
 * 192.168.7.1:5140 (on the PC: nc -ukl 5140). Starts with the last 64 KiB
 * so the boot is included. Nothing here may print (it would feed itself).
 * Boot-arg sweetusblog=0 disables it.
 */
extern uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
extern uint64_t sweet_log_position(void);

static void
ud_log_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char chunk[1400];
	socket_t so = NULL;
	struct sockaddr_in to;
	uint64_t pos = sweet_log_position();

	pos = pos > 65536 ? pos - 65536 : 0;
	bzero(&to, sizeof(to));
	to.sin_len = sizeof(to);
	to.sin_family = AF_INET;
	to.sin_port = htons(5140);
	to.sin_addr.s_addr = htonl(0xc0a80701);         /* 192.168.7.1 */
	for (;;) {
		ud_sleep_ms(100);
		if (!ud.configured) {
			continue;
		}
		if (so == NULL && sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, NULL, &so) != 0) {
			so = NULL;
			continue;
		}
		uint32_t n;
		while ((n = sweet_log_copy(&pos, chunk, sizeof(chunk))) > 0) {
			struct iovec iov = { .iov_base = chunk, .iov_len = n };
			struct msghdr msg = {
				.msg_name = &to, .msg_namelen = sizeof(to),
				.msg_iov = &iov, .msg_iovlen = 1,
			};
			size_t sent = 0;
			if (sock_send(so, &msg, 0, &sent) != 0) {
				break;          /* no route/ARP yet: retry later */
			}
		}
	}
}

static void
sweet_usb_gadget_start(vm_offset_t dwc)
{
	thread_t thread;

	ud.dwc = dwc;
	if (kmem_alloc_contig(kernel_map, &ud.dma, UD_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("SWEET USB: no DMA memory\n");
		return;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)ud.dma);
	if (!pn) {
		return;
	}
	ud.dma_pa = ptoa_64(pn);
	{
		int mode = 1;

		PE_parse_boot_argn("sweetusb", &mode, sizeof(mode));
		ud.personality = (mode >= 6) ? UD_IAP2 :
		    (mode >= 5) ? UD_CARPLAY :
		    (mode >= 4) ? UD_NCM : (mode >= 3) ? UD_APPLE : UD_ECM;
		printf("SWEET USB: personality %s (sweetusb=%d)\n",
		    ud.personality == UD_IAP2 ? "carplay-iap2" :
		    ud.personality == UD_CARPLAY ? "carplay-composite" :
		    ud.personality == UD_NCM ? "cdc-ncm" :
		    ud.personality == UD_APPLE ? "apple-usbmux" : "cdc-ecm", mode);
		if (ud.personality == UD_IAP2) {
			(void)iap2_dev_init();
		}
	}
	/* Always create ue0 so userspace network configuration is happy,
	 * even in the Apple personality where bulk endpoints carry mux
	 * protocol instead of Ethernet frames. */
	ud_if_create();

	/* Device controller soft reset (PHY and global setup stay as ABL left them). */
	dwc_wr(DCTL, DCTL_CSFTRST);
	int i;
	for (i = 0; i < 500 && (dwc_rd(DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	printf("SWEET USB: soft reset %s after %d ms, GCTL 0x%08x DCFG 0x%08x\n",
	    (dwc_rd(DCTL) & DCTL_CSFTRST) ? "STUCK" : "done", i, dwc_rd(GCTL), dwc_rd(DCFG));
	if (dwc_rd(DCTL) & DCTL_CSFTRST) {
		return;
	}

	dwc_wr(GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
	dwc_wr(GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
	dwc_wr(GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);     /* interrupt masked: polled */
	dwc_wr(GEVNTCOUNT, dwc_rd(GEVNTCOUNT) & 0xffff);
	ud.evt_pos = 0;

	/* High speed, address 0 */
	uint32_t dcfg = dwc_rd(DCFG) & ~(7u | (0x7fu << 3));
	dwc_wr(DCFG, dcfg | 0);
	/* Events: disconnect, USB reset, connect done */
	dwc_wr(DEVTEN, 0x7);

	/* Endpoint 0 OUT/IN: start config, control type, max packet 512 until connect done. */
	if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) ||
	    ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("SWEET USB: endpoint 0 setup failed\n");
		return;
	}
	dwc_wr(DALEPENA, 0x3);
	ud_start_setup();

	vm_offset_t qs = ml_io_map(QSCRATCH_PA, 0x100);
	if (qs != 0) {
		uint32_t hs = usb_rd(qs, QSCRATCH_HS_PHY_CTRL), ss = usb_rd(qs, QSCRATCH_SS_PHY_CTRL);
		printf("SWEET USB: QSCRATCH HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x GENERAL_CFG 0x%08x\n",
		    hs, ss, usb_rd(qs, 0x08));
		*(volatile uint32_t *)(qs + QSCRATCH_HS_PHY_CTRL) = hs | UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL;
		*(volatile uint32_t *)(qs + QSCRATCH_SS_PHY_CTRL) = ss | LANE0_PWR_PRESENT;
		__asm__ volatile ("dsb sy" ::: "memory");
		printf("SWEET USB: VBUS override on: HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x\n",
		    usb_rd(qs, QSCRATCH_HS_PHY_CTRL), usb_rd(qs, QSCRATCH_SS_PHY_CTRL));
	}

	dwc_wr(DCTL, dwc_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (dwc_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	printf("SWEET USB: running (DSTS 0x%08x after %d ms), DMA at 0x%llx\n", dwc_rd(DSTS), i, ud.dma_pa);
	if (kernel_thread_start(ud_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	int livelog = 1;
	PE_parse_boot_argn("sweetusblog", &livelog, sizeof(livelog));
	if (livelog && ud.ifp != NULL && kernel_thread_start(ud_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
