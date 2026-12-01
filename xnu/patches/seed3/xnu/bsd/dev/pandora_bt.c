/*
 * PANDORA Bluetooth: Nezha combo-controller UART on QUPv3 wrapper 3 SE5 (0x01994000).
 *
 * The combo chip's WLAN side is PCIe (pandora_wifi.c); Bluetooth is a plain
 * 4-wire HS-UART on this serial engine (live.dts qup_uart@1994000, pins
 * gpio24..27 function qup3_se5_l0..l3, wakeup byte 0xfd). Android's
 * android.hardware.bluetooth@aidl-service-qti opens /dev/ttyHS0. Its observed
 * cold-start trace uses FD/FC wake and PERI frames before normal HCI; finding
 * Hamilton firmware in /vendor does not identify the selected image. This
 * Level 8 probes wake and PERI version only; firmware download and later
 * Ganges/PERI initialization are not implemented here.
 *
 * Boot-arg pandora_bt=1, read only: the wrapper votes and branch halts, the SE5
 * RCG, the SE identity and its pins. =2 also votes the BT rails from the DT's
 * bt-vdd-* supplies, drives the four UART pins, enables the wrapper and SE5
 * clocks and sends HCI Reset at 115200, printing whatever comes back.
 * BT_EN is PMH0104 SPMI GPIO5. Levels 2 and 6 pulse it using the encoding
 * selected by the peripheral's TYPE/SUBTYPE; level 1 only reads its state.
 * Level 6 retries cold initialization at 115200. Only level 5 uses 4 Mbps.
 * Level 7 runs the GENI internal loopback without BT power/reset or TLMM
 * programming. A loopback pass establishes AP FIFO/sequence operation only.
 * Level 8 cold-starts at 115200, requires FD/FC wake, and asks PERI version
 * once. It never sends HCI Reset, changes the baud, or downloads firmware.
 * Level 9 repeats level 8 with RX_TRANS_CFG bit1 cleared. That bit was
 * mistakenly copied from the TX-only CTS mask; keep level 8 as the measured
 * comparison. RX command parameters and all power settings stay the same.
 * Level 10 keeps level 9's RX configuration and sets only RFR_OPEN in the
 * RX command. Android's module also sets error-character filters; leave
 * those separate so the effect of RFR_OPEN can be identified on device.
 * Level 11 keeps level 10's UART/PERI settings and requests S8F_E0 at
 * 1876 mV, the live DT BT consumer minimum also used by pandora_wifi.c.
 * The earlier levels retain 1800 mV for comparison; votes are not a voltage
 * measurement and a failed vote stops initialization without dropping shared rails.
 * Level 12 keeps level 11's requests and samples the BT_EN pad in both
 * settled reset phases. It temporarily enables normal input+output mode,
 * restores the saved configuration on every modified path, and requires
 * three matching RT_STS samples plus a verified restore before proceeding.
 * Level 13 replaces the invalid legacy RCG encoding with the SM8850
 * clk-rcg2 representation at 7.3728 MHz, giving UART divider4 at115200.
 * It first reports DFS state and stops if firmware owns DFS; direct RCG
 * writes are only supported when DFS is disabled. See the SM8850 audit.
 * Level 14 keeps level13 configuration and observes GPIO26 input samples
 * during the existing FD transmissions. Bounded software sampling reports
 * edges, gaps and CMD_DONE timing; it does not change or decode the protocol.
 * Level 15 corrects the board RF_CLK1 request: canoe maps it to the
 * C1A_E0 VRM resource's enable register (+4), not legacy rfclka1 +0.
 * Level 16 keeps the level 15 baseline and, after a successful version
 * probe, sends the six-byte HAL GET_BOARD_ID request (31 00 f0 ff 01 0a,
 * no subsystem byte). Android only asks this after the PERI ELF load and
 * the 4 Mbps switch; asking the ROM state at 115200 is the experiment, so
 * a missing response is recorded as evidence, not retried. No baud change,
 * firmware, NVM or UWB command is sent.
 * Level 17 keeps the whole level 16 chain and negotiates the 4 Mbps switch:
 * the seven-byte HAL SetPeriBaudRateReq request (31 00 f1 ff 02 02 0f), the
 * HAL's 20 ms settle, then the SM8850 64 MHz RCG table entry (M16/N75,
 * GPLL0_EVEN) and a re-init that yields SER CLK 0x11 - the Android trace's
 * ser_clk_cfg:17 at baud 4000000. The 11-byte asynchronous event is read
 * only at the new rate (HAL order: write at 115200, switch host, then read;
 * status byte 1 is the HAL's accepted success), and the same read-only
 * version query is re-sent at 4 Mbps to prove the link. No firmware, NVM,
 * UWB or state-changing command is ever sent.
 * Level 19 downloads the PERI firmware over the proven 4 Mbps link with
 * byte-exact Android PeriPatchDLManager frames (HAL extraction
 * 2026-11-17, .temp/hal-func-peri_*.txt, cross-validated against the
 * captured Android UART trace work/bluetooth-source-audit/
 * android-hsuart-trace.txt): the PERI arbitration request first
 * (31 00 f0 ff 03 08 00 00, trace t=9.8019 + its 12-byte ACK t=9.8022;
 * PeriSocInit's ArbitrateEv), then the whole 34,408-byte gngperifw20.mbn
 * in 243-byte TLV segments (31 00 f0 ff <len+3> 06 00 <len> <data>) with
 * NO per-segment wait - the trace shows 142 segments streamed over 93 ms
 * with ZERO RX interrupts in the window (the HAL's no_value property path
 * sets this[72]=3 = SKIP_EVT_VSE_CC: only the last segment waits), the
 * level16-proven board-id request before the NVM (0x0000 selects the
 * default variant), the 741-byte gngperinv20.bin the same way (trace NVM
 * segments 0/1 and the 12-byte last segment match the file at offsets
 * 0/243/729 exactly), then GetBuildInfoReq, whose 115-byte response
 * (trace t=9.9277: 102 ASCII chars starting "BTFW.GAN...") is the
 * post-download gate. The trace also shows one extra sub-06 ACK during
 * the NVM phase (t=9.921419) whose attribution is ambiguous under the
 * 54% trace loss, so every phase reads its event by scanning for the
 * expected subcommand and discarding a bounded number of stale events
 * (bt_peri_wait_sub) instead of trusting the first queued event.
 * Firmware bytes are embedded constants
 * (pandora_bt_fw.h, generated from the pulled device files, sha256
 * recorded inside). Frames larger than the SE TX FIFO use
 * watermark-chunked TX sized by SE_HW_PARAM0. No reset and
 * no ActivateSS: those belong to level 20; the link ends still at 4 Mbps.
 * Device run 2026-11-17 (90 s bounded): ram patch 142/142 streamed in
 * 118 ms with last-segment ACK status 0 (ROM commit latency 11 ms);
 * the NVM then met total silence at ~0.7-1.0 ms segment spacing, so
 * level 19.1 paces the NVM segments at 1.5 ms and gives its last ACK
 * 3 s (Android's NVM cadence is 1.0-1.5 ms and its ROM ACKs in 5.6 ms;
 * the NVM TLV is flash-programmed, unlike the RAM patch).
 *
 * Register map: Linux drivers/soc/qcom/qcom-geni-se.c, drivers/tty/serial/
 * msm_geni_serial.c and u-boot's drivers/serial/serial_msm_geni.c (GPL-2.0+,
 * same register facts), plus the captured DT.
 * See docs/BLUETOOTH_NO_ANALYZER_2026-11-15.md for evidence and trial criteria.
 * See docs/BLUETOOTH_ANDROID_ROM_ROUTE_2026-11-15.md for Android's actual wire trace.
 * All mappings stay for the life of the kernel, including on failure.
 */
#if defined(PANDORA)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>

/* Level 19 PERI firmware bytes; generated from the pulled device files by
 * tools/bluetooth/gen_bt_fw_header.py (sha256 recorded inside). Regenerate
 * with that script; never hand-edit. */
#include "pandora_bt_fw.h"

extern kern_return_t thread_terminate(thread_t);
extern int pandora_rpmh_resource(const char *, uint32_t, uint32_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern bool pandora_log_sync(void);
void pandora_bt_init(void);

/* Physical windows. One page each: the vote register, the RCG and branch
 * halt, and the wrapper branch halt registers. */
#define BT_GCC_VOTE_PA   0x00152000u   /* GCC 0x52018, QUPV3 wrapper 3 enable */
#define BT_GCC_RCG_PA    0x001a8000u   /* SE5 RCG 0xa8640, branch halt 0xa8630 */
#define BT_GCC_HALT_PA   0x00123000u   /* m_ahb 0x233f0, s_ahb 0x233f4, core 0x233f8, core_2x 0x2340c */
#define BT_SE_PA         0x01994000u   /* QUPV3_3 SE5: the BT UART */
#define BT_WRAPPER_PA    0x019c0000u   /* QUPV3_3: version at +4, read only with clocks on */
#define BT_TLMM_SW_PA    0x0f112000u   /* TLMM gpio18 (wcn_sw_ctrl) */
#define BT_TLMM_UART_PA  0x0f118000u   /* TLMM gpio24..27 (CTS, RTS, TX, RX) */

/* GCC */
#define BT_VOTE          0x18u         /* 0x52018 - BT_GCC_VOTE_PA */
#define BT_VOTE_BITS     ((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 17))
#define BT_HALT_M_AHB    0x3f0u         /* 0x233f0 - BT_GCC_HALT_PA */
#define BT_HALT_S_AHB    0x3f4u
#define BT_HALT_CORE     0x3f8u
#define BT_HALT_CORE2X   0x40cu
#define BT_RCG           0x640u        /* 0xa8640 - BT_GCC_RCG_PA */
#define BT_SE5_HALT      0x630u        /* 0xa8630 */
#define BT_RCG_CMD       0x00u         /* +0: bit 0 update */
#define BT_RCG_CFG       0x04u         /* +4: [10:8] src, [13:12] mode, [4:0] pre-divider */
#define BT_RCG_M         0x08u
#define BT_RCG_N         0x0cu
#define BT_RCG_D         0x10u
#define BT_RCG_DFS       0x14u         /* CMD_DFSR: bit0 firmware DFS enabled, bits4:1 level */
#define BT_RCG_MND_MASK  0xffffu       /* gcc-canoe: mnd_width=16 */
#define BT_RCG_DUAL_EDGE (2u << 12)
#define BT_RCG_HW_CTRL   (1u << 20)    /* HW_CLK_CTRL; not a parked-state bit */
#define BT_CBCR_OFF      (1u << 31)

/* GENI serial engine (0x01994000). Offsets shared with the SPI/I2C protocol
 * block are named as geni-se.h does. */
#define SE_STATUS        0x040u
#define SE_SER_M_CLK     0x048u
#define SE_SER_S_CLK     0x04cu
#define SE_IF_DISABLE    0x064u
#define SE_FW_REV        0x068u
#define SE_CLK_SEL       0x07cu
#define SE_UART_LOOPBACK 0x22cu        /* bit0 RX/TX short, bit1 CTS/RTS short */
#define SE_UART_IO_MACRO 0x240u        /* external signal routing; diagnostic read only */
#define SE_TX_TRANS_CFG  0x25cu
#define SE_TX_PACK0      0x260u
#define SE_TX_PACK1      0x264u
#define SE_TX_WORD_LEN   0x268u
#define SE_TX_STOP_LEN   0x26cu
#define SE_TX_TRANS_LEN  0x270u
#define SE_RX_TRANS_CFG  0x280u
#define SE_RX_PACK0      0x284u
#define SE_RX_PACK1      0x288u
#define SE_RX_WORD_LEN   0x28cu
#define SE_RX_STALE      0x294u
#define SE_TX_PARITY     0x2a4u
#define SE_RX_PARITY     0x2a8u
#define SE_UART_RFR      0x2acu        /* manual RTS/RFR override; diagnostic read only */
#define SE_DMA_MODE      0x258u
#define SE_M_CMD0        0x600u
#define SE_M_CMD_CTRL    0x604u
#define SE_M_IRQ         0x610u
#define SE_M_IRQ_EN      0x614u
#define SE_M_IRQ_CLR     0x618u
#define SE_S_CMD0        0x630u
#define SE_S_CMD_CTRL    0x634u
#define SE_S_IRQ         0x640u
#define SE_S_IRQ_EN      0x644u
#define SE_S_IRQ_CLR     0x648u
#define SE_TX_FIFO       0x700u
#define SE_RX_FIFO       0x780u
#define SE_TX_FIFO_ST    0x800u
#define SE_RX_FIFO_ST    0x804u
#define SE_IOS           0x908u        /* GENI input samples: RX bit0, IO2/CTS bit1 */
#define SE_TX_WM         0x80cu
#define SE_RX_WM         0x810u
#define SE_RX_RFR_WM     0x814u
#define SE_GSI_EVENT_EN  0xe18u
#define SE_IRQ_EN        0xe1cu
#define SE_HW_PARAM0     0xe24u
#define SE_DMA_GENERAL   0xe30u

#define GENI_FORCE_DEFAULT 0x020u
#define GENI_OUTPUT_CTRL   0x024u
#define GENI_CGC_CTRL      0x028u

/* GENI status and interrupt bits (geni-se.h, msm_geni_serial.c). */
#define GENI_STATUS_M_ACTIVE (1u << 0)
#define GENI_STATUS_S_ACTIVE (1u << 12)
#define GENI_CMD_ABORT        (1u << 1) /* CMD_CTRL command, distinct from IRQ completion bit */
#define M_CMD_DONE           (1u << 0)
#define M_TX_WM              (1u << 30)
#define M_RX_WM              (1u << 26)
#define M_RX_LAST            (1u << 27)
#define M_SEC_IRQ            (1u << 31)
#define S_RX_WM              (1u << 26)
#define S_RX_LAST            (1u << 27)
#define SER_CLK_EN           (1u << 0)
#define UART_PARAM_RFR_OPEN  (1u << 7) /* keep receiver-ready asserted; Android start_rx_sequencer */

/* HCI: packet type 0x01 command, opcode HCI_OP_RESET 0x0c03 (little endian). */
#define HCI_RESET_LEN 4u
static const uint8_t bt_hci_reset[HCI_RESET_LEN] = {0x01, 0x03, 0x0c, 0x00};
static const uint8_t bt_hci_read_local_version[4] = {0x01, 0x01, 0x10, 0x00};
static const uint8_t bt_hci_read_bd_addr[4] = {0x01, 0x09, 0x10, 0x00};

/* TLMM: pull 0 none, 1 down, 3 up; drive in mA even (2, 4, ...); bit 9 output. */
#define BT_PIN_DRIVE(ma) ((((ma) / 2) - 1) << 6)
#define BT_PIN_OUT       (1u << 9)
#define BT_PIN_MUX(f)    ((f) << 2)
#define BT_PIN_INPUT     1u            /* canoe PINGROUP: GPIO_IO in_bit=0, out_bit=1 */

struct bt_win { uint32_t pa, bytes; vm_offset_t va; };
static struct bt_win bt_wins[] = {
	{BT_GCC_VOTE_PA, 0x1000, 0}, {BT_GCC_RCG_PA, 0x1000, 0}, {BT_GCC_HALT_PA, 0x1000, 0},
	{BT_SE_PA, 0x4000, 0}, {BT_TLMM_SW_PA, 0x1000, 0}, {BT_TLMM_UART_PA, 0x4000, 0},
	{BT_WRAPPER_PA, 0x1000, 0},
};
enum { BT_W_VOTE, BT_W_RCG, BT_W_HALT, BT_W_SE, BT_W_SWCTRL, BT_W_UART, BT_W_WRAPPER, BT_W_COUNT };

static int bt_level, bt_wait, bt_hci_on;
static unsigned bt_rate;
static int bt_uart_stop(void);

static uint32_t
bt_rd(unsigned w, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(bt_wins[w].va + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
bt_wr(unsigned w, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(bt_wins[w].va + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
bt_sleep(unsigned us)
{
	uint64_t deadline;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	(void)assert_wait_deadline(&bt_wait, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Map once, never unmap: a duplicate window that is unmapped can take the
 * shared mappings of the GPU/touch drivers with it (pandora_camera.c notes). */
static int
bt_map(unsigned w)
{
	struct bt_win *b = &bt_wins[w];
	if (b->va) {
		return 0;
	}
	b->va = ml_io_map_unmappable(b->pa, b->bytes, VM_WIMG_IO);
	return b->va ? 0 : ENOMEM;
}

static int
bt_map_all(void)
{
	for (unsigned i = 0; i < BT_W_COUNT; i++) {
		int err = bt_map(i);
		if (err) {
			printf("PANDORA BT: window %u (%#x) not mapped\n", i, bt_wins[i].pa);
			return err;
		}
	}
	return 0;
}

static uint32_t
bt_pin_ctl(unsigned pin)
{
	/* GPIO_24 is the first page of the UART window */
	return bt_rd(BT_W_UART, (pin - 24) * 0x1000u);
}

/* OUT >= 0 drives the pad and sets OE; OUT < 0 leaves the pad an input (no IO
 * write, no OE), which is what CTS and RX need. */
static void
bt_pin(unsigned pin, unsigned func, unsigned pull, unsigned ma, int out)
{
	uint32_t off = (pin - 24) * 0x1000u;
	if (out >= 0) {
		bt_wr(BT_W_UART, off + 4, out ? 2u : 0u);
	}
	uint32_t ctl = bt_rd(BT_W_UART, off) & ~0x3ffu;
	ctl |= pull | BT_PIN_MUX(func) | BT_PIN_DRIVE(ma) | (out >= 0 ? BT_PIN_OUT : 0);
	if (ctl & (1u << 11)) {
		ctl |= 1u << 12;
	}
	bt_wr(BT_W_UART, off, ctl);
}

/* GPLL0 out even is 300 MHz; the QUP RCGs take it (or TCXO) as parent. */
static unsigned
bt_rcg_rate(void)
{
	printf("PANDORA BT: rcg cfg read\n");
	uint32_t cfg = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG);
	uint32_t m = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M);
	uint32_t n = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N);
	uint32_t d = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D);
	unsigned pre = (cfg & 0x1fu) + 1u;
	unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u;
	uint64_t rate = 0;
	if (bt_level >= 13) {
		/* clk-rcg2.c calc_rate: HID is a half divider; only mode2
		 * applies M/N, whose N register stores ~(N-M). Parent rates
		 * here are the nominal fixed GPLL0/TCXO rates of gcc-canoe. */
		uint32_t dfs = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_DFS);
		unsigned hid = cfg & 0x1fu;
		m &= BT_RCG_MND_MASK;
		n = ((~n) & BT_RCG_MND_MASK) + m;
		rate = src == 6 ? 300000000ull : src == 1 ? 600000000ull :
		    src == 0 ? 19200000ull : 0;
		if (hid) {
			rate = rate * 2 / (hid + 1u);
		}
		if (mode == 2 && m && n >= m) {
			rate = rate * m / n;
		} else if (mode != 0) {
			rate = 0;
		}
		if (dfs & 1u) {
			rate = 0; /* selected DFS table, not CFG/M/N, would own rate */
		}
		printf("PANDORA BT: SM8850 RCG cfg %#x M %u decoded N %u mode %u HID %u DFS %#x nominal %llu Hz (not a frequency measurement)\n",
		    cfg, m, n, mode, hid, dfs, rate);
		return (unsigned)rate;
	}

	if (mode == 0 && n && m) {
		rate = 300000000ull * m / n / pre;
	} else if (mode == 0 && m == 0) {
		rate = 19200000ull / pre;
	}
	printf("PANDORA BT: legacy unverified RCG estimate cfg %#x m %u n %u d %u (src %u mode %u pre %u) -> %llu Hz\n",
	    cfg, m, n, d, src, mode, pre, rate);
	pandora_log_sync();
	return (unsigned)rate;
}

/* Wrapper clocks: on, or an error with the halt register's value in the log. */
static int
bt_wait_on(unsigned w, uint32_t off, const char *what)
{
	for (unsigned i = 0; i < 10000; i++) {
		uint32_t v = bt_rd(w, off);
		if (!(v & BT_CBCR_OFF)) {
			return 0;
		}
		delay(1);
	}
	printf("PANDORA BT: %s clock stays off (%#x)\n", what, bt_rd(w, off));
	return ETIMEDOUT;
}

static bool
bt_se_clocked(void)
{
	return !(bt_rd(BT_W_HALT, BT_HALT_M_AHB) & BT_CBCR_OFF) &&
	    !(bt_rd(BT_W_HALT, BT_HALT_S_AHB) & BT_CBCR_OFF) &&
	    !(bt_rd(BT_W_HALT, BT_HALT_CORE) & BT_CBCR_OFF) &&
	    !(bt_rd(BT_W_HALT, BT_HALT_CORE2X) & BT_CBCR_OFF) &&
	    !(bt_rd(BT_W_RCG, BT_SE5_HALT) & BT_CBCR_OFF);
}

static void
bt_report(void)
{
	/* vote (GCC), RCG cmd (GCC) and the TLMM pins are always-on space: safe to
	 * read even with wrapper3 powered off. The branch-halt and SE5 registers
	 * are not: reading them with the domain off raises a synchronous external
	 * abort. Gate those behind the vote actually being asserted. */
	uint32_t vote = bt_rd(BT_W_VOTE, BT_VOTE);
	printf("PANDORA BT: wrapper3 vote %#x (want %#x)\n", vote, BT_VOTE_BITS);
	pandora_log_sync();
	printf("PANDORA BT: RCG cmd %#x; SE5 rate %u Hz\n", bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD), bt_rate);
	pandora_log_sync();
	printf("PANDORA BT: pins 18 %#x, cts %#x rts %#x tx %#x rx %#x; io 18 %#x 24 %#x 25 %#x 26 %#x 27 %#x\n",
	    bt_rd(BT_W_SWCTRL, 0), bt_pin_ctl(24), bt_pin_ctl(25), bt_pin_ctl(26), bt_pin_ctl(27),
	    bt_rd(BT_W_SWCTRL, 0x4), bt_rd(BT_W_UART, 0x4), bt_rd(BT_W_UART, 0x1004u),
	    bt_rd(BT_W_UART, 0x2004u), bt_rd(BT_W_UART, 0x3004u));
	printf("PANDORA BT: pad samples sw_ctrl %u cts %u rx %u (GPIO_IO bit0)\n",
	    bt_rd(BT_W_SWCTRL, 0x4) & BT_PIN_INPUT, bt_rd(BT_W_UART, 0x4) & BT_PIN_INPUT,
	    bt_rd(BT_W_UART, 0x3004u) & BT_PIN_INPUT);
	pandora_log_sync();
	if ((vote & BT_VOTE_BITS) != BT_VOTE_BITS) {
		printf("PANDORA BT: wrapper3 not voted on; halt/SE registers not read (domain off)\n");
		pandora_log_sync();
		return;
	}
	printf("PANDORA BT: halts m_ahb %#x s_ahb %#x core %#x core2x %#x se5 %#x\n",
	    bt_rd(BT_W_HALT, BT_HALT_M_AHB), bt_rd(BT_W_HALT, BT_HALT_S_AHB),
	    bt_rd(BT_W_HALT, BT_HALT_CORE), bt_rd(BT_W_HALT, BT_HALT_CORE2X), bt_rd(BT_W_RCG, BT_SE5_HALT));
	pandora_log_sync();
	if (!bt_se_clocked()) {
		printf("PANDORA BT: SE5 unclocked at this point; its registers are not read\n");
		pandora_log_sync();
		return;
	}
	printf("PANDORA BT: SE status %#x fw %#x if_disable %#x clk_sel %#x hw_param0 %#x dma %#x\n",
	    bt_rd(BT_W_SE, SE_STATUS), bt_rd(BT_W_SE, SE_FW_REV), bt_rd(BT_W_SE, SE_IF_DISABLE),
	    bt_rd(BT_W_SE, SE_CLK_SEL), bt_rd(BT_W_SE, SE_HW_PARAM0), bt_rd(BT_W_SE, SE_DMA_MODE));
	pandora_log_sync();
	printf("PANDORA BT: SE M_CMD0 %#x M_IRQ %#x S_CMD0 %#x S_IRQ %#x tx_fifo %#x rx_fifo %#x\n",
	    bt_rd(BT_W_SE, SE_M_CMD0), bt_rd(BT_W_SE, SE_M_IRQ), bt_rd(BT_W_SE, SE_S_CMD0),
	    bt_rd(BT_W_SE, SE_S_IRQ), bt_rd(BT_W_SE, SE_TX_FIFO_ST), bt_rd(BT_W_SE, SE_RX_FIFO_ST));
	pandora_log_sync();
}

/* The DT's bt-vdd-* supplies, in the vendor btpower table's order. */
static int
bt_power(void)
{
	static const struct { const char *name; uint16_t mv; } rails[] = {
		{"L2G_E0", 1800}, {"L3G_E0", 1200}, {"S2J_E1", 892}, {"S7F_E0", 1328},
		{"S8F_E0", 1800}, {"S1J_E1", 892}, {"L6K_E1", 1800},
	};
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		bool s8f_trial = bt_level >= 11 && !strcmp(rails[i].name, "S8F_E0");
		unsigned mv = s8f_trial ? 1876u : rails[i].mv;
		int err = pandora_rpmh_resource(rails[i].name, 0, mv);
		if (s8f_trial) {
			printf("PANDORA BT: level %d S8F_E0 voltage request %u mV -> %d\n", bt_level, mv, err);
		}
		if (!err) {
			err = pandora_rpmh_resource(rails[i].name, 4, 1);
			if (s8f_trial) {
				printf("PANDORA BT: level %d S8F_E0 enable request -> %d\n", bt_level, err);
			}
		}
		if (err) {
			printf("PANDORA BT: rail %s at %u mV failed (%d)\n", rails[i].name, mv, err);
			return err;
		}
	}
	printf("PANDORA BT: BT rails voted\n");
	return 0;
}

/* Historical level2..12 direct writes, retained only for comparison against
 * their archived images. This is NOT clk-rcg2 fractional encoding: N/D need
 * complement encoding, mode2 enables M/N, and bit20 is HW_CLK_CTRL. The
 * SM8850 path in bt_clocks() replaces it for level13 onward. */
static void
bt_rcg_set(unsigned m, unsigned n)
{
	/* Legacy behavior, intentionally not used by the SM8850 clock path. */
	uint32_t cfg = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG);
	cfg &= ~(0x371fu | (1u << 20));
	cfg |= 6u << 8;
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CFG, cfg);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_M, m);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_N, n);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_D, 0);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CMD, bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) | 1u);
	for (unsigned i = 0; i < 5000 && (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) & 1u); i++) {
		delay(1);
	}
	bt_wr(BT_W_RCG, BT_SE5_HALT, 1u);		/* the s5 branch enable */
}

/* PMIC SPMI arbiter v8 (DT arbiter@c400000, "qcom,canoe-spmi-pmic-arb").
 * PMH0104 is SID 9 on bus 1 (spmi@c437000), its GPIO block is 0x8800 and
 * GPIO5 lives at 0x8c00, so the PPID is (9 << 8) | (0x8c00 >> 8) = 0x98c.
 * v8 (unlike v7):
 *   - APID->PPID table is the separate "chnl_map" window, indexed 4*apid,
 *     PPID in bits[12:0];
 *   - per-EE/channel owner is "chnl_owner" of each bus, 4*apid (bus-local);
 *   - RW channel stride is 0x200 (v7 used 0x1000);
 *   - per-bus APID count is core+0x4, one word per bus, mask 0x1fff.
 * btpower normally gives this pin a low->high edge when it opens BT; iBoot
 * hands over register values whose meaning depends on the GPIO subtype. */
#define BT_SPMI_CORE_PA    0x0c400000u
#define BT_SPMI_MAP_PA     0x0c403000u  /* chnl_map */
#define BT_SPMI_CHNLS_PA   0x0c900000u
#define BT_SPMI_OWNER1_PA  0x0c43b000u  /* bus 1 (spmi@c437000) chnl_owner */
#define BT_SPMI_FEATURES   0x0004u
#define BT_SPMI_PERIPH_MASK 0x1fffu
#define BT_SPMI_PPID_MASK  0x1fffu
#define BT_SPMI_GPIO_PPID  0x98cu        /* PMH0104 gpio5: BT_EN */
#define BT_SPMI_FMD_PPID   0x98du        /* PMH0104 gpio6: FMD, DT input-only; diagnostics only */
#define BT_SPMI_RW_STRIDE  0x200u
#define BT_SPMI_MAX_PERIPHS 8192u
#define BT_SPMI_REG_TYPE   0x04u
#define BT_SPMI_REG_SUBTYPE 0x05u
#define BT_SPMI_REG_STATUS 0x10u        /* RT_STS bit0: pad sample when input buffer is enabled */
#define BT_SPMI_REG_MODE   0x40u        /* Legacy: direction 6:4, function 3:1, level bit0; LV/MV: direction 1:0 */
#define BT_SPMI_REG_VIN    0x41u        /* DIG_VIN_CTL: power source 2:0 */
#define BT_SPMI_REG_PULL   0x42u        /* DIG_PULL_CTL: 5 = pull disabled */
#define BT_SPMI_REG_IN     0x43u        /* DIG_IN_CTL */
#define BT_SPMI_REG_SOURCE 0x44u       /* LV/MV: normal source 0, output value bit7 */
#define BT_SPMI_REG_OUT    0x45u        /* DIG_OUT_CTL: strength 1:0, buffer type 5:4 */
#define BT_SPMI_REG_EN     0x46u        /* EN_CTL, bit 7 = master enable */

static vm_offset_t bt_spmi_core, bt_spmi_map, bt_spmi_chnls, bt_spmi_owner1;
static bool bt_spmi_ready;
static uint32_t bt_bus0, bt_bus1;

static uint32_t
bt_spmi_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static bool
bt_spmi_write(vm_offset_t chan, uint8_t reg, uint8_t val)
{
	*(volatile uint32_t *)(chan + 0x10u) = val;              /* WDATA0 */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(chan + 0x00u) = ((uint32_t)reg << 4); /* EXT_WRITEL, bc = 0 -> 1 byte */
	__asm__ volatile("dsb osh" ::: "memory");
	delay(10);	/* let the arbiter clear the stale DONE before polling */
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t st = bt_spmi_rd(chan, 0x08u);
		if (st & 1u) {
			return (st & 0x0eu) == 0;
		}
		delay(1);
	}
	return false;
}

/* SPMI v8 EXT_READL: opcode 1, byte count 0, result in RDATA0. */
static bool
bt_spmi_read8(vm_offset_t chan, uint8_t reg, uint8_t *out)
{
	/* EXT_READL is opcode 1 in bits 31:27 (mainline pmic_arb_fmt_cmd_v2:
	 * (opc << 27) | (addr << 4) | bc); one byte lands in RDATA0 at 0x18. */
	*(volatile uint32_t *)(chan + 0x00u) = (1u << 27) | ((uint32_t)reg << 4);
	__asm__ volatile("dsb osh" ::: "memory");
	delay(10);
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t st = bt_spmi_rd(chan, 0x08u);
		if (st & 1u) {
			*out = (uint8_t)(bt_spmi_rd(chan, 0x18u) & 0xffu);
			return (st & 0x0eu) == 0;
		}
		delay(1);
	}
	return false;
}

/* The live DT clock provider is qcom,canoe-rpmh-clk, phandle0x34, index6
 * (RPMH_RF_CLK1). Its clk-rpmh.c table selects C1A_E0, a VRM clock:
 * enable is resource+4 with value1. A successful write to another CMD-DB
 * name/base does not establish this clock's enable state. */
static int
bt_rf_clk(void)
{
	if (bt_level >= 15) {
		/* Use the board-specific provider mapping without guessing aliases.
		 * The shared RPMh helper resolves CMD-DB and serializes ACTIVE TCS;
		 * a failure stops bring-up rather than falling back to a wrong vote. */
		int err = pandora_rpmh_resource("C1A_E0", 4, 1);
		printf("PANDORA BT: canoe RF_CLK1 VRM request C1A_E0 offset4 enable1 -> %d (command result, not clock measurement)\n", err);
		return err;
	}
	/* Historical levels retain their actual, now-invalidated request for
	 * comparison. Both the provider resource and enable offset were wrong. */
	static const char *names[] = { "rfclka1", "rfclka2", "rfclk1" };
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (pandora_rpmh_resource(names[i], 0, 1) == 0) {
			printf("PANDORA BT: RF clock voted via %s\n", names[i]);
			return 0;
		}
	}
	printf("PANDORA BT: RF clock not found in CMD-DB\n");
	return ENOENT;
}

/* Resolve only AP-owned bus1 channels. Reads and writes must use the same
 * channel; a matching PPID owned by another EE is not an alternate route. */
static int
bt_spmi_channel(uint32_t bus0, uint32_t bus1, uint16_t ppid, vm_offset_t *chan)
{
	uint16_t apid = 0xffffu;
	unsigned owner = 7;
	for (uint32_t i = bus0; i < bus0 + bus1; i++) {
		uint32_t e = bt_spmi_rd(bt_spmi_map, 4u * i);
		if ((e & BT_SPMI_PPID_MASK) != ppid) {
			continue;
		}
		unsigned o = bt_spmi_rd(bt_spmi_owner1, 4u * (i - bus0)) & 7u;
		if (apid == 0xffffu || o == 0) {
			apid = (uint16_t)i;
			owner = o;
		}
		if (o == 0) {
			break;
		}
	}
	if (apid == 0xffffu || owner != 0) {
		printf("PANDORA BT: ppid %#x apid %u/ee%u: skipped\n", ppid, apid, owner);
		return ENOTSUP;
	}
	*chan = bt_spmi_chnls + BT_SPMI_RW_STRIDE * apid;
	return 0;
}

struct bt_gpio_state {
	uint8_t type, subtype, status, mode, vin, pull, in, source, out, en;
	bool lv_mv;
};

/* pinctrl-spmi-gpio.c pmic_gpio_populate(): TYPE/SUBTYPE, not the PMIC's marketing
 * name or the observed MODE value, determines which layout is valid. */
static int
bt_gpio_read(vm_offset_t chan, struct bt_gpio_state *s)
{
	*s = (struct bt_gpio_state){0};
	if (!bt_spmi_read8(chan, BT_SPMI_REG_TYPE, &s->type) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_SUBTYPE, &s->subtype)) {
		return EIO;
	}
	if (s->type != 0x10) {
		return ENOTSUP;
	}
	switch (s->subtype) {
	case 0x01: case 0x05: case 0x09: case 0x0d:
		break;
	case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
		s->lv_mv = true;
		break;
	default:
		return ENOTSUP;
	}
	if (!bt_spmi_read8(chan, BT_SPMI_REG_STATUS, &s->status) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_MODE, &s->mode) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_VIN, &s->vin) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_PULL, &s->pull) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_IN, &s->in) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_OUT, &s->out) ||
	    !bt_spmi_read8(chan, BT_SPMI_REG_EN, &s->en) ||
	    (s->lv_mv && !bt_spmi_read8(chan, BT_SPMI_REG_SOURCE, &s->source))) {
		return EIO;
	}
	return 0;
}

static void
bt_gpio_dump(const char *what, uint16_t ppid, const struct bt_gpio_state *s)
{
	/* DIG_IN_CTL is input routing, not a sample. RT_STS is only meaningful
	 * with the input buffer enabled; an output-only pad can report zero. */
	printf("PANDORA BT: %s ppid %#x type %#x subtype %#x %s mode %#x source %#x vin %#x pull %#x in_cfg %#x out %#x en %#x rt_status %#x\n",
	    what, ppid, s->type, s->subtype, s->lv_mv ? "LV/MV" : "legacy",
	    s->mode, s->source, s->vin, s->pull, s->in, s->out, s->en, s->status);
	pandora_log_sync();
}

static int
bt_spmi_gpio(uint32_t bus0, uint32_t bus1, uint16_t ppid, uint8_t val, unsigned vin, const char *what)
{
	vm_offset_t chan;
	struct bt_gpio_state before, after;
	int err = bt_spmi_channel(bus0, bus1, ppid, &chan);
	if (err) {
		return err;
	}
	err = bt_gpio_read(chan, &before);
	if (err) {
		printf("PANDORA BT: %s GPIO identity/config read failed (%d), type %#x subtype %#x\n",
		    what, err, before.type, before.subtype);
		return err;
	}
	bt_gpio_dump("before", ppid, &before);
	unsigned sources;
	if (!before.lv_mv) {
		sources = (before.subtype == 0x01 || before.subtype == 0x05) ? 4 : 8;
	} else {
		sources = before.subtype == 0x10 ? 1 :
		    (before.subtype == 0x13 || before.subtype == 0x15) ? 3 : 2;
	}
	if (vin >= sources) {
		printf("PANDORA BT: %s VIN %u unsupported by subtype %#x\n", what, vin, before.subtype);
		return EINVAL;
	}
	/* Legacy normal GPIO output uses MODE=0x10/0x11. LV/MV uses MODE=1
	 * and SOURCE=0/0x80. MODE=0x12 means paired-low on legacy, and does
	 * not set the output latch on LV/MV. Never infer this from readback. */
	uint8_t mode = before.lv_mv ? 1u : (uint8_t)(0x10u | (val & 1u));
	uint8_t source = val & 1u ? 0x80u : 0;
	bool ok = bt_spmi_write(chan, BT_SPMI_REG_VIN, (uint8_t)vin) &&
	    bt_spmi_write(chan, BT_SPMI_REG_PULL, 0x05u) &&
	    bt_spmi_write(chan, BT_SPMI_REG_OUT, 0x03u) &&
	    (!before.lv_mv || bt_spmi_write(chan, BT_SPMI_REG_SOURCE, source)) &&
	    bt_spmi_write(chan, BT_SPMI_REG_MODE, mode) &&
	    bt_spmi_write(chan, BT_SPMI_REG_EN, 0x80u);
	if (!ok) {
		printf("PANDORA BT: %s SPMI write failed; power sequence stopped\n", what);
		return EIO;
	}
	err = bt_gpio_read(chan, &after);
	if (err) {
		printf("PANDORA BT: %s readback failed (%d)\n", what, err);
		return err;
	}
	bt_gpio_dump(what, ppid, &after);
	if (after.mode != mode || after.vin != vin || after.pull != 0x05u ||
	    after.out != 0x03u || after.en != 0x80u ||
	    (before.lv_mv && after.source != source)) {
		printf("PANDORA BT: %s config mismatch; power sequence stopped\n", what);
		return EIO;
	}
	return 0;
}

static int
bt_spmi_init(void)
{
	/* Map once: the retry loop below re-enters this function after a failed
	 * attempt and the arbiter window must not be mapped twice. */
	if (!bt_spmi_ready) {
		if (!bt_spmi_core) {
			bt_spmi_core = ml_io_map_unmappable(BT_SPMI_CORE_PA, 0x3000, VM_WIMG_IO);
		}
		if (!bt_spmi_map) {
			bt_spmi_map = ml_io_map_unmappable(BT_SPMI_MAP_PA, 0x8000, VM_WIMG_IO);
		}
		if (!bt_spmi_chnls) {
			bt_spmi_chnls = ml_io_map_unmappable(BT_SPMI_CHNLS_PA, 0x400000, VM_WIMG_IO);
		}
		if (!bt_spmi_owner1) {
			bt_spmi_owner1 = ml_io_map_unmappable(BT_SPMI_OWNER1_PA, 0x8000, VM_WIMG_IO);
		}
		if (!bt_spmi_core || !bt_spmi_map || !bt_spmi_chnls || !bt_spmi_owner1) {
			printf("PANDORA BT: SPMI map failed: no BT_EN pulse\n");
			return ENOMEM;
		}
		uint32_t spmi_version = bt_spmi_rd(bt_spmi_core, 0);
		if (spmi_version < 0x80000000u) {
			printf("PANDORA BT: SPMI arbiter %#x is not v8: no BT_EN pulse\n", spmi_version);
			return ENOTSUP;
		}
		bt_bus0 = bt_spmi_rd(bt_spmi_core, BT_SPMI_FEATURES) & BT_SPMI_PERIPH_MASK;
		bt_bus1 = bt_spmi_rd(bt_spmi_core, BT_SPMI_FEATURES + 4u) & BT_SPMI_PERIPH_MASK;
		if (bt_bus1 == 0 || bt_bus0 + bt_bus1 > BT_SPMI_MAX_PERIPHS) {
			printf("PANDORA BT: SPMI bus1 apids %u (bus0 %u): no BT_EN pulse\n", bt_bus1, bt_bus0);
			return ENOTSUP;
		}
		bt_spmi_ready = true;
	}
	return 0;
}

static void
bt_pmic_report(void)
{
	int err = bt_spmi_init();
	if (err) {
		return;
	}
	static const uint16_t ppids[] = { BT_SPMI_GPIO_PPID, BT_SPMI_FMD_PPID };
	for (unsigned i = 0; i < sizeof(ppids) / sizeof(ppids[0]); i++) {
		vm_offset_t chan;
		struct bt_gpio_state s;
		err = bt_spmi_channel(bt_bus0, bt_bus1, ppids[i], &chan);
		if (!err) {
			err = bt_gpio_read(chan, &s);
		}
		if (err) {
			printf("PANDORA BT: read-only PMIC ppid %#x failed (%d)\n", ppids[i], err);
			continue;
		}
		bt_gpio_dump("read-only PMIC", ppids[i], &s);
	}
}

/* Ignore the changing sample/IRQ byte when checking configuration restoration. */
static bool
bt_gpio_same_config(const struct bt_gpio_state *a, const struct bt_gpio_state *b)
{
	return a->type == b->type && a->subtype == b->subtype && a->mode == b->mode &&
	       a->vin == b->vin && a->pull == b->pull && a->in == b->in &&
	       a->source == b->source && a->out == b->out && a->en == b->en;
}

/* PMH0104 GPIO5 is device-confirmed LV/VIN2. MODE1 disables the input
 * buffer, so its RT_STS is not a pad measurement. MODE2 retains the output
 * while enabling input; MODE3 would instead be analog pass-through. Keep
 * SOURCE/VIN/drive unchanged, undo attempted writes even on bus failure,
 * and distinguish a sample failure from a failed restoration. */
static int
bt_en_sample(unsigned level)
{
	vm_offset_t chan;
	struct bt_gpio_state saved, wanted, active, restored;
	uint8_t samples[3] = {0};
	unsigned got = 0;
	bool in_touched = false, mode_touched = false;
	int restore_err = 0;
	int err = bt_spmi_channel(bt_bus0, bt_bus1, BT_SPMI_GPIO_PPID, &chan);
	if (err) {
		printf("PANDORA BT: BT_EN pad sample channel failed (%d)\n", err);
		return err;
	}
	err = bt_gpio_read(chan, &saved);
	if (err) {
		printf("PANDORA BT: BT_EN pad sample snapshot failed (%d)\n", err);
		return err;
	}
	if (!saved.lv_mv || saved.subtype != 0x12 || saved.mode != 1 ||
	    saved.source != (level ? 0x80 : 0) || saved.vin != 1 ||
	    saved.en != 0x80 || saved.out != 3 || saved.pull != 5) {
		bt_gpio_dump("BT_EN pad sample unsupported state", BT_SPMI_GPIO_PPID, &saved);
		return ENOTSUP;
	}
	wanted = saved;
	wanted.in = 0;       /* normal pad input, not a DTEST source */
	wanted.mode = 2;     /* LV/MV DIGITAL_INPUT_OUTPUT */
	if (saved.in != wanted.in) {
		in_touched = true;
		if (!bt_spmi_write(chan, BT_SPMI_REG_IN, wanted.in)) {
			err = EIO;
			goto restore;
		}
	}
	mode_touched = true;
	if (!bt_spmi_write(chan, BT_SPMI_REG_MODE, wanted.mode)) {
		err = EIO;
		goto restore;
	}
	err = bt_gpio_read(chan, &active);
	if (err || !bt_gpio_same_config(&active, &wanted)) {
		err = err ? err : EIO;
		goto restore;
	}
	/* Bounded consecutive SPMI samples after configuration readback; do not
	 * count the output latch or the earlier MODE1 status as observations. */
	for (; got < sizeof(samples); got++) {
		if (!bt_spmi_read8(chan, BT_SPMI_REG_STATUS, &samples[got])) {
			err = EIO;
			break;
		}
	}
	if (!err) {
		for (unsigned i = 0; i < got; i++) {
			if ((samples[i] & 1u) != level) {
				err = EIO;
			}
		}
	}
restore:
	/* A timed-out write may have landed. Always undo every attempted
	 * change; separate statements ensure one failure cannot skip another. */
	if (mode_touched && !bt_spmi_write(chan, BT_SPMI_REG_MODE, saved.mode)) {
		restore_err = EIO;
	}
	if (in_touched && !bt_spmi_write(chan, BT_SPMI_REG_IN, saved.in)) {
		restore_err = EIO;
	}
	int read_err = bt_gpio_read(chan, &restored);
	if (read_err || !bt_gpio_same_config(&restored, &saved)) {
		restore_err = read_err ? read_err : EIO;
	}
	printf("PANDORA BT: BT_EN pad expected %u, %u/3 RT_STS %#x %#x %#x, sample error %d restore error %d\n",
	    level, got, samples[0], samples[1], samples[2], err, restore_err);
	pandora_log_sync();
	return restore_err ? restore_err : err;
}

static int
bt_en_pulse(void)
{
	int err = bt_spmi_init();
	if (err) {
		return err;
	}
	uint32_t bus0 = bt_bus0, bus1 = bt_bus1;
	/* PMH0104 GPIO6 is bt_fmd_clk_en, configured as an input at VIN1 in
	 * this board's live DT. SM8850 btpower only records that GPIO; its XO
	 * helper uses the separate qcom,xo-clk-gpio. Preserve GPIO6 instead of
	 * driving the FMD input high on VIN0 as earlier experiments did. */
	err = bt_spmi_gpio(bus0, bus1, BT_SPMI_GPIO_PPID, 0x00, 1, "BT_EN low");
	if (err) {
		return err;
	}
	bt_sleep(100 * 1000);
	if (bt_level >= 12 && (err = bt_en_sample(0)) != 0) {
		return err;
	}
	err = bt_spmi_gpio(bus0, bus1, BT_SPMI_GPIO_PPID, 0x01, 1, "BT_EN high");
	if (err) {
		return err;
	}
	bt_sleep(150 * 1000);	/* Linux qca_power_on: 150 ms after BT_EN */
	if (bt_level >= 12 && (err = bt_en_sample(1)) != 0) {
		return err;
	}
	/* There is no qcom,btwake_gpio binding on this board. In particular,
	 * mpm_wake_set_gpios[1] does not establish GPIO9 as a dev-wake output.
	 * Leave that unrelated pad in its inherited configuration. */
	return 0;
}

static int
bt_clocks(void)
{
	uint32_t vote = bt_rd(BT_W_VOTE, BT_VOTE);
	if ((vote & BT_VOTE_BITS) != BT_VOTE_BITS) {
		bt_wr(BT_W_VOTE, BT_VOTE, vote | BT_VOTE_BITS);
	}
	if (bt_level >= 13) {
		/* Match the vendor's path before touching M/N/D. With DFS
		 * active, CMD/CFG is not the selected serial clock; do not
		 * silently overwrite firmware tables or report a made-up rate. */
		uint32_t dfs = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_DFS);
		printf("PANDORA BT: SM8850 pre-config CMD %#x CFG %#x M %#x N %#x D %#x DFS %#x\n",
		    bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD), bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG),
		    bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M), bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N),
		    bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D), dfs);
		if (dfs & 1u) {
			for (unsigned i = 0; i < 8; i++) {
				printf("PANDORA BT: DFS level%u CFG %#x M %#x N %#x\n", i,
				    bt_rd(BT_W_RCG, BT_RCG + 0x1cu + 4u * i),
				    bt_rd(BT_W_RCG, BT_RCG + 0x5cu + 4u * i),
				    bt_rd(BT_W_RCG, BT_RCG + 0x9cu + 4u * i));
			}
			printf("PANDORA BT: DFS active; direct RCG path unsupported, no UART or FD\n");
			return ENOTSUP;
		}
		bt_wr(BT_W_RCG, BT_SE5_HALT, bt_rd(BT_W_RCG, BT_SE5_HALT) | 1u);
		if (bt_wait_on(BT_W_HALT, BT_HALT_M_AHB, "m_ahb") ||
		    bt_wait_on(BT_W_HALT, BT_HALT_S_AHB, "s_ahb") ||
		    bt_wait_on(BT_W_HALT, BT_HALT_CORE, "core") ||
		    bt_wait_on(BT_W_HALT, BT_HALT_CORE2X, "core_2x") ||
		    bt_wait_on(BT_W_RCG, BT_SE5_HALT, "se5")) {
			return ETIMEDOUT;
		}
		int err = bt_uart_stop();
		if (err) {
			return err;
		}
		/* Vendor F(7372800, GPLL0_EVEN,1,384,15625):
		 * M=384, N=~(15625-384), D=~15625; HID=1, mode2.
		 * Do not write any PLL register. Preserve unrelated RCG bits. */
		const uint32_t m = 384, n = 15625;
		const uint32_t nm = (~(n - m)) & BT_RCG_MND_MASK;
		const uint32_t nd = (~n) & BT_RCG_MND_MASK;
		bt_wr(BT_W_RCG, BT_RCG + BT_RCG_M,
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M) & ~BT_RCG_MND_MASK) | m);
		bt_wr(BT_W_RCG, BT_RCG + BT_RCG_N,
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N) & ~BT_RCG_MND_MASK) | nm);
		bt_wr(BT_W_RCG, BT_RCG + BT_RCG_D,
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D) & ~BT_RCG_MND_MASK) | nd);
		uint32_t cfg = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG);
		const uint32_t mask = 0x371fu | BT_RCG_HW_CTRL;
		cfg = (cfg & ~mask) | (6u << 8) | BT_RCG_DUAL_EDGE | BT_RCG_HW_CTRL | 1u;
		bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CFG, cfg);
		bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CMD,
		    bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) | 1u);
		unsigned waited;
		for (waited = 0; waited < 5000; waited++) {
			if (!(bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) & 1u)) {
				break;
			}
			delay(1);
		}
		if (waited == 5000 || (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG) & mask) != (cfg & mask) ||
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M) & BT_RCG_MND_MASK) != m ||
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N) & BT_RCG_MND_MASK) != nm ||
		    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D) & BT_RCG_MND_MASK) != nd) {
			printf("PANDORA BT: SM8850 RCG update/readback failed; no UART\n");
			return EIO;
		}
		bt_rate = bt_rcg_rate();
		if (bt_rate != 7372800u) {
			printf("PANDORA BT: SM8850 nominal rate unexpected %u; no UART\n", bt_rate);
			return EIO;
		}
		return 0;
	}
	/* level 5 takes over a chip that Android already trained to 4 Mbps:
	 * 128 MHz RCG (M 32 / N 75) gives divider 1. Everything else stays at
	 * the 64 MHz/115200 pairing. */
	if (bt_level == 5) {
		bt_rcg_set(32, 75);
	} else {
		bt_rcg_set(16, 75);
	}
	if (bt_wait_on(BT_W_HALT, BT_HALT_M_AHB, "m_ahb") || bt_wait_on(BT_W_HALT, BT_HALT_S_AHB, "s_ahb") ||
	    bt_wait_on(BT_W_HALT, BT_HALT_CORE, "core") || bt_wait_on(BT_W_HALT, BT_HALT_CORE2X, "core_2x") ||
	    bt_wait_on(BT_W_RCG, BT_SE5_HALT, "se5")) {
		return ETIMEDOUT;
	}
	bt_rate = bt_rcg_rate();
	return 0;
}

/* Stop persistent commands before reconfiguration or loopback cleanup. The
 * returned error keeps a failed abort visible instead of assuming quiescence. */
static int
bt_uart_stop(void)
{
	/* Upstream qbt_geni_quiesce cancels RX only after TX drains, and that order
	 * matters: aborting TX mid-frame puts half a frame on the wire, which the ROM
	 * can glue onto whatever follows - one source of the stray bytes this lane
	 * keeps finding between stages. So give TX 20 ms to finish on its own before
	 * touching either sequencer. */
	for (unsigned drained = 0; drained < 20000u; drained += 100u) {
		if (!(bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE)) {
			break;
		}
		bt_sleep(100);
	}
	{
		uint32_t active = bt_rd(BT_W_SE, SE_STATUS);

		if (active & GENI_STATUS_M_ACTIVE) {
			bt_wr(BT_W_SE, SE_M_CMD_CTRL, GENI_CMD_ABORT);
		}
		if (active & GENI_STATUS_S_ACTIVE) {
			bt_wr(BT_W_SE, SE_S_CMD_CTRL, GENI_CMD_ABORT);
		}
	}
	for (unsigned waited = 0; waited < 5000; waited++) {
		if (!(bt_rd(BT_W_SE, SE_STATUS) & (GENI_STATUS_M_ACTIVE | GENI_STATUS_S_ACTIVE))) {
			return 0;
		}
		delay(1);
	}
	printf("PANDORA BT: UART sequencers did not stop (status %#x)\n", bt_rd(BT_W_SE, SE_STATUS));
	return ETIMEDOUT;
}

/* FIFO-mode UART, as Linux msm_geni_serial.c / u-boot serial_msm_geni.c.
 * Loopback must be selected before starting the persistent RX sequencer. */
static int
bt_uart_init(unsigned baud, bool loopback)
{
	uint32_t fw = bt_rd(BT_W_SE, SE_FW_REV);
	if (bt_rate < 1000000u) {
		printf("PANDORA BT: SE5 clock is %u Hz; the UART is not configured\n", bt_rate);
		return EIO;
	}
	if (bt_rd(BT_W_SE, SE_IF_DISABLE) & 1u) {
		printf("PANDORA BT: SE5 FIFO interface is disabled (fw %#x); no UART\n", fw);
		return ENOTSUP;
	}
	if (((fw >> 8) & 0xffu) != 2u) {
		printf("PANDORA BT: SE5 firmware protocol is not UART (%#x)\n", fw);
		return ENOTSUP;
	}
	printf("PANDORA BT: SE5 protocol %u (fw %#x), FIFO interface\n", (fw >> 8) & 0xffu, fw);
	/* Android's msm_geni_serial_config_baud_rate and upstream both switch
	 * from 32x to 16x at QUP v2.5. SE_FW_REV identifies protocol firmware,
	 * not that hardware revision. A correct RCG readback alone cannot
	 * establish the wire baud rate. Use the driver's rounded-up divider. */
	uint32_t ver = bt_rd(BT_W_WRAPPER, 4);
	if (ver == 0 || ver == 0xffffffffu) {
		printf("PANDORA BT: invalid QUP wrapper version %#x\n", ver);
		return EIO;
	}
	unsigned sampling = ver >= 0x20050000u ? 16 : 32;
	unsigned div = (bt_rate + baud * sampling - 1u) / (baud * sampling);
	if (div < 1 || div > 0xfff) {
		printf("PANDORA BT: UART divider %u out of range\n", div);
		return EINVAL;
	}
	printf("PANDORA BT: QUP version %#x sampling %u; UART %u baud from %u Hz: divider %u (computed %u, not wire-measured)\n",
	    ver, sampling, baud, bt_rate, div, bt_rate / (div * sampling));
	/* The receiver is a persistent secondary command. Stop inherited or
	 * previous-attempt commands before changing their clock and format. */
	int err = bt_uart_stop();
	if (err) {
		return err;
	}
	bt_wr(BT_W_SE, SE_UART_LOOPBACK, loopback ? 3u : 0);
	if (bt_rd(BT_W_SE, SE_UART_LOOPBACK) != (loopback ? 3u : 0)) {
		printf("PANDORA BT: UART loopback configuration did not latch\n");
		return EIO;
	}

	bt_wr(BT_W_SE, SE_GSI_EVENT_EN, 0);
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, 0xffffffffu);
	bt_wr(BT_W_SE, SE_S_IRQ_CLR, 0xffffffffu);
	bt_wr(BT_W_SE, GENI_FORCE_DEFAULT, 1);
	bt_wr(BT_W_SE, GENI_OUTPUT_CTRL, 0x7fu);
	bt_wr(BT_W_SE, GENI_CGC_CTRL, bt_rd(BT_W_SE, GENI_CGC_CTRL) | 0x7fu);
	bt_wr(BT_W_SE, SE_DMA_MODE, bt_rd(BT_W_SE, SE_DMA_MODE) & ~1u);

	/* 8 data bits, one byte per FIFO word (u-boot serial_msm_geni.c's proven
	 * FIFO layout), no parity, one stop bit. */
	bt_wr(BT_W_SE, SE_RX_PACK0, 0xfu);
	bt_wr(BT_W_SE, SE_RX_PACK1, 0);
	/* One byte per FIFO word on TX as well: the TX path writes single bytes. */
	bt_wr(BT_W_SE, SE_TX_PACK0, 0xfu);
	bt_wr(BT_W_SE, SE_TX_PACK1, 0);
	bt_wr(BT_W_SE, SE_TX_WORD_LEN, 8);
	bt_wr(BT_W_SE, SE_RX_WORD_LEN, 8);
	bt_wr(BT_W_SE, SE_TX_STOP_LEN, 0);
	bt_wr(BT_W_SE, SE_TX_PARITY, 0);
	bt_wr(BT_W_SE, SE_RX_PARITY, 0);
	bt_wr(BT_W_SE, SE_RX_STALE, 0xf);
	/* Level 20.47: do not ignore hardware flow control blindly.
	 *
	 * The engine was configured to mask external CTS, so it kept transmitting
	 * whether or not the ROM was ready. The 2026-11-23 19:5x trial measured the
	 * consequence: 164,974 bytes of residual stream after phase B, 7,672 more
	 * inside a 500 ms window, "PERI CC8 window head" full of noise-looking bytes
	 * and five ROM diagnostic dumps - a receiver overflowing, not a silent ROM.
	 *
	 * Reading the idle CTS level first keeps this safe: if the pad never
	 * asserts, honouring CTS would stall every frame for a second times 1,374.
	 * So: honour flow control only when the line actually offers it. */
	{
		uint32_t cfg = bt_rd(BT_W_SE, SE_TX_TRANS_CFG);
		uint32_t ios = bt_rd(BT_W_SE, SE_IOS);
		bool cts_idle_high = ((ios >> 1) & 1u) != 0u;

		if (cts_idle_high) {
			bt_wr(BT_W_SE, SE_TX_TRANS_CFG, cfg & ~(1u << 1));
			printf("PANDORA BT: CTS idle high (IOS %#x) -> honouring flow control\n", ios);
		} else {
			bt_wr(BT_W_SE, SE_TX_TRANS_CFG, cfg | (1u << 1));
			printf("PANDORA BT: CTS idle low (IOS %#x) -> masking it, as before\n", ios);
		}
		pandora_log_sync();
	}
	/* CTS_MASK belongs to TX_TRANS_CFG only. Android's observed RX value
	 * is zero and its module never sets RX bit1. Isolate removal of the
	 * historical write in level 9; preserve the measured older levels. */
	uint32_t rx_cfg = bt_rd(BT_W_SE, SE_RX_TRANS_CFG);
	rx_cfg = (bt_level >= 9) ? rx_cfg & ~(1u << 1) : rx_cfg | (1u << 1);
	bt_wr(BT_W_SE, SE_RX_TRANS_CFG, rx_cfg);
	if (bt_level >= 9) {
		uint32_t actual = bt_rd(BT_W_SE, SE_RX_TRANS_CFG);
		printf("PANDORA BT: level %d RX bit1 comparison requested %#x readback %#x\n", bt_level, rx_cfg, actual);
		if (actual != rx_cfg) {
			return EIO;
		}
	}

	bt_wr(BT_W_SE, SE_TX_WM, 2);
	bt_wr(BT_W_SE, SE_RX_WM, 2);
	bt_wr(BT_W_SE, SE_RX_RFR_WM, 1);
	bt_wr(BT_W_SE, SE_IRQ_EN, bt_rd(BT_W_SE, SE_IRQ_EN) | 0xfu);
	bt_wr(BT_W_SE, SE_M_IRQ_EN, M_CMD_DONE | M_TX_WM | M_RX_WM | M_RX_LAST | M_SEC_IRQ);
	bt_wr(BT_W_SE, SE_S_IRQ_EN, S_RX_WM | S_RX_LAST);

	/* The serial engine clock divider sets the baud rate on both sequencers. */
	bt_wr(BT_W_SE, SE_SER_M_CLK, (div << 4) | SER_CLK_EN);
	bt_wr(BT_W_SE, SE_SER_S_CLK, (div << 4) | SER_CLK_EN);

	/* The secondary sequencer listens for the first byte. */
	uint32_t rx_cmd = 1u << 27;
	if (bt_level >= 10) {
		/* The local Android module writes 0x080000e0: RFR_OPEN plus
		 * skip-frame/break flags. Isolate bit7 from the error filters. */
		rx_cmd |= UART_PARAM_RFR_OPEN;
	}
	bt_wr(BT_W_SE, SE_S_CMD0, rx_cmd);
	if (bt_level >= 10) {
		uint32_t actual = bt_rd(BT_W_SE, SE_S_CMD0);
		printf("PANDORA BT: level %d RFR_OPEN command requested %#x readback %#x\n", bt_level, rx_cmd, actual);
		if (actual != rx_cmd) {
			return EIO;
		}
	}
	return 0;
}

/* Read back what bt_uart_init() programmed, plus CTS/RX pad input levels.
 * GPIO_IO bit0 is the sample; bit1 is the output latch. */
static void
bt_uart_dump(void)
{
	printf("PANDORA BT: UART tx_cfg %#x rx_cfg %#x pack0 %#x pack1 %#x wl %u/%u stop %#x par %#x/%#x\n",
	    bt_rd(BT_W_SE, SE_TX_TRANS_CFG), bt_rd(BT_W_SE, SE_RX_TRANS_CFG),
	    bt_rd(BT_W_SE, SE_RX_PACK0), bt_rd(BT_W_SE, SE_RX_PACK1),
	    bt_rd(BT_W_SE, SE_TX_WORD_LEN), bt_rd(BT_W_SE, SE_RX_WORD_LEN),
	    bt_rd(BT_W_SE, SE_TX_STOP_LEN), bt_rd(BT_W_SE, SE_TX_PARITY), bt_rd(BT_W_SE, SE_RX_PARITY));
	printf("PANDORA BT: UART mclk %#x sclk %#x irq_en %#x m_irq_en %#x s_irq_en %#x stale %#x\n",
	    bt_rd(BT_W_SE, SE_SER_M_CLK), bt_rd(BT_W_SE, SE_SER_S_CLK), bt_rd(BT_W_SE, SE_IRQ_EN),
	    bt_rd(BT_W_SE, SE_M_IRQ_EN), bt_rd(BT_W_SE, SE_S_IRQ_EN), bt_rd(BT_W_SE, SE_RX_STALE));
	printf("PANDORA BT: UART status %#x m_irq %#x s_irq %#x tx_fifo %#x rx_fifo %#x cts_in %#x rx_in %#x\n",
	    bt_rd(BT_W_SE, SE_STATUS), bt_rd(BT_W_SE, SE_M_IRQ), bt_rd(BT_W_SE, SE_S_IRQ),
	    bt_rd(BT_W_SE, SE_TX_FIFO_ST), bt_rd(BT_W_SE, SE_RX_FIFO_ST),
	    bt_rd(BT_W_UART, 0x4) & BT_PIN_INPUT, bt_rd(BT_W_UART, 3 * 0x1000u + 0x4) & BT_PIN_INPUT);
	printf("PANDORA BT: GENI IOS %#x (RX bit0, IO2/CTS bit1)\n", bt_rd(BT_W_SE, SE_IOS));
	printf("PANDORA BT: UART routing loopback %#x io_macro %#x manual_rfr %#x\n",
	    bt_rd(BT_W_SE, SE_UART_LOOPBACK), bt_rd(BT_W_SE, SE_UART_IO_MACRO), bt_rd(BT_W_SE, SE_UART_RFR));
}

/* Wait for up to MS, collecting RX FIFO words; returns bytes in OUT. */
static unsigned
bt_rx_poll(uint8_t *out, unsigned cap, unsigned ms)
{
	uint64_t deadline;
	unsigned got = 0;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		uint32_t st = bt_rd(BT_W_SE, SE_RX_FIFO_ST);
		unsigned words = st & 0x1ffffffu;
		while (words-- && got < cap) {
			out[got++] = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		}
		/* One HCI event: type, event code, length, then that many bytes. */
		if (got == cap || (got >= 3 && out[0] == 0x04 && got >= 3u + out[2])) {
			break;
		}
		bt_sleep(1000);
	}
	return got;
}

/* Observe the AP TX pad while sending the same FD as the ordinary probe.
 * A sequencer completion alone cannot establish external pin activity. Keep
 * IRQs/preemption enabled and report sampling gaps rather than interpreting
 * a missed edge as an electrical failure. No logging in the sampling loop.
 * At nominal115200 an FD frame lasts86.8us; observe400us, at most512 reads.
 * These digital samples do not measure the controller's RX voltage. */
static void
bt_tx_pad_trace(uint64_t start, uint32_t initial)
{
	struct { uint64_t elapsed; uint32_t io; } edges[16];
	unsigned count = 0, low = 0, high = 0, changes = 0;
	uint32_t previous = initial & BT_PIN_INPUT;
	uint64_t last = start, gap_max = 0, elapsed = 0, done = 0;
	bool done_seen = false;
	uint64_t deadline;
	clock_interval_to_deadline(400, NSEC_PER_USEC, &deadline);
	while (count < 512 && mach_absolute_time() < deadline) {
		uint32_t io = bt_rd(BT_W_UART, 0x2004u);
		uint64_t now = mach_absolute_time();
		uint32_t input = io & BT_PIN_INPUT;
		if (now - last > gap_max) {
			gap_max = now - last;
		}
		last = now;
		if (input) { high++; } else { low++; }
		if (input != previous) {
			if (changes < 16) {
				edges[changes].elapsed = now - start;
				edges[changes].io = io;
			}
			changes++;
			previous = input;
		}
		if (!done_seen && (bt_rd(BT_W_SE, SE_M_IRQ) & M_CMD_DONE)) {
			done = mach_absolute_time() - start;
			done_seen = true;
		}
		count++;
		delay(1);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
	absolutetime_to_nanoseconds(gap_max, &gap_max);
	absolutetime_to_nanoseconds(done, &done);
	printf("PANDORA BT: FD TX pad trace baseline %#x samples %u low %u high %u changes %u stored %u elapsed_ns %llu max_gap_ns %llu done_seen %u done_ns %llu (AP digital samples only)\n",
	    initial, count, low, high, changes, changes < 16 ? changes : 16,
	    elapsed, gap_max, done_seen, done);
	for (unsigned i = 0; i < changes && i < 16; i++) {
		uint64_t ns;
		absolutetime_to_nanoseconds(edges[i].elapsed, &ns);
		printf("PANDORA BT: FD TX pad edge %u elapsed_ns %llu raw %#x input %u\n",
		    i, ns, edges[i].io, edges[i].io & BT_PIN_INPUT);
	}
}

static int
bt_uart_tx(const uint8_t *pkt, unsigned len, const char *what)
{
	unsigned i;

	for (i = 0; i < 5000 && (bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE); i++) {
		delay(1);
	}
	if (bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE) {
		printf("PANDORA BT: %s: previous TX still active\n", what);
		return ETIMEDOUT;
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, 0xffffffffu);
	bt_wr(BT_W_SE, SE_TX_WM, 2);
	bt_wr(BT_W_SE, SE_TX_TRANS_LEN, len);
	bt_wr(BT_W_SE, SE_M_CMD0, 1u << 27);   /* UART_START_TX */

	for (i = 0; i < 1000 && !(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM); i++) {
		delay(1);
	}
	if (!(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM)) {
		printf("PANDORA BT: %s: TX FIFO never opened (irq %#x)\n", what, bt_rd(BT_W_SE, SE_M_IRQ));
		bt_wr(BT_W_SE, SE_M_CMD_CTRL, GENI_CMD_ABORT);
		return ETIMEDOUT;
	}
	/* Trace only the existing one-byte wake probe. All configuration and
	 * wire bytes remain level13's; RX continues filling its FIFO meanwhile. */
	bool trace = bt_level >= 14 && len == 1 && pkt[0] == 0xfd;
	uint32_t initial = trace ? bt_rd(BT_W_UART, 0x2004u) : 0;
	uint64_t start = trace ? mach_absolute_time() : 0;
	for (i = 0; i < len; i++) {
		bt_wr(BT_W_SE, SE_TX_FIFO, pkt[i]);   /* one byte per word */
	}
	if (trace) {
		bt_tx_pad_trace(start, initial);
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, M_TX_WM);
	for (i = 0; i < 2000 && !(bt_rd(BT_W_SE, SE_M_IRQ) & M_CMD_DONE); i++) {
		delay(1);
	}
	uint32_t irq = bt_rd(BT_W_SE, SE_M_IRQ);
	if (!(irq & M_CMD_DONE)) {
		printf("PANDORA BT: %s: command not done (irq %#x status %#x)\n", what, irq, bt_rd(BT_W_SE, SE_STATUS));
		bt_wr(BT_W_SE, SE_M_CMD_CTRL, GENI_CMD_ABORT);
		bt_wr(BT_W_SE, SE_M_IRQ_CLR, 0xffffffffu);
		return ETIMEDOUT;
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, M_CMD_DONE);
	printf("PANDORA BT: %s sent (%u bytes), tx io %#x\n", what, len, bt_rd(BT_W_UART, 0x2004u));
	return 0;
}

static void
bt_dump(const char *what, const uint8_t *buf, unsigned n)
{
	printf("PANDORA BT: %s: %u bytes", what, n);
	for (unsigned i = 0; i < n && i < 32; i++) {
		printf(" %02x", buf[i]);
	}
	printf("\n");
}

/* Level 20.8: bt_dump stops at 32 bytes. That named a record but could not
 * decode one, so the ROM's 248-byte bodies never reached the log in full.
 * Print the whole payload in 84-byte rows (a 252-byte record is three rows)
 * so the stream can be rebuilt offline as one image. */
static void
bt_dump_wide(const char *what, const uint8_t *buf, unsigned n)
{
	printf("PANDORA BT: %s: %u bytes\n", what, n);
	for (unsigned i = 0; i < n; i += 84u) {
		unsigned end = i + 84u < n ? i + 84u : n;

		printf("PANDORA BT: %s[%u]:", what, i);
		for (unsigned j = i; j < end; j++) {
			printf(" %02x", buf[j]);
		}
		printf("\n");
	}
}

/* Isolate FIFO packing and both sequencers from the external controller.
 * The fixed eight-byte input fits the SE5 TX FIFO and exercises low/high and
 * alternating bits. Wait a bounded interval and reject extra/stale bytes.
 * Restore the inherited loopback value after stopping commands on every path;
 * this does not restore the entire UART to a previous OS's working session. */
static void
bt_loopback(void)
{
	static const uint8_t pattern[] = { 0x55, 0xaa, 0x00, 0xff, 0x01, 0x80, 0x7e, 0x81 };
	uint8_t rx[16];
	uint32_t saved_loopback = bt_rd(BT_W_SE, SE_UART_LOOPBACK);
	int err = bt_uart_init(115200, true);
	unsigned got = 0;
	if (!err) {
		/* Ignore inherited FIFO bytes only after the receiver is routed
		 * internally. A stuck/non-empty FIFO is a setup failure, not data
		 * to count as loopback response. No unbounded FIFO draining. */
		unsigned discarded = 0;
		while (discarded < 64 && (bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
			(void)bt_rd(BT_W_SE, SE_RX_FIFO);
			discarded++;
		}
		printf("PANDORA BT: internal loopback config %#x; discarded %u inherited bytes\n",
		    bt_rd(BT_W_SE, SE_UART_LOOPBACK), discarded);
		if (bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu) {
			err = EIO;
		} else {
			bt_wr(BT_W_SE, SE_S_IRQ_CLR, 0xffffffffu);
			err = bt_uart_tx(pattern, sizeof(pattern), "internal loopback pattern");
			if (!err) {
				got = bt_rx_poll(rx, sizeof(rx), 200);
				bt_dump("internal loopback RX", rx, got);
				if (got != sizeof(pattern) || memcmp(rx, pattern, sizeof(pattern))) {
					err = EIO;
				}
			}
		}
		bt_uart_dump();
	}
	int stop_err = bt_uart_stop();
	bt_wr(BT_W_SE, SE_UART_LOOPBACK, saved_loopback);
	if (!err && stop_err) {
		err = stop_err;
	}
	if (bt_rd(BT_W_SE, SE_UART_LOOPBACK) != saved_loopback) {
		printf("PANDORA BT: loopback restore failed\n");
		err = EIO;
	}
	printf("PANDORA BT: internal loopback %s (error %d, received %u/%u); no controller-ready verdict\n",
	    err ? "FAIL" : "PASS", err, got, (unsigned)sizeof(pattern));
}

static bool
bt_try_hci_reset(void)
{
	uint8_t rx[96];

	if (bt_uart_tx(bt_hci_reset, HCI_RESET_LEN, "HCI Reset")) {
		return false;
	}
	unsigned got = bt_rx_poll(rx, sizeof(rx), 200);
	if (!got) {
		printf("PANDORA BT: no HCI event within 200 ms\n");
		return false;
	}
	bt_dump("HCI event", rx, got);
	if (got >= 7 && rx[0] == 0x04 && rx[1] == 0x0e && rx[2] == 4 &&
	    rx[4] == 0x03 && rx[5] == 0x0c) {
		printf("PANDORA BT: Command Complete opcode %#x status %u\n",
		    (unsigned)rx[4] | (unsigned)rx[5] << 8, rx[6]);
		return rx[6] == 0;
	}
	printf("PANDORA BT: response is not a successful HCI Reset completion\n");
	return false;
}

/* Read a precise number of bytes against one absolute deadline. Unlike the
 * legacy HCI helper, this never guesses frame type from partial payloads or
 * drains bytes beyond the caller's current field. The one-byte FIFO packing
 * is shared with the device-proven internal loopback. */
static int
bt_rx_exact(uint8_t *out, unsigned want, unsigned *got, uint64_t deadline)
{
	*got = 0;
	while (*got < want && mach_absolute_time() < deadline) {
		if (bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu) {
			out[(*got)++] = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		} else {
			bt_sleep(1000);
		}
	}
	return *got == want ? 0 : ETIMEDOUT;
}

/* Strict HCI Command Complete: one command, one event, exact plen and
 * opcode. This is deliberately not the legacy bt_try_hci_reset() predicate;
 * that one accepted a trailing byte and cannot be used as a firmware/HCI
 * acceptance gate. */
static int
bt_hci_cmd(const uint8_t *pkt, unsigned len, const char *what, unsigned *status_out)
{
	uint8_t rx[96];
	if (status_out) {
		*status_out = 0xff;
	}
	if (bt_uart_tx(pkt, len, what)) {
		return EIO;
	}
	unsigned got = bt_rx_poll(rx, sizeof(rx), 200);
	if (!got) {
		printf("PANDORA BT: %s no event within 200 ms\n", what);
		return ETIMEDOUT;
	}
	if (got < 7 || rx[0] != 0x04 || rx[1] != 0x0e) {
		printf("PANDORA BT: %s not a Command Complete (got=%u)\n", what, got);
		return EIO;
	}
	unsigned plen = rx[2];
	if (got != 3 + plen || plen < 4 || rx[3] < 1 ||
	    rx[4] != pkt[1] || rx[5] != pkt[2]) {
		printf("PANDORA BT: %s malformed complete (plen=%u got=%u)\n", what, plen, got);
		return EIO;
	}
	unsigned status = rx[6];
	if (status_out) {
		*status_out = status;
	}
	printf("PANDORA BT: %s complete status=%u\n", what, status);
	return status == 0 ? 0 : EIO;
}

static int
bt_hci_probe(void)
{
	unsigned status = 0;
	int err = bt_hci_cmd(bt_hci_reset, HCI_RESET_LEN, "HCI Reset", &status);
	if (err) {
		return err;
	}
	err = bt_hci_cmd(bt_hci_read_local_version, sizeof(bt_hci_read_local_version),
	                 "HCI Read Local Version", &status);
	if (err) {
		return err;
	}
	err = bt_hci_cmd(bt_hci_read_bd_addr, sizeof(bt_hci_read_bd_addr),
	                 "HCI Read BD_ADDR", &status);
	if (err) {
		return err;
	}
	printf("PANDORA BT: HCI probe PASS (reset/version/bd_addr)\n");
	return 0;
}

/* Android PeriPatchDLManager::WakeUpSoC / ReadHciPeriEvent and the captured
 * UART trace both require FD -> FC before the version request. Peer FD is
 * acknowledged with FC; FE is sleep indication. Bound retries and control
 * traffic, reject any other byte, and never count peer wake as our ACK. */
static int
bt_peri_wake(void)
{
	static const uint8_t wake = 0xfd, ack = 0xfc;
	unsigned controls = 0;
	for (unsigned attempt = 1; attempt <= 3; attempt++) {
		int err = bt_uart_tx(&wake, 1, "PERI wake FD");
		if (err) {
			return err;
		}
		uint64_t deadline;
		clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
		while (mach_absolute_time() < deadline) {
			uint8_t byte;
			unsigned got;
			err = bt_rx_exact(&byte, 1, &got, deadline);
			if (err) {
				break;
			}
			printf("PANDORA BT: PERI wake attempt %u RX %#x\n", attempt, byte);
			if (++controls > 32) {
				return EOVERFLOW;
			}
			if (byte == ack) {
				printf("PANDORA BT: PERI wake ACK FC received\n");
				return 0;
			}
			if (byte == wake) {
				err = bt_uart_tx(&ack, 1, "PERI peer wake ACK FC");
				if (err) {
					return err;
				}
			} else if (byte != 0xfe) {
				printf("PANDORA BT: unexpected byte during PERI wake\n");
				return EPROTO;
			}
		}
	}
	printf("PANDORA BT: PERI wake timed out; version request not sent\n");
	return ETIMEDOUT;
}

/* Deliberately narrow ROM probe, not a general PERI transport. The exact
 * request, 0x0034 event header and 25-byte success layout are evidenced by
 * Android trace plus the owning HAL's framing/event handlers. Keep a strict
 * length/opcode/subcommand/subsystem/status check; unsupported or truncated
 * frames fail without replay, baud changes, firmware writes or a reset. */
static int
bt_peri_probe(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x00 };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[32] = {0};
	unsigned got = 0, field = 0;
	int err = bt_peri_wake();
	if (err) {
		return err;
	}
	err = bt_uart_tx(request, sizeof(request), "PERI version request");
	if (err) {
		return err;
	}
	uint64_t deadline;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	/* Control bytes may occur only between frames; FD/FE inside the event
	 * payload are data. Read them before selecting the fixed header. */
	for (unsigned controls = 0; controls < 32; controls++) {
		err = bt_rx_exact(rx, 1, &field, deadline);
		got = field;
		if (err) {
			goto done;
		}
		if (rx[0] == 0x34) {
			break;
		}
		printf("PANDORA BT: PERI between-frame byte %#x\n", rx[0]);
		if (rx[0] == 0xfd) {
			const uint8_t ack = 0xfc;
			err = bt_uart_tx(&ack, 1, "PERI between-frame wake ACK FC");
			if (err) {
				goto done;
			}
		} else if (rx[0] != 0xfc && rx[0] != 0xfe) {
			err = EPROTO;
			goto done;
		}
		got = 0;
	}
	if (!got || rx[0] != 0x34) {
		err = EOVERFLOW;
		goto done;
	}
	err = bt_rx_exact(rx + 1, 3, &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (rx[1] != 0 || rx[2] != 0xff) {
		err = EPROTO;
		goto done;
	}
	if ((unsigned)rx[3] > sizeof(rx) - 4) {
		err = EMSGSIZE;
		goto done;
	}
	err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (got != 25 || rx[3] != 21 || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[10] != 0x05 || rx[11] != 0x00) {
		err = EPROTO;
		goto done;
	}
	printf("PANDORA BT: PERI version response status %u\n", rx[9]);
	if (rx[9]) {
		err = EIO;
	}
done:
	bt_dump("PERI raw response", rx, got);
	printf("PANDORA BT: PERI version probe %s (error %d); no Bluetooth-ready verdict\n",
	    err ? "FAIL" : "PASS", err);
	return err;
}

/* Level 16: the HAL's GetBoardIdReq sends exactly this six-byte frame (no
 * subsystem byte: PeriPatchDLManager::GetBoardIdReqEv 0x12fc38..0x12fcd0
 * passes w3=#6; Android trace line 1457 shows the same bytes). The response
 * layout follows HandleEdlCmdResEvt arg 10 (0x12dcac..0x12de10): payload
 * length must exceed 7, offset 11 is the board-id length (exactly 2), and
 * offsets 12/13 carry the id bytes whose lowercase-hex form selects the
 * gng* NVM variant suffix. The version-proven framing rules are reused;
 * one bounded attempt, no wake resend (Android sends consecutive commands
 * after a single FD/FC), no retries on silence. */
static int
bt_peri_board_id(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x01, 0x0a };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[32] = {0};
	unsigned got = 0, field = 0;
	int err = bt_uart_tx(request, sizeof(request), "PERI board id request");
	if (err) {
		return err;
	}
	uint64_t deadline;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	for (unsigned controls = 0; controls < 32; controls++) {
		err = bt_rx_exact(rx, 1, &field, deadline);
		got = field;
		if (err) {
			goto done;
		}
		if (rx[0] == 0x34) {
			break;
		}
		printf("PANDORA BT: PERI board id between-frame byte %#x\n", rx[0]);
		if (rx[0] == 0xfd) {
			const uint8_t ack = 0xfc;
			err = bt_uart_tx(&ack, 1, "PERI board id wake ACK FC");
			if (err) {
				goto done;
			}
		} else if (rx[0] != 0xfc && rx[0] != 0xfe) {
			err = EPROTO;
			goto done;
		}
		got = 0;
	}
	if (!got || rx[0] != 0x34) {
		err = EOVERFLOW;
		goto done;
	}
	err = bt_rx_exact(rx + 1, 3, &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (rx[1] != 0 || rx[2] != 0xff) {
		err = EPROTO;
		goto done;
	}
	if ((unsigned)rx[3] > sizeof(rx) - 4) {
		err = EMSGSIZE;
		goto done;
	}
	/* HAL requires payload length > 7; the id fields extend to offset 13,
	 * so a well-formed response carries at least 10 payload bytes. */
	if (rx[3] < 10) {
		err = EMSGSIZE;
		goto done;
	}
	err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (memcmp(rx + 4, identity, sizeof(identity)) || rx[9] != 0 ||
	    rx[10] != 0x0a || rx[11] != 2) {
		err = EPROTO;
		goto done;
	}
	if (rx[12] == 0) {
		printf("PANDORA BT: PERI board id bytes %02x %02x (HAL NVM suffix \".b%02x\")\n",
		    rx[12], rx[13], rx[13]);
	} else {
		printf("PANDORA BT: PERI board id bytes %02x %02x (HAL NVM suffix \".b%02x%02x\")\n",
		    rx[12], rx[13], rx[12], rx[13]);
	}
done:
	bt_dump("PERI board id raw response", rx, got);
	printf("PANDORA BT: PERI board id probe %s (error %d); evidence only, no download\n",
	    err ? "FAIL" : "PASS", err);
	return err;
}

/* Level 17: HAL SetPeriBaudRateReq's exact order is disassembly-proven
 * (0x12b040..0x12b388): write the seven-byte frame at the current baud,
 * usleep(20000), tcdrain, switch the host UART, then READ the response at
 * the new rate. The frame is 31 00 f1 ff 02 02 <rate>: opcode 0xFFF1,
 * payload length 2, subcommand 2 and the rate code from GetMaxBaudrate;
 * Android's captured code is 0x0f for 4000000 (trace line 253). The clock
 * facts: the SM8850 table entry F(64000000, GPLL0_EVEN, 1, 16, 75) gives
 * 300MHz*16/75 = 64 MHz (same CFG key fields as the 7.3728 MHz entry), and
 * the re-init at 4000000 yields divider 1 -> SER M/S CLK 0x11, exactly the
 * trace's ser_clk_cfg:17 at the 4 Mbps set_termios (line 295/308). The
 * response is the 11-byte asynchronous event 34 00 ff 07 f0 01 01 f1 ff 01
 * 02 (trace line 326); GetVsHciEvent's subcommand-2 branch accepts status
 * byte [9] == 1 (0x12d58c cmp #1) and rejects others with an error log.
 * The register sequence replicates the device-proven level13 RCG path with
 * only the M/N constants changed; no PLL is touched.
 *
 * Level 18 adds the single missing variable: RFR gating. The Android trace
 * shows the host RFR held BEFORE the request (line 249, t=9.773762,
 * set_mctrl manual_rfr=0x80000002 flow=OFF) and released only after the
 * 4 Mbps termios/clock change (line 297, t=9.800199, set_manual_flow
 * "Manual Flow Disabled, HW Flow ON rfr = 0x0"); the withheld event then
 * arrives ~134 us later while the host samples 4 Mbps (HAL order: Ioctl
 * flow-off, UartWrite, usleep(20000), tcdrain, SetBaudRate, Ioctl flow-on,
 * ReadHciEvent). Level 17 sent the request with no hold, so the controller
 * emitted its event into the still-115200 receiver and 0 bytes arrived in
 * 1 s. The hold/release writes replicate msm_geni_serial_set_manual_flow
 * (sm8850 source lines 3104-3141, binary 0x66d8): hold = write
 * SE_UART_MANUAL_RFR 0x80000000, udelay(10), 0x80000002; release = 0.
 * Every exit path releases, so the controller is never left flow-held. */
static int
bt_peri_baud_switch(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf1, 0xff, 0x02, 0x02, 0x0f };
	static const uint8_t version[] = { 0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x00 };
	static const uint8_t evt_identity[] = { 0xf0, 0x01, 0x01, 0xf1, 0xff };
	static const uint8_t ver_identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[32] = {0};
	unsigned got = 0, field = 0;
	int err;

	/* Level 18: hold the host RFR before the request (trace line 249,
	 * t=9.773762) so the controller withholds its asynchronous event
	 * until the host's 4 Mbps re-init completes; set_manual_flow's
	 * !enable branch writes 0x80000000, udelay(10), 0x80000002. */
	bt_wr(BT_W_SE, SE_UART_RFR, 0x80000000u);
	bt_sleep(10);
	bt_wr(BT_W_SE, SE_UART_RFR, 0x80000002u);
	err = bt_uart_tx(request, sizeof(request), "PERI baud request");
	if (err) {
		goto done;
	}
	bt_sleep(20000);	/* HAL 0x12b1f4 usleep(20000) after the write. */

	/* Device-proven level13 RCG sequence, with the 64 MHz table constants:
	 * M=16, N=75 -> N_reg=~(75-16), D_reg=~75; CFG keeps src6/mode2/HID1. */
	bt_wr(BT_W_RCG, BT_SE5_HALT, bt_rd(BT_W_RCG, BT_SE5_HALT) | 1u);
	if (bt_wait_on(BT_W_HALT, BT_HALT_M_AHB, "m_ahb") ||
	    bt_wait_on(BT_W_HALT, BT_HALT_S_AHB, "s_ahb") ||
	    bt_wait_on(BT_W_HALT, BT_HALT_CORE, "core") ||
	    bt_wait_on(BT_W_HALT, BT_HALT_CORE2X, "core_2x") ||
	    bt_wait_on(BT_W_RCG, BT_SE5_HALT, "se5")) {
		err = ETIMEDOUT;
		goto done;
	}
	err = bt_uart_stop();
	if (err) {
		goto done;
	}
	const uint32_t m = 16, n = 75;
	const uint32_t nm = (~(n - m)) & BT_RCG_MND_MASK;
	const uint32_t nd = (~n) & BT_RCG_MND_MASK;
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_M,
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M) & ~BT_RCG_MND_MASK) | m);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_N,
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N) & ~BT_RCG_MND_MASK) | nm);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_D,
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D) & ~BT_RCG_MND_MASK) | nd);
	uint32_t cfg = bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG);
	const uint32_t mask = 0x371fu | BT_RCG_HW_CTRL;
	cfg = (cfg & ~mask) | (6u << 8) | BT_RCG_DUAL_EDGE | BT_RCG_HW_CTRL | 1u;
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CFG, cfg);
	bt_wr(BT_W_RCG, BT_RCG + BT_RCG_CMD,
	    bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) | 1u);
	unsigned waited;
	for (waited = 0; waited < 5000; waited++) {
		if (!(bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CMD) & 1u)) {
			break;
		}
		delay(1);
	}
	if (waited == 5000 || (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_CFG) & mask) != (cfg & mask) ||
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_M) & BT_RCG_MND_MASK) != m ||
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_N) & BT_RCG_MND_MASK) != nm ||
	    (bt_rd(BT_W_RCG, BT_RCG + BT_RCG_D) & BT_RCG_MND_MASK) != nd) {
		printf("PANDORA BT: 64 MHz RCG update/readback failed; staying at 115200\n");
		err = EIO;
		goto done;
	}
	bt_rate = bt_rcg_rate();
	if (bt_rate != 64000000u) {
		printf("PANDORA BT: 64 MHz nominal rate unexpected %u; no re-init\n", bt_rate);
		err = EIO;
		goto done;
	}
	/* Divider 1 -> SER M/S CLK 0x11, the trace's ser_clk_cfg at 4 Mbps. */
	err = bt_uart_init(4000000, false);
	if (err) {
		goto done;
	}
	bt_uart_dump();

	/* Level 18: release the RFR with the host now sampling 4 Mbps (trace
	 * line 297, t=9.800199); the controller's withheld event follows.
	 * RX is armed by bt_uart_init before this write, as in the trace. */
	bt_wr(BT_W_SE, SE_UART_RFR, 0);
	printf("PANDORA BT: PERI baud RFR released (readback %#x)\n",
	    bt_rd(BT_W_SE, SE_UART_RFR));

	uint64_t deadline;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	for (unsigned controls = 0; controls < 32; controls++) {
		err = bt_rx_exact(rx, 1, &field, deadline);
		got = field;
		if (err) {
			goto done;
		}
		if (rx[0] == 0x34) {
			break;
		}
		printf("PANDORA BT: PERI baud between-frame byte %#x\n", rx[0]);
		if (rx[0] == 0xfd) {
			const uint8_t ack = 0xfc;
			err = bt_uart_tx(&ack, 1, "PERI baud wake ACK FC");
			if (err) {
				goto done;
			}
		} else if (rx[0] != 0xfc && rx[0] != 0xfe) {
			err = EPROTO;
			goto done;
		}
		got = 0;
	}
	if (!got || rx[0] != 0x34) {
		err = EOVERFLOW;
		goto done;
	}
	err = bt_rx_exact(rx + 1, 3, &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (rx[1] != 0 || rx[2] != 0xff) {
		err = EPROTO;
		goto done;
	}
	if ((unsigned)rx[3] > sizeof(rx) - 4) {
		err = EMSGSIZE;
		goto done;
	}
	err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (got != 11 || rx[3] != 7 || memcmp(rx + 4, evt_identity, sizeof(evt_identity)) ||
	    rx[9] != 1 || rx[10] != 2) {
		err = EPROTO;
		goto done;
	}
	printf("PANDORA BT: PERI baud event status %u subcmd %u at 4 Mbps\n", rx[9], rx[10]);

	/* Re-verify the link with the same read-only version query at 4 Mbps;
	 * Android sends its next command immediately after the event with no
	 * new FD, and no state change is needed for this check. */
	got = 0;
	err = bt_uart_tx(version, sizeof(version), "PERI version re-request at 4 Mbps");
	if (err) {
		goto done;
	}
	for (unsigned controls = 0; controls < 32; controls++) {
		err = bt_rx_exact(rx, 1, &field, deadline);
		got = field;
		if (err) {
			goto done;
		}
		if (rx[0] == 0x34) {
			break;
		}
		printf("PANDORA BT: PERI re-verify between-frame byte %#x\n", rx[0]);
		if (rx[0] == 0xfd) {
			const uint8_t ack = 0xfc;
			err = bt_uart_tx(&ack, 1, "PERI re-verify wake ACK FC");
			if (err) {
				goto done;
			}
		} else if (rx[0] != 0xfc && rx[0] != 0xfe) {
			err = EPROTO;
			goto done;
		}
		got = 0;
	}
	if (!got || rx[0] != 0x34) {
		err = EOVERFLOW;
		goto done;
	}
	err = bt_rx_exact(rx + 1, 3, &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (rx[1] != 0 || rx[2] != 0xff) {
		err = EPROTO;
		goto done;
	}
	if ((unsigned)rx[3] > sizeof(rx) - 4) {
		err = EMSGSIZE;
		goto done;
	}
	err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
	got += field;
	if (err) {
		goto done;
	}
	if (got != 25 || rx[3] != 21 || memcmp(rx + 4, ver_identity, sizeof(ver_identity)) ||
	    rx[10] != 0x05 || rx[11] != 0x00) {
		err = EPROTO;
		goto done;
	}
	printf("PANDORA BT: PERI version re-response status %u\n", rx[9]);
	if (rx[9]) {
		err = EIO;
	}
done:
	bt_dump("PERI baud raw response", rx, got);
	printf("PANDORA BT: PERI baud switch probe %s (error %d); link evidence only, no download\n",
	    err ? "FAIL" : "PASS", err);
	/* Level 18: never leave the controller flow-held after the probe. */
	if (bt_rd(BT_W_SE, SE_UART_RFR) != 0) {
		printf("PANDORA BT: PERI baud RFR force-released on exit (was %#x)\n",
		    bt_rd(BT_W_SE, SE_UART_RFR));
		bt_wr(BT_W_SE, SE_UART_RFR, 0);
	}
	return err;
}

/*
 * Level 19: PERI firmware download. Every wire byte replicates Android's
 * PeriPatchDLManager (extraction 2026-11-17) and is cross-validated by the
 * captured cold-start trace (android-hsuart-trace.txt, t=9.80..9.93):
 *   - FramePeriHciPkt (0x13004c): sync 31 00, opcode LE at 2..3 (0xFFF0 EDL
 *     proxy / 0xFFF1 control), buf[4] payload length (subcmd+flag+seglen+
 *     data, so a 243-byte segment carries 0xf6), buf[5] subcommand,
 *     buf[6] event flag (3 = TMEL path only; 0 here), buf[7..] payload.
 *   - Arbitrate (PeriSocInit's ArbitrateEv, trace t=9.801908): eight-byte
 *     31 00 f0 ff 03 08 00 00, acknowledged by the 12-byte 0x34 event
 *     with subcommand 0x08 at offset 10 (trace t=9.802157). Sent before
 *     the ram patch, exactly as Android orders it.
 *   - TlvDnldSegment (0x12fe7c): segment frames are
 *     31 00 f0 ff <seglen+3> 06 00 <seglen> <data>, total seglen+8 bytes;
 *     243 bytes per segment (MAX_SIZE_PER_TLV_SEGMENT constant), source
 *     data + segment*243.
 *   - TlvDnldReq (0x12f8d0): size/243 full segments plus a remainder
 *     segment (243 when the remainder is zero); the last segment forces
 *     the wait-event mode. The other segments do NOT wait: the trace
 *     shows all 142 ram-patch segments streamed over 93 ms with zero RX
 *     interrupts (the ROM stays silent for non-last segments), matching
 *     the HAL's no_value property path (this[72]=3 = SKIP_EVT_VSE_CC;
 *     DownloadTlvFile 0x12eb00 sets it when the patch_config property
 *     is unset) and btqca.c's segment loop.
 *   - HciSendVsCmd (0x12fd5c): write, then one event read when the
 *     per-segment skip flag is clear; -110 on event timeout.
 *   - HandleEdlCmdResEvt arg 6 (0x12db5c) + DownloadAndCmdExeStatus
 *     (0x12de4c): the last-segment ACK status lives at event offset 9
 *     (0 = success, 1..37 = the EDL error names), subcommand 6 echoed at
 *     offset 10; the trace's two visible ACKs (t=9.9214/9.9271) are
 *     34 00 ff 08 f0 01 01 f0 ff 00 06 00 - exactly this layout.
 *   - Board id is queried between the ram patch and the NVM (trace
 *     t=9.9166); 0x0000 selects the default variant that is embedded.
 *   - GetBuildInfoReq (0x1311ac): frame 31 00 f0 ff 02 09 00, seven bytes;
 *     evt[12] is the length of the ASCII build info at evt[13..]. The
 *     trace's response (t=9.9277, 115 bytes, 102 chars "BTFW.GAN...")
 *     pins the buffer size and the string-length bound.
 */
#define BT_FW_SEG_MAX 243u
#define BT_PERI_EVT_MAX 264u   /* HAL ReadHciEvent uses a 260-byte buffer; 4 + 255 + slack */

/* NVM pacing and last-ACK budget, from the 2026-11-17 device run: the ram
 * patch streams at full speed (142 segments in 118 ms; the ROM ACKed the
 * last segment in 11 ms), but the NVM's last segment met TOTAL silence
 * (RX FIFO empty after 1000 ms, rx_fifo 0 in the exit dump) when its
 * segments went out ~0.7-1.0 ms apart. The NVM TLV is flash-programmed by
 * the ROM (unlike the RAM patch), and Android's working trace paces the NVM
 * segments ~1.0-1.5 ms apart. Level 19.1 matches that with 1.5 ms and gives
 * the last ACK 3 s for erase/commit latency; the ram patch stays unpaced. */
#define BT_PERI_NVM_PACE_US 1500u
/* Level 20.51: map A is the stage that precedes the ROM's dump. Measured on
 * v2049: "map A: 284 frames sent" at 1.657 s, and the first
 * 34 00 ff fc f0 04 record sits in map A's own bulk answer at 1.674 s, while
 * map B does not even start until 2.206 s. So the dump is triggered by the
 * 284-frame TLV stage, not by the 333 KB bulk. 284 x 1.5 ms costs 0.43 s. */
#define BT_PERI_TLV_PACE_US 1500u

/* Level 20.62 (v2055-A follow-up): map A's last-segment ACK budget. The
 * v2055-A boot measured map A's own tail at 0.501 s (A done 2.145 ->
 * 2.646), and the map never asked the ROM whether it had consumed the
 * 284th 243-byte frame: the next command's 0x19 silence was the first
 * sign. One explicit gate, 3x the measured tail, no retry - a second wait
 * would only move the same silence 1.5 s later. */
#define BT_PERI_ASEG_LAST_ACK_MS 1500u
#define BT_PERI_NVM_LAST_ACK_MS 3000u
/* Level 20.3/20.4: observation window after the TME-L map download. The ROM's
 * 63-byte status-2 event arrived ~185 ms into the phase in both earlier runs,
 * so the post-download drain keeps reading for this long (bounded, no
 * transmission) instead of sampling once. */
#define BT_PERI_POST_DRAIN_MS 1000u

/* DownloadAndCmdExeStatus: 0 is silent success; 1..37 have fixed names. */
static const char *
bt_peri_edl_status_name(unsigned status)
{
	switch (status) {
	case 1: return "invalid patch length argument";
	case 2: return "invalid patch version argument";
	case 3: return "invalid signature";
	case 4: return "no memory";
	case 5: return "invalid NVM tag";
	case 6: return "invalid NVM length";
	case 7: return "invalid BT mode";
	case 14: return "unknown";
	case 16: return "invalid type";
	case 17: return "invalid image type";
	case 19: return "CRC error";
	case 20: return "invalid ID";
	case 21: return "wrong version";
	case 22: return "small version";
	case 23: return "invalid region";
	case 24: return "no patch";
	case 25: return "wrong anti-rollback";
	case 32: return "OTP write error";
	case 33: return "invalid patch per OTP";
	case 34: return "invalid patch header";
	case 35: return "invalid RSA key";
	case 36: return "invalid RSA signature";
	case 37: return "invalid serial number";
	default: return "undefined error";
	}
}

/* Level 20.27: an abort is asynchronous. The old failure paths wrote
 * GENI_CMD_ABORT, cleared the IRQ and returned immediately, so the sequencer
 * could still be finishing the frame while the next stage began writing - a
 * half frame on the wire shifts every later frame boundary.
 *
 * This waits (bounded, 50 ms) for M_ACTIVE to drop and then clears the IRQs.
 * It deliberately does NOT try to flush the TX FIFO: this file has no verified
 * GENI flush sequence for this hardware, and guessing one could wedge the
 * sequencer worse than the half frame it is meant to clean up. What the abort
 * leaves in the FIFO is therefore unknown - if a later run shows frame
 * boundaries slipping after a failed frame, that is the thing to investigate. */
static void
bt_tx_abort_settle(void)
{
	bt_wr(BT_W_SE, SE_M_CMD_CTRL, GENI_CMD_ABORT);
	/* delay() takes MICROSECONDS in XNU, so delay(1) is one microsecond - a
	 * polling loop built on it waits almost nothing. bt_sleep() also takes
	 * microseconds but blocks properly, so poll once per millisecond. */
	for (unsigned waited = 0; waited < 50u; waited++) {
		if (!(bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE)) {
			break;
		}
		bt_sleep(1000);
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, 0xffffffffu);
}

/* Level 20.23: the map stages send 1,715 frames back to back. Logging one line
 * per frame is not free - every printf goes through the kernel log path, and
 * the ROM is waiting on the wire while it happens. Android's HAL logs nothing
 * per frame, so the map stages switch this counter on and report a summary
 * instead; every error path still prints unconditionally. */
static bool bt_tx_long_quiet;
static unsigned bt_tx_long_frames;
static uint64_t bt_tx_long_bytes;

/* Watermark-chunked TX for frames larger than the SE FIFO. The proven
 * one-shot bt_uart_tx fits levels 2..18 (frames <= 8 bytes); a 251-byte
 * segment frame cannot, so feed at most (depth - tx_wm) words per
 * M_TX watermark exactly like msm_geni_serial's interrupt path. Depth
 * from SE_HW_PARAM0 bits [29:24] (geni_se_get_tx_fifo_depth), Android's
 * DEF_FIFO_DEPTH_WORDS 16 as the zero fallback, tx_wm 2 as configured. */
static int
bt_uart_tx_long(const uint8_t *pkt, unsigned len, const char *what)
{
	unsigned i, written = 0, bursts = 0;
	unsigned depth = (bt_rd(BT_W_SE, SE_HW_PARAM0) >> 24) & 0x3fu;
	unsigned chunk;

	if (!depth)
		depth = 16u;
	if (depth < 8u)
		depth = 8u;
	if (depth > 64u)
		depth = 64u;
	chunk = depth - 2u;

	for (i = 0; i < 5000 && (bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE); i++)
		delay(1);
	if (bt_rd(BT_W_SE, SE_STATUS) & GENI_STATUS_M_ACTIVE) {
		printf("PANDORA BT: %s: previous TX still active\n", what);
		return ETIMEDOUT;
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, 0xffffffffu);
	bt_wr(BT_W_SE, SE_TX_WM, 2);
	bt_wr(BT_W_SE, SE_TX_TRANS_LEN, len);
	bt_wr(BT_W_SE, SE_M_CMD0, 1u << 27);   /* UART_START_TX */

	for (i = 0; i < 1000 && !(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM); i++)
		delay(1);
	if (!(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM)) {
		printf("PANDORA BT: %s: TX FIFO never opened (irq %#x)\n", what,
		    bt_rd(BT_W_SE, SE_M_IRQ));
		bt_tx_abort_settle();
		return ETIMEDOUT;
	}
	while (written < len) {
		unsigned n = len - written < chunk ? len - written : chunk;
		for (unsigned k = 0; k < n; k++) {
			bt_wr(BT_W_SE, SE_TX_FIFO, pkt[written + k]);   /* one byte per word */
		}
		written += n;
		bursts++;
		if (written < len) {
			bt_wr(BT_W_SE, SE_M_IRQ_CLR, M_TX_WM);
			for (i = 0; i < 1000 && !(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM); i++)
				delay(1);
			if (!(bt_rd(BT_W_SE, SE_M_IRQ) & M_TX_WM)) {
				printf("PANDORA BT: %s: watermark lost at %u/%u bytes (irq %#x)\n",
				    what, written, len, bt_rd(BT_W_SE, SE_M_IRQ));
				bt_tx_abort_settle();
				return ETIMEDOUT;
			}
		}
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, M_TX_WM);
	/* Bounded at 2000 x delay(1) = 2 ms, not 2 s: XNU's delay() takes
	 * MICROSECONDS, so this is "a few times the 0.63 ms a 251-byte frame needs
	 * at 4 Mbps" rather than the generous second the original comment claimed.
	 * It has held for every frame so far because the watermark path is the one
	 * that actually paces the bytes; kept tight so a wedged sequencer fails
	 * fast instead of stalling a 30 s trial. */
	for (i = 0; i < 2000 && !(bt_rd(BT_W_SE, SE_M_IRQ) & M_CMD_DONE); i++)
		delay(1);
	if (!(bt_rd(BT_W_SE, SE_M_IRQ) & M_CMD_DONE)) {
		printf("PANDORA BT: %s: command not done (irq %#x status %#x)\n", what,
		    bt_rd(BT_W_SE, SE_M_IRQ), bt_rd(BT_W_SE, SE_STATUS));
		bt_tx_abort_settle();
		return ETIMEDOUT;
	}
	bt_wr(BT_W_SE, SE_M_IRQ_CLR, M_CMD_DONE);
	if (bt_tx_long_quiet) {
		bt_tx_long_frames++;
		bt_tx_long_bytes += len;
	} else
		printf("PANDORA BT: %s sent (%u bytes, fifo depth %u, %u bursts)\n",
		    what, len, depth, bursts);
	return 0;
}

/* One 0x34 VSE event with the proven between-frame control-byte rules
 * (FD answered with FC, FC/FE ignored, anything else fatal). Level 19
 * only; the level 8..18 probes keep their inline copies unchanged. */
static int
bt_peri_next_event(uint8_t *rx, unsigned cap, unsigned *got, uint64_t deadline)
{
	unsigned field = 0;
	int err;

	*got = 0;
	if (cap < 4u) {
		return EINVAL;
	}
	for (unsigned controls = 0; controls < 32; controls++) {
		err = bt_rx_exact(rx, 1, &field, deadline);
		if (err) {
			return err;
		}
		*got = field;
		if (rx[0] == 0x34) {
			break;
		}
		printf("PANDORA BT: PERI download between-frame byte %#x\n", rx[0]);
		if (rx[0] == 0xfd) {
			const uint8_t ack = 0xfc;
			err = bt_uart_tx(&ack, 1, "PERI download wake ACK FC");
			if (err) {
				return err;
			}
		} else if (rx[0] != 0xfc && rx[0] != 0xfe && rx[0] != 0xff) {
			/* 0xff joins the ignorable set (level 19.4): every healthy EDL
			 * event pads its payload with a trailing 0xff (the version
			 * reply ends 40 ff, plen counts it), and BOTH level 19.1 and
			 * 19.3 device runs observed stray 0xff bytes OUTSIDE the NVM
			 * reply - ROM line padding, not data. The pre-19.4 reader
			 * aborted EPROTO on the first 0xff within 0.1 ms of the last
			 * segment, so the 3 s last-ACK budget never actually ran and
			 * the real ACK (Android's arrives ~5.6 ms in) was never given
			 * a chance. */
			return EPROTO;
		}
		*got = 0;
	}
	if (!*got || rx[0] != 0x34) {
		return EOVERFLOW;
	}
	err = bt_rx_exact(rx + 1, 3, &field, deadline);
	*got += field;
	if (err) {
		return err;
	}
	if (rx[1] != 0 || rx[2] != 0xff) {
		return EPROTO;
	}
	/* Stray-header resync (level 19.2). The 2026-11-17 level 19.1 device
	 * run captured the NVM last-segment reply as
	 *     34 00 ff 08 | 34 00 ff 08 f0 01 01 f0
	 * a complete four-byte header whose "payload" begins with another
	 * header: the ROM (or the link) left a stray header in front of the
	 * real event. A healthy EDL payload always starts with 0xf0
	 * (Arbitrate, both TLV last-ACKs and the board-id reply all do), so a
	 * payload beginning 34 00 ff can only be a repeated header. Treat it
	 * as the new header and re-read (at most twice) instead of swallowing
	 * the real event and desynchronising the rest of the stream. */
	if (rx[3] >= 4u) {
		uint8_t peek[4];
		unsigned got2 = 0;
		unsigned resyncs = 0;

		err = bt_rx_exact(peek, 4, &got2, deadline);
		if (err) {
			return err;
		}
		while (resyncs < 2u && peek[0] == 0x34 && peek[1] == 0x00 &&
		    peek[2] == 0xff) {
			printf("PANDORA BT: PERI event stray header 34 00 ff %u discarded, resyncing\n",
			    rx[3]);
			rx[0] = peek[0];
			rx[1] = peek[1];
			rx[2] = peek[2];
			rx[3] = peek[3];
			*got = 4;
			resyncs++;

			if (rx[3] < 4u) {
				return EPROTO;
			}
			err = bt_rx_exact(peek, 4, &got2, deadline);
			if (err) {
				return err;
			}
		}
		if ((unsigned)rx[3] > cap - 4u) {
			/* Oversized: four payload bytes are already in peek, so
			 * drain only the remainder. The caller discards it. */
			/* Level 20.5: the ROM answers this phase with 250-256 byte
			 * events (status 2 at level 20.2, the 256 B patch notification
			 * at level 20.4) and retransmits them. A 32 byte sink dropped
			 * the body, so this phase's single-variable observation is the
			 * capture capacity itself: read the whole payload and dump it,
			 * then still report EMSGSIZE (the caller treats that as a
			 * discardable stale event, exactly as before). Nothing the
			 * driver transmits changes. */
			uint8_t sink[512];
			unsigned dropped = 0;
			unsigned want = (unsigned)rx[3] - 4u;
			int e2;

			while (dropped < want) {
				unsigned take = want - dropped > sizeof(sink)
				    ? sizeof(sink) : want - dropped;
				unsigned got3 = 0;
				e2 = bt_rx_exact(sink, take, &got3, deadline);
				if (e2) {
					return e2;
				}
				dropped += got3;
			}
			bt_dump_wide("PERI record body", sink, dropped);
			/* Level 20.7: name the record. peek holds payload[0..3]
			 * (class + sequence), sink holds the 248-byte body. A
			 * caller that waits for an ACK needs to see that this was
			 * a record, not a malformed ACK. */
			printf("PANDORA BT: PERI record plen %u class %02x %02x seq %02x %02x, body %u bytes\n",
			    rx[3], peek[0], peek[1], peek[2], peek[3], dropped);
			return EMSGSIZE;
		}
		rx[4] = peek[0];
		rx[5] = peek[1];
		rx[6] = peek[2];
		rx[7] = peek[3];
		*got = 8;
		if (rx[3] > 4u) {
			err = bt_rx_exact(rx + 8, (unsigned)rx[3] - 4u, &field, deadline);
			*got += field;
			return err;
		}
		return 0;
	}
	if ((unsigned)rx[3] > cap - 4u) {
		/* The event is larger than the caller's buffer. Drain its payload
		 * from the RX FIFO before reporting, so the byte stream stays
		 * aligned for the next read instead of leaving plen-? bytes
		 * queued (they would corrupt every later event read). Bounded:
		 * plen is one byte, so at most 255 bytes. The caller (wait_sub)
		 * treats EMSGSIZE as a discardable stale event. */
		/* Level 20.5: capture the whole oversized payload (see the same
		 * change in the peek path above) so the ROM's 250-256 byte events
		 * reach the log instead of being thrown away in a 32 byte sink. */
		uint8_t sink[512];
		unsigned dropped = 0;
		int e2;
		while (dropped < (unsigned)rx[3]) {
			unsigned take = (unsigned)rx[3] - dropped > sizeof(sink)
			    ? sizeof(sink) : (unsigned)rx[3] - dropped;
			unsigned got2 = 0;
			e2 = bt_rx_exact(sink, take, &got2, deadline);
			if (e2) {
				return e2;
			}
			dropped += got2;
		}
		bt_dump_wide("PERI record body", sink, dropped);
		/* Level 20.7: see the peek path above. Here sink starts at
		 * payload[0], so the class and sequence are sink[0..3]. */
		printf("PANDORA BT: PERI record plen %u class %02x %02x seq %02x %02x, body %u bytes\n",
		    rx[3], sink[0], sink[1], sink[2], sink[3],
		    dropped >= 4u ? dropped - 4u : 0u);
		return EMSGSIZE;
	}
	err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
	*got += field;
	return err;
}

/* Read events until one carries the expected EDL subcommand at offset 10,
 * discarding a bounded number of stale events first. The captured trace
 * shows the ROM can emit an extra sub-06 TLV ACK during the NVM phase
 * (t=9.921419, between segment 2 and the last segment) whose exact
 * attribution is ambiguous with the trace's 54% event loss. A phase that
 * blindly consumes the first queued event could therefore cascade a
 * leftover event into the NEXT phase's strict check (for example: the
 * ram-patch last-ACK read takes a stale ACK, the board-id read takes the
 * leftover real ACK, and the NVM last-ACK read then sees a sub-0a event
 * and aborts the whole download). Scanning for the expected subcommand
 * with bounded discards absorbs any single stale event anywhere in the
 * chain without weakening the per-phase checks: a genuine NAK keeps the
 * expected subcommand (status != 0) and still fails its check. An
 * oversized event (EMSGSIZE; already drained by bt_peri_next_event) is
 * likewise just a discardable stale event. */
static int
bt_peri_wait_sub(uint8_t *rx, unsigned cap, unsigned *got, uint64_t deadline,
    uint8_t want_sub, const char *what)
{
	unsigned discarded = 0;
	unsigned records = 0;
	int err;

	for (;;) {
		err = bt_peri_next_event(rx, cap, got, deadline);
		if (err == EMSGSIZE) {
			/* Level 20.7: the oversized payload is already drained and
			 * reported by bt_peri_next_event as a record (plen, class,
			 * seq). A record is not an ACK. Charging it against the
			 * discard budget meant a ROM that streams records burned
			 * the whole 3 s wait in 1.2 s and then reported "no ACK" -
			 * true, but for the wrong reason, and with the stream cut
			 * off after eight of them. Bound the records separately
			 * (64 x 256 B) so the wait still cannot spin forever. */
			if (++records > 64u) {
				printf("PANDORA BT: %s: %u records and still no ACK-shaped response\n",
				    what, records - 1u);
				return EOVERFLOW;
			}
			if (records == 1u) {
				printf("PANDORA BT: %s: ROM streams records while we wait for subcmd %u; a record is not an ACK\n",
				    what, want_sub);
			}
			pandora_log_sync();
			continue;
		}
		if (err) {
			return err;
		}
		if (*got >= 11u && rx[10] == want_sub) {
			return 0;
		}
		if (++discarded > 8u) {
			printf("PANDORA BT: %s: %u stale events, giving up\n",
			    what, discarded - 1u);
			return EOVERFLOW;
		}
		printf("PANDORA BT: %s: discarding stale ACK-shaped event (subcmd %u, %u bytes)\n",
		    what, *got >= 11u ? rx[10] : 0xffu, *got);
		bt_dump("PERI stale event", rx, *got);
		pandora_log_sync();
	}
}

/* Arbitrate: PeriSocInit's ArbitrateEv frame, sent after the 4 Mbps
 * switch and before the ram patch (trace t=9.801908 TX, t=9.802157 the
 * 12-byte ACK). Frame 31 00 f0 ff 03 08 00 00; the ACK echoes subcommand
 * 0x08 at offset 10 with status 0 at offset 9. One bounded attempt; a
 * failure stops the download before any firmware byte is sent. */
static int
bt_peri_arbitrate(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x03, 0x08, 0x00, 0x00 };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[64];
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI arbitrate request");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x08, "PERI arbitrate");
	if (err) {
		printf("PANDORA BT: PERI arbitrate: no ACK (error %d)\n", err);
		bt_dump("PERI arbitrate raw", rx, got);
		pandora_log_sync();
		return err;
	}
	if (got < 11u || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x08) {
		printf("PANDORA BT: PERI arbitrate rejected: status %u subcmd %u, %u bytes\n",
		    got >= 10u ? rx[9] : 0xffu, got >= 11u ? rx[10] : 0xffu, got);
		bt_dump("PERI arbitrate ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	printf("PANDORA BT: PERI arbitrate ACK status 0 subcmd %u (%u bytes)\n",
	    rx[10], got);
	return 0;
}

/* Bounded non-blocking RX drain, paced-download phases only (level 19.3).
 * The 2026-11-17 level 19.1 run proved the ROM ACKs interim NVM segments
 * once they are paced (Android's trace had the same stray sub-06 ACK at
 * t=9.921419): sender sleeps 1.5 ms between segments while ACKs pile up
 * behind it, the RX FIFO (depth 32) overruns mid-event, and the NVM
 * last-segment reply arrives as a byte-fragmented stream
 * (34 00 ff 08 | 34 00 ff 08 f0 01 01 f0 | ff, overrun-class IRQ bits
 * set, rx_fifo 1). Interim ACKs carry no gate value - the last-segment
 * ACK is the verdict - so the pacing gaps drain and count them, keeping
 * the FIFO below overflow at the moment the decisive reply lands. Full-
 * speed phases never call this: the ROM is silent there (trace: zero RX
 * IRQs across the 93 ms ram patch; level 18/19.1 device runs agree). */
/* Collect (not discard) RX bytes during a paced download phase, level 19.5.
 * The 2026-11-18 level 19.4 run PROVED the ROM emits its NVM last-segment
 * ACK spread across the whole phase - 2 bytes per segment interval
 * (34 00 / ff 08 / f0 01 / 01 f0 during the gaps, ff 00 + 06 ff around the
 * last segment) - and the 19.3/19.4 drain-and-discard design threw the
 * ACK's first 8 bytes away. Android's HAL survives the same trickle
 * because its reader thread accumulates every byte and parses the event
 * once complete. This mirrors that: each pacing gap COLLECTS arriving
 * bytes into the accumulator; the last segment's ACK parser consumes the
 * accumulator first (bt_peri_tlv_last_ack), so no ACK byte is ever
 * dropped. Bounded by cap; overflow is counted and logged, never fatal.
 * Full-speed phases never call this: their ACKs arrive complete. */
static unsigned
bt_peri_rx_collect(const char *what, uint8_t *acc, unsigned *acc_len, unsigned cap,
    unsigned limit)
{
	unsigned taken = 0;
	uint8_t seen[16];
	unsigned shown = 0;
	unsigned answered = 0;

	while (taken < limit && (bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
		uint8_t byte = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);

		if (shown < sizeof(seen)) {
			seen[shown++] = byte;
		}
		if (byte == 0xfd) {
			/* Level 20.1: during the paced TME-L phase the ROM re-issues
			 * its fd wake request per segment (the 2026-11-18 12:0x run
			 * collected 188 fd bytes, never answered). The wake handshake
			 * answers fd with fc - the same rule every between-frame
			 * loop applies. Bounded by the limit itself. */
			const uint8_t fc = 0xfc;

			(void)bt_uart_tx(&fc, 1, "PERI collect wake ACK FC");
			answered++;
			taken++;
			continue;
		}
		if (*acc_len < cap) {
			acc[(*acc_len)++] = byte;
		}
		taken++;
	}
	if (taken) {
		printf("PANDORA BT: PERI collect (%s): %u byte(s)", what, taken);
		if (*acc_len > taken) {
			printf(", acc %u", *acc_len);
		}
		if (answered) {
			printf(", fd->fc x%u", answered);
		}
		printf(":");
		for (unsigned i = 0; i < shown; i++) {
			printf(" %02x", seen[i]);
		}
		if (taken > shown) {
			printf(" ...");
		}
		if (*acc_len >= cap) {
			printf(" (acc full)");
		}
		printf("\n");
	}
	return taken;
}

/* Seeded last-segment ACK parse (level 19.5): consume the bytes collected
 * during the paced phase first, complete the 12-byte sub-06 event from
 * the FIFO after the last segment's TX, then validate it exactly like
 * the full-speed path does. pad bytes collected before the 0x34 header
 * are skipped with a bound; the event shape is checked byte-for-byte. */
static int
bt_peri_tlv_last_ack(const uint8_t *seed, unsigned seed_len, unsigned seg,
    const char *what, unsigned ack_ms)
{
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[64];
	unsigned got = 0;
	unsigned have = seed_len < sizeof(rx) ? seed_len : sizeof(rx);
	uint64_t deadline;
	int err;

	for (unsigned i = 0; i < have; i++) {
		rx[got++] = seed[i];
	}
	/* skip collected pad bytes before the event header (bounded) */
	unsigned start = 0;
	while (start + 4u <= got &&
	    !(rx[start] == 0x34 && rx[start + 1u] == 0x00 && rx[start + 2u] == 0xff)) {
		start++;
	}
	if (start) {
		printf("PANDORA BT: %s: seeded reader skipped %u leading byte(s)\n", what, start);
		for (unsigned i = 0; i + start < got; i++) {
			rx[i] = rx[i + start];
		}
		got -= start;
	}
	clock_interval_to_deadline(ack_ms, NSEC_PER_MSEC, &deadline);
	/* complete at least the 12-byte event, then any declared payload */
	while (got < 12u && got < sizeof(rx)) {
		unsigned field = 0;

		err = bt_rx_exact(rx + got, 1, &field, deadline);
		if (err) {
			printf("PANDORA BT: TLV last segment %u: no ACK (error %d, %u of 12 bytes)\n",
			    seg, err, got);
			bt_dump("PERI TLV last-segment raw", rx, got);
			pandora_log_sync();
			return err;
		}
		got++;
	}
	if (rx[0] != 0x34 || rx[1] != 0 || rx[2] != 0xff || rx[3] != 8u ||
	    memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x06) {
		if (rx[0] == 0x34 && rx[1] == 0 && rx[2] == 0xff) {
			if (rx[3] == 8u && !memcmp(rx + 4, identity, sizeof(identity))) {
				printf("PANDORA BT: TLV last segment %u rejected (seeded): status %u (%s) subcmd %u, plen %u, %u bytes\n",
				    seg, rx[9], bt_peri_edl_status_name(rx[9]), rx[10], rx[3], got);
			} else {
				printf("PANDORA BT: TLV last segment %u: unsolicited event, not an ACK (plen %u, class %02x %02x), %u bytes\n",
				    seg, rx[3], rx[4], rx[5], got);
			}
		} else {
			printf("PANDORA BT: TLV last segment %u rejected (seeded): bad event shape, %u bytes\n",
			    seg, got);
		}
		bt_dump("PERI TLV last-segment ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	printf("PANDORA BT: TLV last segment %u ACK status 0 subcmd 6 (%u bytes, %u collected)\n",
	    seg, got, seed_len);
	return 0;
}

/* TlvDnldSegment: one segment frame; only the LAST segment of a file
 * reads its command-complete event. The trace shows 142 streamed
 * segments with zero RX interrupts in between (the ROM is silent for
 * non-last segments; the HAL's no_value property path is SKIP_EVT_VSE_CC,
 * and btqca.c's loop behaves the same). The last-segment ACK carries
 * status at offset 9 (0 = success) and subcommand 6 at offset 10; the
 * caller sets the ACK budget (1000 ms proved enough for the ram patch's
 * 11 ms commit; the NVM gets 3 s for flash erase/commit latency).
 * sub06 selects the table: 0x00 = ram patch / NVM, 0x03 = TME-L map
 * (trace t=9.949244: 31 00 f0 ff f6 06 03 f3 ...). */
static int
bt_peri_tlv_segment_06_sub(unsigned seg, const uint8_t *data, unsigned seglen,
    bool is_last, unsigned ack_ms, uint8_t sub06, const uint8_t *seed,
    unsigned seed_len)
{
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t frame[BT_FW_SEG_MAX + 8];
	uint8_t rx[64];
	unsigned got = 0;
	uint64_t deadline;
	int err;

	if (seglen == 0u || seglen > BT_FW_SEG_MAX) {
		return EINVAL;
	}
	/* Level 20.12: ack_ms == 0 now means "SKIP_EVT_VSE_CC, last segment too".
	 * The reference HAL's TME-L path never waits for a VSE CC - its trace has
	 * zero 34-prefixed RX across the whole 68,952 B map, and TlvDnldReq sets
	 * the per-segment skip flag before the loop - so this phase must not
	 * invent a wait for the last segment either. Every other caller still
	 * passes a non-zero budget and keeps the original gate. */
	frame[0] = 0x31;
	frame[1] = 0x00;
	frame[2] = 0xf0;
	frame[3] = 0xff;
	frame[4] = (uint8_t)(seglen + 3u);
	frame[5] = 0x06;
	frame[6] = sub06;
	frame[7] = (uint8_t)seglen;
	for (unsigned i = 0; i < seglen; i++) {
		frame[8 + i] = data[i];
	}
	err = bt_uart_tx_long(frame, seglen + 8u, "PERI TLV segment");
	if (err) {
		return err;
	}
	if (!is_last) {
		/* SKIP_EVT_VSE_CC: no ACK wait, no read; full-speed phases are
		 * silent between segments (trace: zero RX irqs across 93 ms).
		 * Paced phases read only via the caller's collect - their ACK
		 * trickles 2 bytes per segment (level 19.4 device evidence). */
		return 0;
	}
	if (!ack_ms) {
		/* Level 20.12: TME-L path - the ROM answers nothing, and the HAL
		 * does not read either. Return success without touching RX so the
		 * phase ends at the last byte on the wire, exactly like Android. */
		return 0;
	}
	if (seed_len) {
		return bt_peri_tlv_last_ack(seed, seed_len, seg, "PERI TLV last segment",
		    ack_ms);
	}
	clock_interval_to_deadline(ack_ms, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x06, "PERI TLV last segment");
	if (err) {
		printf("PANDORA BT: TLV last segment %u: no ACK (error %d)\n", seg, err);
		bt_dump("PERI TLV last-segment raw", rx, got);
		pandora_log_sync();
		return err;
	}
	if (got < 11u || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x06) {
		/* Level 20.6: status and subcmd only exist inside the
		 * f0 01 01 f0 ff response layout. Decoding rx[9]/rx[10] out of a
		 * different frame class produced the bogus "status 2 (invalid
		 * patch version argument)" line that levels 20.1-20.5 were
		 * judged on - the ROM never said that. Name the true class. */
		if (got >= 6u && rx[0] == 0x34 && rx[1] == 0 && rx[2] == 0xff &&
		    memcmp(rx + 4, identity, sizeof(identity))) {
			printf("PANDORA BT: TLV last segment %u: unsolicited event, not an ACK (plen %u, class %02x %02x), %u bytes\n",
			    seg, rx[3], rx[4], rx[5], got);
		} else {
			printf("PANDORA BT: TLV last segment %u rejected: status %u (%s) subcmd %u, %u bytes\n",
			    seg, got >= 10u ? rx[9] : 0xffu,
			    got >= 10u && rx[9] ? bt_peri_edl_status_name(rx[9]) : "-",
			    got >= 11u ? rx[10] : 0xffu, got);
		}
		bt_dump("PERI TLV last-segment ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	printf("PANDORA BT: TLV last segment %u ACK status 0 subcmd %u (%u bytes)\n",
	    seg, rx[10], got);
	return 0;
}

/* TlvDnldReq: the full-file segment loop. pace_us is the gap inserted
 * between NON-last segments (0 = stream at full speed, proven for the
 * RAM patch; the NVM uses the flash-friendly cadence above). last_ack_ms
 * is the last segment's ACK budget. sub06 selects the table (0x00 ram/NVM,
 * 0x03 TME-L map). */
static int
bt_peri_tlv_download_sub(const uint8_t *fw, unsigned size, const char *what,
    unsigned pace_us, unsigned last_ack_ms, uint8_t sub06)
{
	unsigned full = size / BT_FW_SEG_MAX;
	unsigned rem = size % BT_FW_SEG_MAX;
	unsigned nseg = full + (rem ? 1u : 0u);
	unsigned sent = 0;
	/* Level 19.5 accumulator: paced phases COLLECT every arriving byte
	 * (the ROM's ACK trickles 2 bytes per segment - level 19.4 device
	 * evidence - so discarding them destroyed the first 8 ACK bytes);
	 * the last-segment parser seeds itself from this. */
	uint8_t acc[128];
	unsigned acc_len = 0;

	printf("PANDORA BT: %s: %u bytes -> %u segments (last %u, pace %u us, sub06 %u)%s\n",
	    what, size, nseg, rem ? rem : BT_FW_SEG_MAX, pace_us, sub06,
	    pace_us ? ", flash-friendly cadence" : ", full speed");
	pandora_log_sync();
	for (unsigned seg = 0; seg < nseg; seg++) {
		bool is_last = seg + 1u == nseg;
		unsigned seglen = (is_last && rem) ? rem : BT_FW_SEG_MAX;
		int err;

		if (pace_us && is_last && seg > 0u) {
			(void)bt_peri_rx_collect(what, acc, &acc_len, sizeof(acc), 64u);
		}
		err = bt_peri_tlv_segment_06_sub(seg, fw + seg * BT_FW_SEG_MAX,
		    seglen, is_last, last_ack_ms, sub06,
		    pace_us ? acc : NULL, pace_us ? acc_len : 0u);
		if (err) {
			printf("PANDORA BT: %s: segment %u/%u failed (error %d) after %u bytes; download aborted\n",
			    what, seg + 1u, nseg, err, sent);
			pandora_log_sync();
			return err;
		}
		sent += seglen;
		if (pace_us && !is_last) {
			/* Give the ROM time to drain and start any flash operation
			 * before the next frame arrives (device evidence), then collect
			 * whatever it ticked out this interval (flood-safety bound stays
			 * 64 per gap; collected, never discarded). */
			bt_sleep(pace_us);
			(void)bt_peri_rx_collect(what, acc, &acc_len, sizeof(acc), 64u);
			pandora_log_sync();
		}
		if ((seg & 15u) == 15u || is_last) {
			pandora_log_sync();
		}
	}
	if (last_ack_ms) {
		printf("PANDORA BT: %s: %u segments streamed (%u bytes), last-segment ACK status 0\n",
		    what, nseg, sent);
	} else {
		printf("PANDORA BT: %s: %u segments streamed (%u bytes), last-segment ACK skipped (SKIP_EVT_VSE_CC)\n",
		    what, nseg, sent);
	}
	pandora_log_sync();
	return 0;
}

/* TlvDnldReq wrapper for the 0x00 tables (ram patch, NVM). */
static int
bt_peri_tlv_download(const uint8_t *fw, unsigned size, const char *what, unsigned pace_us,
    unsigned last_ack_ms)
{
	return bt_peri_tlv_download_sub(fw, size, what, pace_us, last_ack_ms, 0x00);
}

/* GetBoardIdReq between the ram patch and the NVM, as DownloadTlvFile
 * orders it (six-byte 31 00 f0 ff 01 0a frame, level16-proven at 115200;
 * re-asked here at 4 Mbps for fresh evidence). Board id 0x0000 selects
 * the default NVM variant - the one embedded. The response scan discards
 * stale sub-06 ACKs left over from the ram patch phase; a timeout or a
 * malformed reply is evidence, not a stop (the HAL continues with the
 * default NVM variant, and the Android trace shows the NVM proceeding
 * while the board-id response is absent from the captured events). */
static int
bt_peri_board_id_download(uint16_t *bid)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x01, 0x0a };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI board id request (download)");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x0a, "PERI board id");
	if (err) {
		/* The HAL treats a missing board-id as evidence, not a stop:
		 * DownloadTlvFile only logs "failed to get PERI board id" and
		 * goes on to load the NVM; board id 0000 (the level16-proven
		 * reply on this board) selects the default variant, which is
		 * exactly the embedded one. Keep bid unknown and continue. */
		printf("PANDORA BT: board id (download): no response (error %d); HAL continues with the default NVM variant\n",
		    err);
		bt_dump("PERI board id raw", rx, got);
		pandora_log_sync();
		*bid = 0xffffu;
		return 0;
	}
	if (got < 14u || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x0a || rx[11] != 2) {
		printf("PANDORA BT: board id (download) rejected: status %u subcmd %u idlen %u, %u bytes; continuing with the default NVM variant\n",
		    got >= 10u ? rx[9] : 0xffu, got >= 11u ? rx[10] : 0xffu,
		    got >= 12u ? rx[11] : 0xffu, got);
		bt_dump("PERI board id ACK", rx, got);
		pandora_log_sync();
		*bid = 0xffffu;
		return 0;
	}
	*bid = (uint16_t)((rx[12] << 8) | rx[13]);
	printf("PANDORA BT: board id %04x (%s)\n", *bid,
	    *bid ? "non-default NVM variant would apply" : "default .bin variant; embedded NVM matches");
	return 0;
}

/* Level 20.18: TlvDnldEnd / DownloadAndCmdExeStatus at trace 9.921517:
 * 31 00 f0 ff 0f 06 00 0c 01 01 00 x10 (20 bytes). Android sends it after
 * the PERI patch and NVM and before build info; every earlier build skipped
 * it, then went straight to PeriReset + the TME-L map. Observation only:
 * a missing reply is logged and the level continues. */
static int __unused
bt_peri_tlv_end(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x0f, 0x06,
	    0x00, 0x0c, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	    0x00, 0x00, 0x00, 0x00 };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI TLV end");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x06,
	    "PERI TLV end");
	if (err) {
		printf("PANDORA BT: TLV end: no reply (error %d, %u bytes); continuing\n",
		    err, got);
		bt_dump("PERI TLV end raw", rx, got);
		pandora_log_sync();
		return 0;
	}
	printf("PANDORA BT: TLV end reply subcmd %u status %u, %u bytes\n",
	    got >= 11u ? rx[10] : 0xffu, got >= 10u ? rx[9] : 0xffu, got);
	bt_dump("PERI TLV end reply", rx, got);
	pandora_log_sync();
	return 0;
}

/* GetBuildInfoReq: Android's own post-download gate (failure = init
 * reason 63). Level 19.6 sends the REAL request the HAL sends
 * (PatchDLManager::GetBuildInfoReq, disasm dd8a8): the HCI vendor
 * command 01 00 fc 01 20 - opcode 0xFC00, param len 1, param 0x20 - via
 * HciSendVsCmd(.., 5); the trace carries the sibling sub-ops verbatim
 * (01 00 fc 01 19 at t=10.199, the 0xFC00 large-data frames
 * 01 00 fc f5 ...). The reply is the 115-byte EDL VSE event
 * 34 00 ff 6f f0 01 01 f0 ff 00 09 00 <len> <ASCII...>: status at [9]
 * (0), subcmd 9 at [10], evt[12] = the ASCII string length, evt[13..]
 * the text ("BTFW.GAN...", 102 chars in the trace). The buffer is
 * sized for the HAL's 260-byte event read and the length bound is
 * evt[12] <= got - 13. The status byte at offset 9 is logged but not
 * enforced, matching the HAL, which only requires the event read to
 * succeed. The scan also absorbs a spontaneously pushed sub-09 event
 * (the ROM's reply can land right after the NVM last-segment ACK. */
static int
bt_peri_build_info(void)
{
	/* Level 19.6: the REAL request. The 2026-11-18 00:11 device run sent
	 * the fabricated EDL frame 31 00 f0 ff 02 09 00 and the ROM answered
	 * with a diagnostic dump stream instead (f0 05 timestamped, f0 04
	 * sequenced) - that frame never existed in the protocol. The HAL
	 * (PatchDLManager::GetBuildInfoReq, disasm dd8a8) builds the HCI
	 * vendor command 01 00 fc 01 20 (opcode 0xFC00, param len 1, param
	 * 0x20) and sends it via HciSendVsCmd(.., 5); the trace shows the
	 * sibling sub-op 01 00 fc 01 19 (t=10.199) and the 0xFC00 large-data
	 * frames (01 00 fc f5 ...) verbatim. */
	static const uint8_t request[] = { 0x01, 0x00, 0xfc, 0x01, 0x20 };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	/* Level 19.7 - wait FIRST. The 19.6 run proved the ROM parses the
	 * VSC (generic sub-06 ACK status 0 at +10 ms) but attaches no build
	 * info; Android's own reply lands +0.6 ms after the NVM ACK with a
	 * lost TX burst in between. If the event is a spontaneous
	 * download-complete push, both our request TXs (sent +1 ms after the
	 * ACK) suppressed it. So first observe with NO transmit at all: any
	 * sub-9 event inside the observe window is the push. Any other
	 * result of the window (timeout, junk events, overflow) falls
	 * through to the request attempt. */
	printf("PANDORA BT: build info observe window (150 ms, no TX)\n");
	pandora_log_sync();
	clock_interval_to_deadline(150, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x09,
	    "PERI build info (observe)");
	if (err == 0) {
		printf("PANDORA BT: build info spontaneous event captured\n");
		goto parse;
	}
	printf("PANDORA BT: observe window ended (error %d, %u bytes); sending the VS command\n",
	    err, got);
	pandora_log_sync();
	err = bt_uart_tx(request, sizeof(request), "PERI build info VS command");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	/* Level 19.8 - after the download the ROM speaks HCI: the 19.7 run
	 * PROVED it (VSC at +153 ms drew a reply starting with 0x04 - an HCI
	 * event packet, msi the 04 0e-family Command Complete events Android
	 * reads at 11.7 s). The old EDL-only reader aborted EPROTO on the
	 * first 0x04. This reader accepts BOTH framings: 0x34 opens the EDL
	 * VSE event (sub-09 = the build-info push Android captured at
	 * t=9.927686), 0x04 opens an HCI event (read code+len, then the
	 * payload; the build string is printable ASCII inside, detected by
	 * the B,TFW,. signature). Padding bytes (ff/fd/fc/fe) are logged and
	 * skipped; any other leader byte is logged and skipped too (bounded)
	 * - evidence first, verdict second. */
	for (unsigned leaders = 0; leaders < 16; leaders++) {
		uint8_t lead = 0;
		unsigned field = 0;

		err = bt_rx_exact(&lead, 1, &field, deadline);
		if (err) {
			break;
		}
		if (lead == 0x34) {
			got = 1;
			rx[0] = lead;
			err = bt_rx_exact(rx + 1, 3, &field, deadline);
			got += field;
			if (err || got < 4u) {
				break;
			}
			if ((unsigned)rx[3] > sizeof(rx) - 4u) {
				printf("PANDORA BT: build info: oversized EDL event (plen %u), draining\n",
				    rx[3]);
				uint8_t sink[32];
				unsigned dropped = 0;
				while (dropped < (unsigned)rx[3] &&
				    dropped < 255u) {
					unsigned take = (unsigned)rx[3] - dropped > sizeof(sink)
					    ? sizeof(sink) : (unsigned)rx[3] - dropped;
					err = bt_rx_exact(sink, take, &field, deadline);
					if (err) {
						break;
					}
					dropped += field;
				}
				continue;
			}
			err = bt_rx_exact(rx + 4, rx[3], &field, deadline);
			got += field;
			if (err) {
				break;
			}
			if (got >= 11u && rx[10] == 0x09) {
				goto parse;
			}
			printf("PANDORA BT: build info: EDL event subcmd %u (%u bytes), keep scanning\n",
			    rx[10], got);
			bt_dump("PERI build info EDL event", rx, got);
			pandora_log_sync();
			continue;
		}
		if (lead == 0x04) {
			uint8_t hdr[2];
			unsigned evlen;

			err = bt_rx_exact(hdr, 2, &field, deadline);
			if (err) {
				break;
			}
			evlen = hdr[1];
			printf("PANDORA BT: build info: HCI event 04 %02x len %u\n",
			    hdr[0], evlen);
			if (evlen > sizeof(rx)) {
				uint8_t sink[32];
				unsigned dropped = 0;
				while (dropped < evlen) {
					unsigned take = evlen - dropped > sizeof(sink)
					    ? sizeof(sink) : evlen - dropped;
					err = bt_rx_exact(sink, take, &field, deadline);
					if (err) {
						break;
					}
					dropped += field;
				}
				continue;
			}
			err = bt_rx_exact(rx, evlen, &field, deadline);
			got = field;
			if (err) {
				break;
			}
			bt_dump("PERI build info HCI event", rx, got);
			/* Extract printable runs; the build string carries the
			 * B,TFW,. signature ("BTFW.GAN..." in every observed
			 * form, EDL push and HCI complete alike). */
			for (unsigned i = 0; i + 4u < got; i++) {
				if (rx[i] == 'B' && rx[i + 1u] == 'T' &&
				    rx[i + 2u] == 'F' && rx[i + 3u] == 'W' &&
				    rx[i + 4u] == '.') {
					unsigned end = i;
					while (end < got &&
					    ((rx[end] >= 0x20 && rx[end] < 0x7f) || rx[end] == '\n')) {
						end++;
					}
						printf("PANDORA BT: build info (HCI) status %u, %u chars: ",
						    got >= 4u ? rx[3] : 0xffu, end - i);
					for (unsigned k = i; k < end && k - i < 120u; k++) {
						printf("%c", rx[k]);
					}
					printf("\n");
					pandora_log_sync();
					return 0;
				}
			}
			printf("PANDORA BT: build info: HCI event carries no BTFW signature, keep scanning\n");
			pandora_log_sync();
			continue;
		}
		printf("PANDORA BT: build info: leader byte %#x, keep scanning\n", lead);
		pandora_log_sync();
	}
	if (err == 0) {
		err = ETIMEDOUT;
	}
	got = 0;
	if (err) {
		printf("PANDORA BT: build info: no response (error %d) - HAL init failure reason 63\n",
		    err);
		bt_dump("PERI build info raw", rx, got);
		pandora_log_sync();
		return err;
	}
parse:
	if (got < 14u || rx[12] > got - 13u || rx[12] > sizeof(rx) - 14u ||
	    memcmp(rx + 4, identity, sizeof(identity)) || rx[10] != 0x09) {
		printf("PANDORA BT: build info event rejected: status %u subcmd %u len %u, %u bytes\n",
		    got >= 10u ? rx[9] : 0xffu, got >= 11u ? rx[10] : 0xffu,
		    got >= 13u ? rx[12] : 0xffu, got);
		bt_dump("PERI build info ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	printf("PANDORA BT: build info event status %u, %u chars: ", rx[9], rx[12]);
	for (unsigned i = 0; i < rx[12]; i++) {
		printf("%c", rx[13 + i]);
	}
	printf("\n");
	return 0;
}

/* Level 20: PeriReset and the TME-L patch-map phase, all frames verbatim
 * from the captured Android trace (t=9.929180..10.199460).
 *
 * The post-download protocol map the trace pins down:
 *   9.929180  TX 6   31 00 f1 ff 01 03        PeriReset (f1 family)
 *   9.930053  TX 1   fd                        wake request
 *   (ROM re-enters the download window: 9.930447 TX 8  31 00 f0 ff 03 08 03 00
 *    - arbitrate variant subcmd 03 08 03 - and 9.930829 TX 7 31 00 f0 ff 02 05 03
 *    - version re-check subcmd 02 05 03 - before the TME-L segments)
 *   9.949244.. TX 251 31 00 f0 ff f6 06 03 <243B>  TME-L map segments
 *            (sub-op 06 03 = TME-L; the file is tmel_peach_20.elf, 68,952 B
 *             = 284 segments with a 183-byte tail. The map table carries two
 *             builds and the platform key BRAHMA_VER_2_0 - this Nezha is
 *             Ganges 2.0 - selects the 20 file. Level 20.2 proved the file is
 *             NOT the discriminator: the 1.1 file (63,096 B / 260 segments)
 *             and the 2.0 file get the SAME 63-byte status-2 event, byte for
 *             byte, so it is the request cadence/arguments that the ROM
 *             rejects, not the payload. Level 20.3 therefore streams the map
 *             at full speed like Android does.)
 *   10.199460 TX 5 01 00 fc 01 19               license prerequisite VSC
 *   10.202237.. TX 249 01 00 fc f5 1e <243B>   license VSC segments (sub-op 1e)
 * Each license segment is answered by a 04 0e 05 Command Complete
 * (status 00 sub-op 1e); the last gets 04 0e 08 .. 23 (license complete).
 *
 * This device has no cnss_softsku_peach.pfm on /vendor/bt_firmware/image/
 * (checked 2026-11-18), so like the HAL on this unit we SKIP the license
 * phase and record the fact; TME-L is the level-20 gate. */
/* Level 20.17: PERI GetVer with the EDL flag (31 00 f0 ff 02 05 00) at
 * trace 9.766328, before ActivateSS (9.773776). 20.15/20.16 sent ActivateSS
 * but never the GetVer that precedes it in the Android sequence; this is
 * the remaining PERI-session frame. Observation only. */
static int
bt_peri_getver_window(unsigned window_ms)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x00 };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI GetVer(00)");
	if (err) {
		return err;
	}
	/* Level 20.61 (v2055-A): the window is a parameter so the withheld-B
	 * liveness probe can ask the same question with 400 ms; the level-19
	 * caller below keeps the 700 ms it has always used. */
	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x05,
	    "PERI GetVer(00)");
	if (err) {
		printf("PANDORA BT: GetVer(00): no reply (error %d, %u bytes); continuing\n",
		    err, got);
		bt_dump("PERI GetVer(00) raw", rx, got);
		pandora_log_sync();
		return err;
	}
	printf("PANDORA BT: GetVer(00) reply: status %u subcmd %u ssid %u, %u bytes\n",
	    got >= 10u ? rx[9] : 0xffu, got >= 11u ? rx[10] : 0xffu,
	    got >= 12u ? rx[11] : 0xffu, got);
	bt_dump("PERI GetVer(00) reply", rx, got);
	pandora_log_sync();
	return 0;
}

/* The level-19 chain keeps its 700 ms window and its continue-on-silence
 * behaviour; only the probe that needs the answer state takes the error. */
static int
bt_peri_getver_peri(void)
{
	(void)bt_peri_getver_window(700u);
	return 0;
}

/* Level 20.15: the Android trace sends the f1-family ActivateSS frame
 * 31 00 f1 ff 02 02 0f at 9.773776, between Peri GetVer (9.766328) and
 * arbitrate (9.801908). Every 20.x build so far started at PeriReset and
 * never activated the PERI/TME-L subsystem, so the map was accepted on the
 * wire but never treated as a completed patch. This is the one f1 frame the
 * trace contains that the driver does not. Observation only: a missing
 * answer is logged and the level continues. */
static int
bt_peri_activate_ss(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf1, 0xff, 0x02, 0x02, 0x0f };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI ActivateSS");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(500, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x02,
	    "PERI ActivateSS");
	if (err) {
		printf("PANDORA BT: ActivateSS: no reply (error %d, %u bytes); continuing\n",
		    err, got);
		bt_dump("PERI ActivateSS raw", rx, got);
		pandora_log_sync();
		return 0;
	}
	printf("PANDORA BT: ActivateSS reply (subcmd %u, %u bytes)\n",
	    got >= 11u ? rx[10] : 0xffu, got);
	bt_dump("PERI ActivateSS reply", rx, got);
	pandora_log_sync();
	return 0;
}

static int
bt_peri_reset(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf1, 0xff, 0x01, 0x03 };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI reset request");
	if (err) {
		return err;
	}
	/* The trace shows no ACK for PeriReset itself before the fd wake;
	 * the reply the ROM emits for the f1 family (34 00 ff 07 f0 01 01
	 * f1 ff 01 02) belongs to the earlier ActivateSS at 9.773776. Wait
	 * bounded for ANY event; the next phases re-synchronize anyway. */
	clock_interval_to_deadline(300, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0xff, "PERI reset");
	if (err) {
		printf("PANDORA BT: PERI reset: no event (error %d, %u bytes) - continuing to the wake sequence\n",
		    err, got);
		pandora_log_sync();
	} else {
		printf("PANDORA BT: PERI reset event (subcmd %u, %u bytes)\n",
		    got >= 11u ? rx[10] : 0xffu, got);
		bt_dump("PERI reset raw", rx, got);
		pandora_log_sync();
	}
	/* fd wake, verbatim t=9.930053. The ROM answers with fc. */
	{
		const uint8_t wake = 0xfd;

		err = bt_uart_tx(&wake, 1, "PERI wake FD");
		if (err) {
			return err;
		}
	}
	clock_interval_to_deadline(300, NSEC_PER_MSEC, &deadline);
	for (unsigned controls = 0; controls < 32; controls++) {
		unsigned field = 0;
		uint8_t lead = 0;

		err = bt_rx_exact(&lead, 1, &field, deadline);
		if (err) {
			break;
		}
		if (lead == 0xfc || lead == 0xfe || lead == 0xff) {
			printf("PANDORA BT: PERI wake answer %#x\n", lead);
			break;
		}
		if (lead == 0x34) {
			/* an event arrived instead: consume nothing further,
			 * log it, and continue (the wake exchange tolerates it) */
			int e2;

			got = 1;
			rx[0] = lead;
			e2 = bt_rx_exact(rx + 1, 3, &field, deadline);
			if (!e2 && (unsigned)rx[3] <= sizeof(rx) - 4u) {
				(void)bt_rx_exact(rx + 4, rx[3], &field, deadline);
				got += field;
				bt_dump("PERI wake event", rx, got);
			}
			pandora_log_sync();
			break;
		}
		printf("PANDORA BT: PERI wake stray byte %#x\n", lead);
	}
	pandora_log_sync();
	return 0;
}

/* Level 20.13: state[4] names, from ConfigureTMESoC @0x12c494 and
 * TmelSocInit @0x12bc54. GetVsHciEvent @0x12d4bc writes rsp[9] into
 * this byte; the TME-L Patch Ntf path (ReadVsAsyncEvent) also sets 23
 * on success. */
static const char *
bt_peri_tme_state_name(unsigned state)
{
	switch (state) {
	case 0: return "unpatched/not done";
	case 5:
	case 6: return "TME-L unsupported or not patched by other SS";
	case 11: return "patching in progress by other SS";
	case 23: return "patched (Patch Ntf success)";
	default: return "unknown state";
	}
}

/* Arbitrate variant + version re-check the trace shows AFTER the reset,
 * verbatim: 31 00 f0 ff 03 08 03 00 (subcmd 8, the v3 flag byte 03 at
 * offset 7) and 31 00 f0 ff 02 05 03 (version family, flag 03). */
static int
bt_peri_arbitrate_v3(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x03, 0x08, 0x03, 0x00 };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI arbitrate v3 request");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x08,
	    "PERI arbitrate v3");
	if (err) {
		printf("PANDORA BT: arbitrate v3: no ACK (error %d)\n", err);
		bt_dump("PERI arbitrate v3 raw", rx, got);
		pandora_log_sync();
		return err;
	}
	if (got < 11u || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x08) {
		printf("PANDORA BT: arbitrate v3 rejected: %u bytes\n", got);
		bt_dump("PERI arbitrate v3 ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	/* Level 20.13: rx[9] is not just the ACK status - the HAL's
	 * GetVsHciEvent stores this same byte as state[4]
	 * (str w8, [x0, #4]; w8 = rsp[9]) and ConfigureTMESoC then branches
	 * on it: 0 = unpatched/not done, 23 = patched, 11 = another SS is
	 * patching, 5..6 = TME-L unsupported/not patched. Print the raw
	 * value and its meaning so the post-Stage-B re-query is decidable. */
	printf("PANDORA BT: arbitrate v3 ACK status %u (%s) subcmd 8 (%u bytes), TME state %u (%s)\n",
	    rx[9], bt_peri_tme_state_name(rx[9]), got, rx[9],
	    bt_peri_tme_state_name(rx[9]));
	pandora_log_sync();
	return 0;
}

/* Version re-check after the reset, verbatim t=9.930829:
 * 31 00 f0 ff 02 05 03. The 2026-11-18 12:0x level-20 run skipped this
 * frame and the ROM rejected the TME-L segments with status 2
 * (invalid patch version argument) - this gate is what it demanded. The
 * reply is the version family (subcmd 5 at offset 10, like the
 * 115200-phase version exchange). */
static int
bt_peri_version_v3(void)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x02, 0x05, 0x03 };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	err = bt_uart_tx(request, sizeof(request), "PERI version v3 request");
	if (err) {
		return err;
	}
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x05,
	    "PERI version v3");
	if (err) {
		printf("PANDORA BT: version v3: no reply (error %d, %u bytes)\n", err, got);
		bt_dump("PERI version v3 raw", rx, got);
		pandora_log_sync();
		return err;
	}
	/* Level 20.13: TMEPatchVerReq @0x12c0f4 only accepts a reply whose
	 * rsp[9] == 0 and rsp[11] == 3; print both plus the full frame so the
	 * post-Stage-B re-query can be compared against this pre-map one. */
	printf("PANDORA BT: version v3 reply: status %u subcmd %u ssid %u, %u bytes%s\n",
	    got >= 10u ? rx[9] : 0xffu, got >= 11u ? rx[10] : 0xffu,
	    got >= 12u ? rx[11] : 0xffu, got,
	    (got >= 12u && rx[9] == 0u && rx[11] == 3u)
	    ? " (TMEPatchVerReq gate PASS)" : " (TMEPatchVerReq gate not met)");
	bt_dump("PERI version v3 reply", rx, got);
	pandora_log_sync();
	return 0;
}

/* Level 20.13: one observation window that understands both framings the
 * ROM uses around Stage B: 34 00 ff <plen> EDL events (what the HAL's
 * PeriPatchDLManager reads) and 04 <evt> <plen> HCI events. The 34
 * records whose body class is f0 04 / f0 05 are the ROM's resident
 * notification stream (v213: 817 records, plen 252, ~144.7 ms apart);
 * they are counted, never treated as ACKs. A 34 event carrying the EDL
 * identity f0 01 01 f0 ff is decoded: status = rx[9], subcmd = rx[10],
 * flag = rx[11]. Returns 0 when want_sub was seen, ETIMEDOUT otherwise. */
/* Level 20.21: the post-map verdict probes are live again - bt_peri_level20
 * calls bt_peri_tme_state_probe and bt_peri_tme_verdict_watch after closing
 * the map with 0x20, exactly where TmelSocInit sends them in the HAL. */
static int
bt_peri_tme_probe_wait(uint8_t *rx, unsigned cap, unsigned *got, uint64_t deadline,
    uint8_t want_sub, const char *what)
{
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t sink[32];
	unsigned packets = 0;
	unsigned records = 0;
	unsigned f004 = 0;
	unsigned f005 = 0;
	unsigned patch = 0;
	unsigned hci = 0;
	unsigned stray = 0;
	unsigned named = 0;
	int err = 0;

	*got = 0;
	while (packets < 320u && mach_absolute_time() < deadline) {
		uint8_t lead = 0;
		unsigned field = 0;

		err = bt_rx_exact(&lead, 1, &field, deadline);
		if (err) {
			break;
		}
		if (lead == 0xfd) {
			const uint8_t ack = 0xfc;

			(void)bt_uart_tx(&ack, 1, "TME probe wake ACK FC");
			continue;
		}
		if (lead == 0xfc || lead == 0xfe || lead == 0xff) {
			continue;
		}
		packets++;
		if (lead == 0x34u) {
			uint8_t fh[3];
			unsigned plen;

			err = bt_rx_exact(fh, 3, &field, deadline);
			if (err) {
				break;
			}
			plen = (unsigned)fh[2];
			rx[0] = 0x34u;
			rx[1] = fh[0];
			rx[2] = fh[1];
			rx[3] = fh[2];
			if (plen > cap - 4u) {
				unsigned dropped = 0;

				while (dropped < plen) {
					unsigned take = plen - dropped > sizeof(sink)
					    ? (unsigned)sizeof(sink) : plen - dropped;

					err = bt_rx_exact(sink, take, &field, deadline);
					if (err) {
						break;
					}
					dropped += field;
				}
				records++;
				if (err) {
					break;
				}
				continue;
			}
			err = bt_rx_exact(rx + 4, plen, &field, deadline);
			if (err) {
				break;
			}
			*got = 4u + plen;
			if (*got >= 6u && rx[4] == 0xf0u && rx[5] == 0x04u) {
				f004++;
				continue;
			}
			if (*got >= 6u && rx[4] == 0xf0u && rx[5] == 0x05u) {
				f005++;
				continue;
			}
			if (*got >= 9u && memcmp(rx + 4, identity, sizeof(identity)) == 0) {
				unsigned sub = *got >= 11u ? rx[10] : 0xffu;
				unsigned status = *got >= 10u ? rx[9] : 0xffu;

				if (sub == want_sub) {
					return 0;
				}
				if (sub == 0x03u) {
					patch++;
					printf("PANDORA BT: %s: EDL patch event subcmd 3, status %u (%s), %u bytes\n",
					    what, status, bt_peri_edl_status_name(status), *got);
					bt_dump_wide("TME-L patch event", rx, *got);
					pandora_log_sync();
					continue;
				}
				if (named++ < 8u) {
					printf("PANDORA BT: %s: EDL event subcmd %u status %u (%s), %u bytes\n",
					    what, sub, status, bt_peri_edl_status_name(status), *got);
					bt_dump("TME probe EDL event", rx, *got);
					pandora_log_sync();
				}
				continue;
			}
			stray++;
			if (named++ < 8u) {
				printf("PANDORA BT: %s: unrecognized 34 record (%u bytes, plen %u)\n",
				    what, *got, plen);
				bt_dump("TME probe record", rx, *got);
				pandora_log_sync();
			}
			continue;
		}
		if (lead == 0x04u) {
			uint8_t eh[2];
			unsigned plen;

			err = bt_rx_exact(eh, 2, &field, deadline);
			if (err) {
				break;
			}
			plen = (unsigned)eh[1];
			hci++;
			if (plen > cap) {
				unsigned dropped = 0;

				while (dropped < plen) {
					unsigned take = plen - dropped > sizeof(sink)
					    ? (unsigned)sizeof(sink) : plen - dropped;

					err = bt_rx_exact(sink, take, &field, deadline);
					if (err) {
						break;
					}
					dropped += field;
				}
				if (err) {
					break;
				}
				continue;
			}
			err = bt_rx_exact(rx, plen, &field, deadline);
			if (err) {
				break;
			}
			*got = plen;
			printf("PANDORA BT: %s: HCI event %02x len %u\n", what, eh[0], plen);
			bt_dump_wide("TME probe HCI event", rx, plen);
			if (eh[0] == 0x0eu && plen >= 3u) {
				/* rx starts after the 4-byte 04 0e len ncmds
				 * header, so with the trace's 04 0e 05 01 00 fc
				 * 00 1e this is rx = 01 00 fc 00 1e: rx[0] is the
				 * command count, rx[1..2] the little-endian
				 * opcode, rx[3] the status and rx[4] the
				 * subcommand echo. */
				printf("PANDORA BT: %s: Command Complete status %u opcode %02x %02x ncmds %u trailing %02x %02x %02x %02x\n",
				    what, plen > 3u ? rx[3] : 0xffu, rx[2], rx[1], rx[0],
				    plen > 4u ? rx[4] : 0xffu, plen > 5u ? rx[5] : 0xffu,
				    plen > 6u ? rx[6] : 0xffu,
				    plen > 7u ? rx[7] : 0xffu);
			}
			pandora_log_sync();
			continue;
		}
		stray++;
		printf("PANDORA BT: %s: stray byte %#x\n", what, lead);
	}
	printf("PANDORA BT: %s: probe window ends after %u packet(s), f0 04 %u, f0 05 %u, patch evt %u, HCI %u, records %u, stray %u (error %d)\n",
	    what, packets, f004, f005, patch, hci, records, stray, err);
	pandora_log_sync();
	return err ? err : ETIMEDOUT;
}

/* Level 20.13: re-issue TMEArbitrate after Stage B and print rsp[9], the
 * byte the HAL's GetVsHciEvent stores as state[4]. The frame is the same
 * 8-byte v3 arbitrate sent before the map; only the position is new. If
 * the ROM accepted the download it should now answer 23 ("patched"),
 * instead of the 0 it returned before the map. Observation only. */
static void
bt_peri_tme_state_probe(const char *what)
{
	static const uint8_t request[] = { 0x31, 0x00, 0xf0, 0xff, 0x03, 0x08, 0x03, 0x00 };
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	printf("PANDORA BT: %s: post-stage-B TME state query 31 00 f0 ff 03 08 03 00\n",
	    what);
	pandora_log_sync();
	err = bt_uart_tx(request, sizeof(request), "TME state query");
	if (err) {
		printf("PANDORA BT: %s: state query TX failed (error %d)\n", what, err);
		pandora_log_sync();
		return;
	}
	clock_interval_to_deadline(1500, NSEC_PER_MSEC, &deadline);
	err = bt_peri_tme_probe_wait(rx, sizeof(rx), &got, deadline, 0x08, what);
	if (err) {
		printf("PANDORA BT: %s: no subcmd-8 answer (error %d, %u bytes)\n",
		    what, err, got);
		bt_dump("TME state query raw", rx, got);
		pandora_log_sync();
		return;
	}
	if (got < 11u || memcmp(rx + 4, identity, sizeof(identity)) != 0) {
		printf("PANDORA BT: %s: subcmd-8 answer malformed (%u bytes)\n", what, got);
		bt_dump("TME state query answer", rx, got);
		pandora_log_sync();
		return;
	}
	printf("PANDORA BT: %s: TME state %u (%s), subcmd %u, flag %u, %u bytes\n",
	    what, rx[9], bt_peri_tme_state_name(rx[9]), rx[10],
	    got >= 12u ? rx[11] : 0xffu, got);
	bt_dump("TME state query answer", rx, got);
	pandora_log_sync();
}

/* Level 20.13: read-only verdict window after the probes. No TX except the
 * fd-answer rule. Every 34 event that is not the resident f0 04/f0 05
 * stream is printed whole; a subcmd-3 EDL patch event is named as such. */
static void
bt_peri_tme_verdict_watch(unsigned window_ms, const char *what)
{
	uint8_t rx[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	uint64_t deadline;

	printf("PANDORA BT: %s: verdict watch %u ms, no request\n", what, window_ms);
	pandora_log_sync();
	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	(void)bt_peri_tme_probe_wait(rx, sizeof(rx), &got, deadline, 0xffu, what);
}

/* Level 20.14: preserve the raw byte stream that follows the peri map,
 * before any frame parser can drop or misalign it. The 20.10-20.13 runs
 * all reported 108-120 "dropped" bytes at the first record boundary and
 * never kept them; 20.13's Stage-B log showed the same class of unframed
 * bytes (e4 28 47 ...). This reads bytes only (fd is answered with fc),
 * prints the first 1024, and never treats a record as an ACK. */
static void
bt_peri_raw_dump(unsigned window_ms, const char *what)
{
	uint8_t buf[1024];
	unsigned n = 0;
	uint64_t deadline;

	printf("PANDORA BT: %s: raw window %u ms, no frame parsing\n", what, window_ms);
	pandora_log_sync();
	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	while (n < sizeof(buf) && mach_absolute_time() < deadline) {
		uint8_t byte = 0;
		unsigned field = 0;
		int err;

		err = bt_rx_exact(&byte, 1, &field, deadline);
		if (err) {
			break;
		}
		if (byte == 0xfd) {
			const uint8_t ack = 0xfc;

			(void)bt_uart_tx(&ack, 1, "raw wake ACK FC");
		}
		buf[n++] = byte;
	}
	printf("PANDORA BT: %s: raw %u byte(s)\n", what, n);
	bt_dump_wide("PERI TME-L raw stream", buf, n);
	pandora_log_sync();
}

/* TlvDnldSegment sub-op 06 03 (the TME-L map download) is reached via
 * bt_peri_tlv_download_sub(.., 0x03).
 *
 * Level 20.3 single variable: pace 1500 us -> 0 us (stream at full speed,
 * exactly as the RAM patch already does and as the Android HAL streams the
 * map: the trace shows the whole 68,952 B map going out inside ~250 ms with
 * zero per-segment read). Level 20.1 and 20.2 both returned the same 63-byte
 * status-2 event on the last segment while Android's own run had no RX at all
 * between its map start and its PatchVerReq - so the paced cadence itself is
 * now the suspect, not the file. */

/* Level 20.3: drain the UART RX FIFO once after the TME-L download.
 * Observability only - it issues no request and changes no transmission
 * cadence, so the single variable (pace) stays clean. What it records is
 * whatever the ROM sends unsolicited once the map is down: the HAL waits for
 * the TME-L patch notification (ConfigureTMESoC, "Patch Ntf success" /
 * "Patch Ntf failed"), and an unread notification would otherwise sit in the
 * FIFO and pollute the next phase. */
/* Level 20.11: ask the ROM for the TME-L patch verdict the way the HAL does.
 * Android's trace after the map runs 01 00 fc 01 19 (license prerequisite,
 * answered 04 0e 05 01 00 fc 00 1e), the license segments, then
 * 01 00 fc 01 23, answered 04 0e 08 01 00 fc 00 23 02 00 00 - the only place
 * in the capture where the ROM reports a status word after the map. This unit
 * has no cnss_softsku_peach.pfm, so the probe sends the 0x23 command alone and
 * records whatever answers it. Observation only: one 5-byte TX, no cadence
 * change, no retry. */
/* Level 20.11/20.12: send one 0xfc00 vendor command the way the HAL's
 * HciSendVsCmd does and record the answer window. The reference trace uses
 * this exact shape for four different sub-ops - 0x19 (start patch download,
 * answered 04 0e 05 01 00 fc 00 1e), the 245-byte data packets, 0x23
 * (answered 04 0e 08 01 00 fc 00 23 02 00 00) and 0x20 (end/verify) - so the
 * sender is parameterised here and the caller names the phase. Observation
 * only: one 5-byte TX, no retry, no cadence change. */
/* Level 20.14's dormant probes (bt_peri_tme_vs_cmd and
 * bt_peri_tme_hci_download) were retired in 20.21: their jobs are now done by
 * bt_peri_vs_cmd and bt_peri_hci_stage above, which the map phases call
 * directly and which carry the per-frame Command Complete check phase C needs.
 * The old bodies also assumed 0x23 belonged at 82 % of the mbn stage; the
 * trace shows it opens the nv stage instead, so that placement was wrong. */

/* Level 20.9: watch long enough to see where the dump stops, and stop trusting
 * a frame length that was not seen at a header boundary. l208 read 378 records
 * (seq 20..397, ~99 KB) in 55 s and the window, not the ROM, ended it, so the
 * size of the region is still unknown. This build keeps the same zero-request
 * observation and only (a) stretches the window to 158 s inside a 180 s trial,
 * (b) prints the raw 4-byte header on every record, and (c) logs every resync
 * run with the bytes it dropped, because l208's plen-168 frame and 120 shifted
 * bytes came from frame boundaries the reader could not vouch for. */
#define BT_PERI_RECORD_WINDOW_MS	158000u
#define BT_PERI_RECORD_SILENCE_MS	4000u
#define BT_PERI_RECORD_CAP		1100u

static void __unused
bt_peri_record_watch(const char *what)
{
	uint8_t hdr[4];
	uint8_t body[256];
	unsigned records = 0;
	unsigned bytes = 0;
	unsigned f004 = 0;
	unsigned f005 = 0;
	unsigned other = 0;
	unsigned resync = 0;
	/* Level 20.10: count HCI event packets seen in the window. The Android
	 * HAL's post-map exchange on 0xfc00 comes back as 04 0e Command Complete
	 * (04 0e 05 01 00 fc 00 1e, then 04 0e 08 01 00 fc 00 23 02 00 00), not as
	 * the 34 00 ff family; a verdict delivered that way used to be shifted
	 * through as noise, so count and print it here. */
	unsigned hci_evts = 0;
	unsigned hci_ccs = 0;
	/* Level 20.11: keep the bytes the resync walk discards. l209/l210 only
	 * counted them (108 bytes at t_ms 62), and that run is exactly the ROM's
	 * first answer to the last segment - it has to be read, not counted. */
	uint8_t lost[128];
	unsigned lost_len = 0;
	unsigned first_seq = 0xffffu;
	unsigned last_seq = 0xffffu;
	unsigned span_ms;
	uint64_t start = mach_absolute_time();
	uint64_t prev = 0;
	uint64_t until;
	uint64_t total_ns = 0;
	const char *why = "window";

	printf("PANDORA BT: %s: record watch %u ms, silence %u ms, cap %u\n",
	    what, BT_PERI_RECORD_WINDOW_MS, BT_PERI_RECORD_SILENCE_MS,
	    BT_PERI_RECORD_CAP);
	pandora_log_sync();
	clock_interval_to_deadline(BT_PERI_RECORD_WINDOW_MS, NSEC_PER_MSEC, &until);

	while (mach_absolute_time() < until && records < BT_PERI_RECORD_CAP) {
		uint64_t deadline;
		uint64_t now;
		uint64_t gap_ns = 0;
		uint64_t elapsed_ns = 0;
		unsigned got = 0;
		unsigned plen;
		unsigned bad = 0;
		unsigned shifted = 0;
		bool ok = true;
		int err;

		clock_interval_to_deadline(BT_PERI_RECORD_SILENCE_MS,
		    NSEC_PER_MSEC, &deadline);
		if (deadline > until) {
			deadline = until;
		}
		err = bt_rx_exact(hdr, 4, &got, deadline);
		if (err) {
			why = got ? "short header" : "silence";
			break;
		}
		/* A stream that was interrupted mid-frame leaves a partial payload
		 * in front of the next header; walk the window to a byte boundary
		 * (bounded) instead of giving up on the first odd byte. */
		while (!((hdr[0] == 0x34u && hdr[1] == 0x00u && hdr[2] == 0xffu) ||
		    hdr[0] == 0x04u)) {
			if (bad++ >= 128u) {
				why = "no header in 128 bytes";
				ok = false;
				break;
			}
			if (lost_len < sizeof(lost)) {
				lost[lost_len++] = hdr[0];
			}
			hdr[0] = hdr[1];
			hdr[1] = hdr[2];
			hdr[2] = hdr[3];
			got = 0;
			err = bt_rx_exact(hdr + 3, 1, &got, deadline);
			if (err) {
				why = "silence";
				ok = false;
				break;
			}
			resync++;
			shifted++;
		}
		if (!ok) {
			break;
		}
		/* Level 20.10: HCI event packet (04 <evt> <plen> <first param..>).
	 * The 4-byte read above already holds type, event code, length and the
	 * first parameter byte, so only len-1 more bytes remain. Consume them,
	 * print the whole event, and decode Command Complete (04 0e) far enough
	 * to name the 0xfc00 answer: status, opcode, and the trailing sub-op
	 * bytes Android's own run got (00 fc 00 1e / 00 fc 00 23 02 00 00). */
		if (hdr[0] == 0x04u) {
		unsigned evlen = hdr[2];
		unsigned params = 0;

		absolutetime_to_nanoseconds(mach_absolute_time() - start,
		    &gap_ns);
		hci_evts++;
		printf("PANDORA BT: %s: HCI event %02x len %u at t_ms %llu (resync %u)\n",
		    what, hdr[1], evlen, gap_ns / 1000000ULL, shifted);
		pandora_log_sync();
		if (evlen == 0u) {
			continue;
		}
		body[0] = hdr[3];
		params = 1;
		if (evlen > 1u) {
			got = 0;
			err = bt_rx_exact(body + 1, evlen - 1u, &got, deadline);
			if (err) {
				printf("PANDORA BT: %s: HCI event %02x body short (%u of %u)\n",
				    what, hdr[1], params + got, evlen);
				why = "short HCI event";
				break;
			}
			params += got;
		}
		bt_dump_wide("PERI HCI event", body, params);
		/* body[0] is the command count, body[1..2] the little-endian
		 * opcode, body[3] the status and body[4] the subcommand echo
		 * (the trace's 04 0e 05 01 00 fc 00 1e -> body = 01 00 fc 00 1e). */
		if (hdr[1] == 0x0eu && params >= 3u && body[1] == 0xfcu &&
		    body[2] == 0x00u) {
			hci_ccs++;
			printf("PANDORA BT: %s: 0xfc00 Command Complete status %u, %u trailing byte(s): %02x %02x %02x %02x %02x %02x\n",
			    what, params > 3u ? body[3] : 0xffu, params - 3u,
			    params > 4u ? body[4] : 0xffu, params > 5u ? body[5] : 0xffu,
			    params > 6u ? body[6] : 0xffu, params > 7u ? body[7] : 0xffu,
			    params > 8u ? body[8] : 0xffu, params > 9u ? body[9] : 0xffu);
		} else if (hdr[1] == 0x0eu && params >= 3u) {
			printf("PANDORA BT: %s: Command Complete status %u opcode %02x %02x\n",
			    what, params > 3u ? body[3] : 0xffu, body[2], body[1]);
		}
		pandora_log_sync();
		continue;
		}
		/* Level 20.9: a run of shifted bytes is where l208 lost alignment;
		 * name it once, with the header the run landed on, so the drift can
		 * be attributed instead of guessed at. */
		if (shifted) {
			absolutetime_to_nanoseconds(mach_absolute_time() - start,
			    &gap_ns);
			printf("PANDORA BT: %s: resync dropped %u byte(s) before record %u at t_ms %llu, header now %02x %02x %02x %02x\n",
			    what, shifted, records + 1u, gap_ns / 1000000ULL,
			    hdr[0], hdr[1], hdr[2], hdr[3]);
			bt_dump("PERI TME-L dropped bytes", lost, lost_len);
			lost_len = 0;
			pandora_log_sync();
		}
		/* plen is one byte, so 255 is the largest body asked for here
		 * and body[256] always covers it. */
		plen = hdr[3];
		if (plen == 0u) {
			continue;
		}
		/* Level 20.9: every frame in l208 was 252 except one that read as
		 * 168. Flag any other length together with the header it came from,
		 * so a real short record is never confused with a slipped reader. */
		if (plen != 252u) {
			printf("PANDORA BT: %s: frame plen %u is not 252, header %02x %02x %02x %02x, record %u\n",
			    what, plen, hdr[0], hdr[1], hdr[2], hdr[3],
			    records + 1u);
			pandora_log_sync();
		}
		got = 0;
		err = bt_rx_exact(body, plen, &got, deadline);
		if (err) {
			printf("PANDORA BT: %s: record body short (%u of %u bytes)\n",
			    what, got, plen);
			why = "short body";
			break;
		}
		records++;
		bytes += plen;
		now = mach_absolute_time();
		if (prev) {
			absolutetime_to_nanoseconds(now - prev, &gap_ns);
		}
		prev = now;
		absolutetime_to_nanoseconds(now - start, &elapsed_ns);
		if (plen >= 4u && body[0] == 0xf0u) {
			unsigned seq = (unsigned)body[2] |
			    ((unsigned)body[3] << 8);

			if (body[1] == 0x04u) {
				f004++;
			} else if (body[1] == 0x05u) {
				f005++;
			} else {
				other++;
			}
			if (first_seq == 0xffffu) {
				first_seq = seq;
			}
			last_seq = seq;
			printf("PANDORA BT: %s: record %u hdr %02x %02x %02x %02x plen %u class %02x %02x seq %04x body %u gap_us %llu t_ms %llu\n",
			    what, records, hdr[0], hdr[1], hdr[2], hdr[3], plen,
			    body[0], body[1], seq, plen - 4u,
			    gap_ns / 1000ULL, elapsed_ns / 1000000ULL);
			bt_dump_wide("PERI record body", body + 4, plen - 4u);
		} else {
			other++;
			printf("PANDORA BT: %s: non-record frame plen %u head %02x %02x %02x %02x t_ms %llu\n",
			    what, plen, body[0], body[1], body[2], body[3],
			    elapsed_ns / 1000000ULL);
			bt_dump_wide("PERI non-record frame", body, plen);
		}
		pandora_log_sync();
	}

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &total_ns);
	span_ms = (unsigned)(total_ns / 1000000ULL);
	printf("PANDORA BT: %s: watch ends (%s) after %u record(s), %u byte(s), seq %04x..%04x, class f0 04 %u / f0 05 %u / other %u, resync %u, HCI events %u (0xfc00 CC %u), %u ms\n",
	    what, why, records, bytes, first_seq, last_seq, f004, f005, other,
	    resync, hci_evts, hci_ccs, span_ms);
	pandora_log_sync();
}

/* Level 20.21: non-blocking RX flush for the bulk-answered stages. The trace
 * shows phase A and B produce no per-frame event, but a ROM that does answer
 * per frame must not be allowed to fill the RX FIFO and lose the frame that
 * matters. Everything read here is counted, not parsed; 0xfd is still answered
 * with 0xfc because dropping the wake request would stall the next command. */
static void
bt_peri_flush(unsigned limit, unsigned *bytes, unsigned *wakes)
{
	static const uint8_t ack = 0xfc;
	unsigned taken = 0;

	uint8_t head[32];
	unsigned hlen = 0;

	while (taken < limit && (bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
		uint8_t b = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		if (hlen < sizeof(head)) {
			head[hlen++] = b;
		}
		if (b == 0xfdu) {
			(void)bt_uart_tx(&ack, 1, "PERI flush wake ACK FC");
			if (wakes != NULL) {
				(*wakes)++;
			}
		}
		taken++;
	}
	/* A silent stage that still flushed 543 bytes means the ROM was talking
	 * and we were discarding it unread - which is exactly how a real reply can
	 * vanish while the stage still reports success. Show the first few chunks
	 * once each so the next run can identify what was thrown away. */
	if (taken != 0u && hlen != 0u) {
		static unsigned flush_shown;
		if (flush_shown < 4u) {
			flush_shown++;
			printf("PANDORA BT: flush took %u byte(s), first %u:",
			    taken, hlen);
			for (unsigned i = 0; i < hlen && i < 16u; i++) {
				printf(" %02x", head[i]);
			}
			printf("\n");
		}
	}
	if (bytes != NULL) {
		*bytes += taken;
	}
}

/* Level 20.21: read exactly one HCI event, treating leading 0xfd as the ROM's
 * wake request (answered 0xfc) and leading 0xfc/0xfe/0xff as line noise.
 * The filter only runs while no event byte has been accepted yet: 0xfc is a
 * legal payload byte inside the 0xfc00 Command Complete (04 0e 05 01 00 fc 00
 * 1e), so filtering mid-event would corrupt the very event being read. */
/* Record-skip state must survive a window boundary: a 34 00 ff <plen> record can
 * be split between two calls, and restarting at "look for 0x34" would scan the
 * leftover payload as if it were event starts (a stray 0x04 there can swallow the
 * real ack). File scope + a reset at every protocol-phase entry keeps it honest. */
static unsigned bt_vstate;
static unsigned bt_vskip;

static void
bt_peri_record_state_reset(void)
{
	bt_vstate = 0;
	bt_vskip = 0;
}

static int
bt_peri_cc_read(unsigned window_ms, uint8_t *ev, unsigned cap, unsigned *got,
    unsigned *wakes, const char *what, bool skip_records)
{
	static const uint8_t ack = 0xfc;
	unsigned dropped = 0;
	/* Records are only skipped when the caller asks for it. Phase C reads one
	 * exact Command Complete per frame and must never swallow payload bytes:
	 * a record header seen mid-stream (its start was drained by the previous
	 * stage) would otherwise make us skip 252 bytes that contain the real ack,
	 * which is exactly the timeout the 21:40 trial produced.
	 *
	 * The ROM also emits 0x34 vendor records: 34 00 ff <plen> <plen bytes>.
	 * Their payload is arbitrary binary and routinely contains 0x04, which the
	 * resync below would otherwise mistake for an HCI event header - that is how
	 * a real Command Complete ended up being parsed as "event 04 8f status 242".
	 * Skip the whole record by its declared length instead. */

	uint64_t deadline;

	*got = 0;
	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		uint8_t b;

		if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
			bt_sleep(100);
			continue;
		}
		b = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		if (bt_vstate != 0u) {
			bool matched = true;

			if (bt_vstate == 1u && b == 0x00u) {
				bt_vstate = 2u;
			} else if (bt_vstate == 2u && b == 0xffu) {
				bt_vstate = 3u;
			} else if (bt_vstate == 3u) {
				bt_vskip = b;
				bt_vstate = (bt_vskip != 0u) ? 4u : 0u;
			} else if (bt_vstate == 4u) {
				if (--bt_vskip == 0u) {
					bt_vstate = 0u;
				}
			} else {
				/* Not the expected 34 00 ff shape. Abandon the record and
				 * fall through, so this byte still gets a chance to be the
				 * first byte of a real event - dropping it could throw a
				 * genuine 0x04 away. */
				bt_vstate = 0u;
				matched = false;
			}
			if (matched) {
				continue;
			}
		}
		if (skip_records && b == 0x34u && *got == 0u) {
			/* Start of a 34 00 ff <plen> vendor record: validated and
			 * skipped by the state machine above on the next bytes. */
			bt_vstate = 1u;
			continue;
		}
		if (*got == 0u) {
			if (b == 0xfdu) {
				printf("PANDORA BT: %s: wake 0xfd answered 0xfc\n", what);
				pandora_log_sync();
				(void)bt_uart_tx(&ack, 1, "PERI HCI CC wake ACK FC");
				if (wakes != NULL) {
					(*wakes)++;
				}
				continue;
			}
			/* An HCI event always starts with 0x04. Anything else before it
			 * is line noise or a lost byte: record it and drop it instead of
			 * letting it fill the buffer and turn into a bogus EMSGSIZE.
			 * The trace shows the ROM's own dump frames start with 0x34, so
			 * that case is logged once with its first byte. */
			if (b != 0x04u) {
				if (dropped < 8u) {
					printf("PANDORA BT: %s: resync, dropped %#x before an HCI event\n",
					    what, b);
					pandora_log_sync();
				}
				dropped++;
				continue;
			}
		}
		ev[(*got)++] = b;
		if (*got >= 3u && *got >= 3u + ev[2]) {
			if (dropped != 0u) {
				printf("PANDORA BT: %s: %u byte(s) dropped before event %02x %02x\n",
				    what, dropped, ev[0], ev[1]);
				pandora_log_sync();
			}
			return 0;
		}
		if (*got >= cap) {
			return EMSGSIZE;
		}
	}
	if (dropped != 0u || bt_vstate != 0u) {
		printf("PANDORA BT: %s: window closed with %u byte(s) dropped, record state %u\n",
		    what, dropped, bt_vstate);
		pandora_log_sync();
	}
	return ETIMEDOUT;
}

/* One place for the version the driver prints. It used to be a literal inside the
 * banner and fell seven levels behind (the log said 20.24 while the code was
 * 20.35), which makes any post-hoc reading of a log attribute the wrong revision. */
#define BT_PERI_VER "20.35"

/* Level 20.43: drain the line to silence, the way upstream qbt_geni does.
 *
 * Every timing constant this lane has tried (40 ms, then 200 ms) was a guess at
 * how long the ROM keeps talking after a bulk stage. Upstream UniXNU/QcaBluetooth
 * does not guess: qbt_geni drains until the line goes quiet. That is the right
 * criterion here too - phase B's residual stream is what buried the 0x23 answer,
 * and a fixed window either cuts early (ack lost) or waits needlessly.
 *
 * quiet_ms is the gap that counts as silence; max_ms bounds the total wait and
 * keeps the whole sequence inside the 30 s image timer. Wake bytes are answered
 * but do not count as traffic. */
static unsigned
bt_peri_drain_silence(unsigned quiet_ms, unsigned max_ms, const char *what)
{
	uint64_t deadline, quiet_ticks, first_ticks, last_rx;
	unsigned bytes = 0;
	uint8_t head[48] = {0};
	unsigned head_n = 0;
	bool seen = false;   /* any byte at all, so the 48-byte head cap does not gate it */

	/* Level 20.60 (v2054, hard cap): max_ms/quiet_ms are milliseconds, but
	 * mach_absolute_time() counts timebase ticks - 19.2 MHz on this board, not
	 * nanoseconds. The previous lines multiplied by NSEC_PER_MSEC and compared
	 * the result against ticks, so the "500 ms" cap was 500e6 ticks = 26.04 s.
	 * That is exactly the v2053 drain: map A ended at 2.137 and the log printed
	 * "silenced" at 28.179, 26.04 s later, which stole 87 % of the 30 s window
	 * from phases B and C. Convert with the kernel clock helpers so the cap is a
	 * real 500 ms, the first-byte wait a real 200 ms, and quiet a real 4 ms. */
	clock_interval_to_deadline(max_ms, NSEC_PER_MSEC, &deadline);
	clock_interval_to_absolutetime_interval(quiet_ms, NSEC_PER_MSEC,
	    &quiet_ticks);
	/* Level 20.54: waiting for the first byte and waiting inside a stream are not
	 * the same problem. With one 4 ms threshold the drain gives up before a late
	 * answer even starts - exactly what 20.53 meant to fix (map A's answer arrived
	 * after the fixed 60 ms drain). The first byte now gets up to 200 ms, the gaps
	 * inside the stream keep the tight 4 ms that makes "silence" meaningful. */
	clock_interval_to_absolutetime_interval(200u, NSEC_PER_MSEC, &first_ticks);
	last_rx = mach_absolute_time();

	while (mach_absolute_time() < deadline) {
		uint8_t b;

		if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
			if (mach_absolute_time() - last_rx >= (seen ? quiet_ticks : first_ticks)) {
				break;
			}
			bt_sleep(100);
			continue;
		}
		b = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		if (b == 0xfdu) {
			const uint8_t ack = 0xfc;

			(void)bt_uart_tx(&ack, 1, "PERI silence wake ACK FC");
			seen = true;
			last_rx = mach_absolute_time();
			continue;
		}
		seen = true;
		bytes++;
		if (head_n < sizeof(head)) {
			/* What the drain is throwing away decides whether the line carries
			 * our own frames, records, events, or noise. A count alone cannot
			 * tell those apart - 165 KB of unknown bytes is exactly the kind of
			 * thing that hid the 0x23 answer for two days. */
			head[head_n++] = b;
		}
		last_rx = mach_absolute_time();
	}
	if (bytes == 0u) {
		/* Nothing ever arrived: the wait was first_ticks (200 ms), not quiet_ms.
		 * Printing "quiet 4 ms" here has already caused two misreadings today. */
		printf("PANDORA BT: %s: no traffic within %u ms (first-byte wait)\n",
		    what, 200u);
	} else {
		printf("PANDORA BT: %s: silenced after %u byte(s) (quiet %u ms)\n",
		    what, bytes, quiet_ms);
	}
	if (head_n != 0u) {
		bt_dump("PERI drain head", head, head_n);
	}
	pandora_log_sync();
	return bytes;
}

/* Level 20.49: listen for the ROM's own frame at several rates.
 *
 * Phase B ends and the line then carries ~165 KB of unstructured bytes at a
 * steady rate, with no loopback (routing loopback reads 0) and no CTS on this
 * board (IOS 0x1). A patch that reconfigures its UART would produce exactly
 * that: sampled at the wrong divisor, every frame becomes noise. QCA downloads
 * do change rate mid-sequence (EDL_SET_BAUDRATE, and upstream's qbt_boot takes
 * a baud argument), so this probe listens on each candidate and reports whether
 * the 04 0e event prefix appears there. Reader is raw on purpose: the point is
 * to detect framing, not to parse. */
static void
bt_peri_baud_probe(void)
{
	static const unsigned cand[] = { 4000000u, 3200000u, 3000000u, 2000000u,
	    1500000u, 921600u };

	for (unsigned k = 0; k < sizeof(cand) / sizeof(cand[0]); k++) {
		uint8_t buf[64] = {0};
		unsigned n = 0, pairs = 0;
		uint64_t dl;

		if (bt_uart_init(cand[k], false) != 0) {
			printf("PANDORA BT: baud probe %u: init failed\n", cand[k]);
			pandora_log_sync();
			continue;
		}
		clock_interval_to_deadline(120u, NSEC_PER_MSEC, &dl);
		while (mach_absolute_time() < dl && n < sizeof(buf)) {
			if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
				bt_sleep(100);
				continue;
			}
			buf[n] = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
			if (n >= 1u && buf[n - 1u] == 0x04u && buf[n] == 0x0eu) {
				pairs++;
			}
			n++;
		}
		printf("PANDORA BT: baud probe %u: %u byte(s)/120 ms, 04 0e %u, head %02x %02x %02x %02x\n",
		    cand[k], n, pairs, buf[0], buf[1], buf[2], buf[3]);
		pandora_log_sync();
	}
	(void)bt_uart_init(4000000u, false);
	printf("PANDORA BT: baud probe done; back to 4000000\n");
	pandora_log_sync();
}

/* Level 20.62 (v2055-A follow-up): map A's final 243-byte 06 03 segment
 * now waits for its TLV ACK (34 00 ff 08 f0 01 01 f0 ff <status> 06 <len>).
 *
 * Why: map A sends 284 segments and v2055-A ends there without asking. The
 * next thing that log shows is 0x19 silent, then GetVer(00) silent, judged
 * "ROM stalled" - but that verdict cannot tell a ROM that stopped inside the
 * 243-byte stream from one that was never asked to commit it. The ACK is the
 * ROM's own commit point (level 19 uses the same gate for the ram patch and
 * the NVM). status 0 = map A consumed; no ACK or a non-zero status is printed
 * with the raw bytes and returned, so phase A fails where it failed.
 *
 * One attempt, no retry, 1500 ms budget; the caller's B/C path is untouched
 * and only runs when this gate passes. */
static int
bt_peri_aseg_last_ack(unsigned seg, unsigned ack_ms, const char *what)
{
	static const uint8_t identity[] = { 0xf0, 0x01, 0x01, 0xf0, 0xff };
	uint8_t rx[64] = {0};
	unsigned got = 0;
	uint64_t deadline;
	int err;

	clock_interval_to_deadline(ack_ms, NSEC_PER_MSEC, &deadline);
	err = bt_peri_wait_sub(rx, sizeof(rx), &got, deadline, 0x06,
	    "PERI TME-L map A last segment");
	if (err) {
		printf("PANDORA BT: %s: last segment %u no ACK within %u ms (error %d, %u byte(s)); A stage unacknowledged\n",
		    what, seg, ack_ms, err, got);
		bt_dump("PERI map A last-segment raw", rx, got);
		pandora_log_sync();
		return err;
	}
	if (got < 11u || memcmp(rx + 4, identity, sizeof(identity)) ||
	    rx[9] != 0 || rx[10] != 0x06) {
		if (got >= 6u && rx[0] == 0x34 && rx[1] == 0 && rx[2] == 0xff &&
		    memcmp(rx + 4, identity, sizeof(identity))) {
			printf("PANDORA BT: %s: last segment %u: event is not a TLV ACK (plen %u, class %02x %02x), %u bytes\n",
			    what, seg, (unsigned)rx[3], (unsigned)rx[4], (unsigned)rx[5], got);
		} else {
			printf("PANDORA BT: %s: last segment %u ACK rejected: status %u (%s) subcmd %u, %u bytes\n",
			    what, seg, (unsigned)(got >= 10u ? rx[9] : 0xffu),
			    got >= 10u && rx[9] ? bt_peri_edl_status_name(rx[9]) : "-",
			    (unsigned)(got >= 11u ? rx[10] : 0xffu), got);
		}
		bt_dump("PERI map A last-segment ACK", rx, got);
		pandora_log_sync();
		return EPROTO;
	}
	printf("PANDORA BT: %s: last segment %u ACK status 0 subcmd 6 (%u bytes, %u ms budget)\n",
	    what, seg, got, ack_ms);
	pandora_log_sync();
	return 0;
}

/* Level 20.21: phase A at the trace's own cadence.
 *
 * The 4 ms/segment pacing 20.13 introduced was a guess made before the Android
 * capture was decoded. The trace settles it: phase A spans 9.949244-10.145364
 * (196 ms) for 71,284 wire bytes, and 71,284 x 10 bits / 4 Mbaud = 178 ms - so
 * the HAL runs the map at wire speed and the UART is the only limiter. This
 * loop therefore sends every segment back to back and only polls the RX FIFO
 * between frames, which keeps 0xfd answered without adding delay. */
static int
bt_peri_tlv_stage(const uint8_t *fw, unsigned size, const char *what, uint8_t sub06,
    unsigned last_ack_ms)
{
	bt_peri_record_state_reset();
	uint8_t frame[BT_FW_SEG_MAX + 8u];
	unsigned sent = 0;
	unsigned seg = 0;
	unsigned flushed = 0;
	unsigned wakes = 0;
	unsigned nseg = (size + BT_FW_SEG_MAX - 1u) / BT_FW_SEG_MAX;
	unsigned last = size % BT_FW_SEG_MAX;
	int err;

	if (last == 0u) {
		last = BT_FW_SEG_MAX;
	}
	/* Level 20.57: the log must not claim wire speed while 20.51 paces this stage.
	 * The v2050 log still said "wire speed" for map A even though every segment
	 * now waits 1.5 ms - a lie of exactly the kind that has misled this lane
	 * three times today (a stale marker, a discarded payload, a mis-scaled drain). */
	printf("PANDORA BT: %s: TLV 06 %02x stage, %u bytes -> %u frames (last %u), %s\n",
	    what, sub06, size, nseg, last,
	    (bt_level >= 20) ? "paced 1500 us" : "wire speed");
	pandora_log_sync();
	bt_tx_long_quiet = true;
	bt_tx_long_frames = 0;
	bt_tx_long_bytes = 0;
	while (sent < size) {
		unsigned len = size - sent;

		if (len > BT_FW_SEG_MAX) {
			len = BT_FW_SEG_MAX;
		}
		frame[0] = 0x31;
		frame[1] = 0x00;
		frame[2] = 0xf0;
		frame[3] = 0xff;
		frame[4] = (uint8_t)(len + 3u);
		frame[5] = 0x06;
		frame[6] = sub06;
		frame[7] = (uint8_t)len;
		for (unsigned i = 0; i < len; i++) {
			frame[8u + i] = fw[sent + i];
		}
		err = bt_uart_tx_long(frame, len + 8u, what);
		if (err == 0 && bt_level >= 20) {
			bt_sleep(BT_PERI_TLV_PACE_US);
		}
		if (err) {
			bt_tx_long_quiet = false;
			printf("PANDORA BT: %s: frame %u/%u failed (error %d) after %u bytes\n",
			    what, seg + 1u, nseg, err, sent);
			pandora_log_sync();
			return err;
		}
		sent += len;
		seg++;
		/* Do not flush after the final frame: the ROM's bulk answer arrives
		 * exactly then, and flush discards everything that is not 0xfd. The
		 * caller's bt_peri_bulk_drain is what should read it. */
		if (sent < size) {
			bt_peri_flush(64u, &flushed, &wakes);
		}
		if ((seg & 63u) == 0u) {
			pandora_log_sync();
		}
	}
	bt_tx_long_quiet = false;
	printf("PANDORA BT: %s: %u frames sent (%u bytes), %u wake(s), %u byte(s) flushed\n",
	    what, seg, sent, wakes, flushed);
	printf("PANDORA BT: %s: %u TX command(s), %llu byte(s) on the wire, no per-frame log\n",
	    what, bt_tx_long_frames, (unsigned long long)bt_tx_long_bytes);
	if (last_ack_ms != 0u) {
		err = bt_peri_aseg_last_ack(seg, last_ack_ms, what);
		if (err) {
			pandora_log_sync();
			return err;
		}
	}
	pandora_log_sync();
	return 0;
}

/* Level 20.38: wait for one specific VS Command Complete by exact prefix.
 *
 * The Android trace answers 0x23 with an 11-byte event
 *   04 0e 08 01 00 fc 00 23 02 00 00
 * 0.34 ms after the command. Our generic reader entered its 34 00 ff record-skip
 * state on the bytes that arrive just before it and swallowed the whole event
 * (real log: "window closed with 147 byte(s) dropped, record state 4"), so the
 * command looked unanswered.
 *
 * This matcher cannot fall into that state: it looks only for the fixed prefix
 * 04 0e <len> 01 00 fc 00 <sub> and drops everything else. */
static int
bt_peri_wait_cc_sub(uint8_t sub, unsigned window_ms, uint8_t *ev, unsigned cap,
    unsigned *got, uint8_t *tail, unsigned tail_cap, unsigned *tail_len,
    const char *what)
{
	uint8_t win[8] = {0};

	/* A HCI event is at most 258 bytes, but the caller's buffer is its own
	 * business: refuse rather than write eight bytes into something small. */
	if (ev == NULL || cap < sizeof(win)) {
		printf("PANDORA BT: %s: ev buffer too small (%u < 8)\n", what, cap);
		return EINVAL;
	}
	unsigned filled = 0, dropped = 0;
	uint64_t deadline;

	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		uint8_t b;

		if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
			bt_sleep(100);
			continue;
		}
		b = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		if (b == 0xfdu) {
			const uint8_t ack = 0xfc;

			(void)bt_uart_tx(&ack, 1, "PERI sub wake ACK FC");
			continue;
		}
		if (filled < sizeof(win)) {
			win[filled++] = b;
		} else {
			for (unsigned i = 1; i < sizeof(win); i++) {
				win[i - 1u] = win[i];
			}
			win[sizeof(win) - 1u] = b;
		}
		if (filled < sizeof(win)) {
			continue;
		}
		if (win[0] == 0x04u && win[1] == 0x0eu && win[3] == 0x01u &&
		    win[4] == 0x00u && win[5] == 0xfcu && win[6] == 0x00u &&
		    win[7] == sub) {
			for (unsigned i = 0; i < sizeof(win); i++) {
				ev[i] = win[i];
			}
			if (got != NULL) {
				*got = sizeof(win);
			}
			/* The event is 3 + plen bytes in total and only 8 were consumed.
			 * Leaving the tail in the FIFO poisons the next reader: for 0x23 it
			 * is 3 bytes, but the 0x20 build-info answer has plen = 117 and would
			 * leave 111 bytes behind. Drain what belongs to this event. */
			if (tail_len != NULL) {
				*tail_len = 0;
			}
			if (win[2] > 5u) {
				unsigned rest = (unsigned)win[2] - 5u;
				uint64_t tail_deadline;

				clock_interval_to_deadline(50u, NSEC_PER_MSEC, &tail_deadline);
				while (rest != 0u && mach_absolute_time() < tail_deadline) {
					uint8_t tb;

					if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
						bt_sleep(50);
						continue;
					}
					tb = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
					if (tb == 0xfdu) {
						/* A wake byte is not payload: still answer it, or the
						 * ROM waits for the ack while we drain its event. */
						const uint8_t ack = 0xfc;

						(void)bt_uart_tx(&ack, 1, "PERI tail wake ACK FC");
						continue;
					}
					/* Keep the payload when the caller asked for it: the
					 * 0x20 build-info answer carries oBTFW.GANGES in these
					 * bytes, so discarding them would throw away evidence. */
					if (tail != NULL && tail_len != NULL &&
					    *tail_len < tail_cap) {
						tail[(*tail_len)++] = tb;
					}
					rest--;
				}
				if (rest != 0u) {
					printf("PANDORA BT: %s: sub %02x event tail %u byte(s) left\n",
					    what, sub, rest);
					pandora_log_sync();
				}
			}
			if (dropped != 0u) {
				printf("PANDORA BT: %s: %u byte(s) before the sub %02x CC\n",
				    what, dropped, sub);
				pandora_log_sync();
			}
			return 0;
		}
		dropped++;
	}
	printf("PANDORA BT: %s: no sub %02x CC within %u ms (%u byte(s) dropped)\n",
	    what, sub, window_ms, dropped);
	pandora_log_sync();
	return ETIMEDOUT;
}

/* Level 20.30: match the phase-C Command Complete by exact byte pattern.
 *
 * The generic event parser is the wrong tool here. Phase C must return exactly
 * one known ack per frame, and the stream around it also carries dump payload:
 * eight consecutive 0x04 bytes (common inside a 34 00 ff record) each start a
 * bogus "event" with plen=4, and two retries of the generic parser then consume
 * the real ack before it can be read - verified by replay, not assumed.
 *
 * A sliding 8-byte window cannot be fooled that way: it looks only for the one
 * pattern the ROM sends as a per-frame ack, 04 0e 05 01 00 fc 00 1e, and drops
 * everything else. */
static int
bt_peri_wait_cc8(unsigned window_ms, uint8_t *ev, const char *what)
{
	static const uint8_t want[8] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x00, 0x1e };
	uint8_t win[8] = {0};
	uint8_t head[48] = {0};  /* first bytes seen, for identification on timeout */
	unsigned head_n = 0;
	unsigned filled = 0;
	uint64_t total = 0;      /* every byte read, for an exact drop count */
	uint64_t deadline;

	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		uint8_t b;

		if (!(bt_rd(BT_W_SE, SE_RX_FIFO_ST) & 0x1ffffffu)) {
			bt_sleep(100);
			continue;
		}
		b = (uint8_t)bt_rd(BT_W_SE, SE_RX_FIFO);
		if (b == 0xfdu) {
			const uint8_t ack = 0xfc;

			(void)bt_uart_tx(&ack, 1, "PERI CC8 wake ACK FC");
			continue;
		}
		total++;
		if (head_n < sizeof(head)) {
			/* Keeping the leading bytes is the difference between "the ack
			 * never came" and knowing what did arrive - the 1,024-byte stream
			 * this lane keeps seeing could not be identified because only a
			 * count was logged. */
			head[head_n++] = b;
		}
		if (filled < sizeof(win)) {
			win[filled++] = b;
		} else {
			for (unsigned i = 1; i < sizeof(win); i++) {
				win[i - 1u] = win[i];
			}
			win[sizeof(win) - 1u] = b;
		}
		if (filled < sizeof(win)) {
			continue;
		}
		if (__builtin_memcmp(win, want, sizeof(want)) == 0) {
			for (unsigned i = 0; i < sizeof(win); i++) {
				ev[i] = win[i];
			}
			if (total > sizeof(win)) {
				/* exact: everything read minus the eight that matched */
				printf("PANDORA BT: %s: %llu byte(s) before the Command Complete\n",
				    what, (unsigned long long)(total - sizeof(win)));
				pandora_log_sync();
			}
			return 0;
		}
	}
	if (total != 0u) {
		printf("PANDORA BT: %s: window closed after %llu byte(s) without a CC\n",
		    what, (unsigned long long)total);
		bt_dump("PERI CC8 window head", head, head_n);
		pandora_log_sync();
	}
	return ETIMEDOUT;
}

/* Level 20.21: one HCI 0xfc00 data stage. Frame layout is the one the trace
 * and PatchDLManager::FrameHciPkt agree on:
 *     01 00 fc <seglen+2> 1e <seglen> <seglen bytes>
 * per_frame_cc selects the ROM's answer discipline: phase C (the nv stage)
 * gets one 8-byte Command Complete per frame and needs the RX FIFO drained
 * frame by frame; phases A and B are answered only in bulk at their end, so
 * they run at wire speed and the caller drains afterwards. */
static int
bt_peri_hci_stage(const uint8_t *fw, unsigned size, const char *what,
    bool per_frame_cc)
{
	bt_peri_record_state_reset();
	uint8_t frame[6u + BT_FW_SEG_MAX];
	/* The ROM's answers are not 8 bytes in general: the 0x23 reply is 11 B and
	 * the 0x20 build-info reply is 117 B. A 16-byte buffer made the very first
	 * C frame return EMSGSIZE before the event could even be parsed. */
	uint8_t ev[BT_PERI_EVT_MAX];
	unsigned sent = 0;
	unsigned seg = 0;
	unsigned ccs = 0;
	unsigned wakes = 0;
	unsigned flushed = 0;
	uint8_t last_sub = 0;
	unsigned nseg = (size + BT_FW_SEG_MAX - 1u) / BT_FW_SEG_MAX;
	unsigned last = size % BT_FW_SEG_MAX;
	int err;

	if (last == 0u) {
		last = BT_FW_SEG_MAX;
	}
	printf("PANDORA BT: %s: HCI 0xfc00 stage, %u bytes -> %u frames (last %u), %s\n",
	    what, size, nseg, last,
	    per_frame_cc ? "one Command Complete per frame" : "wire speed, bulk answer");
	pandora_log_sync();
	bt_tx_long_quiet = true;
	bt_tx_long_frames = 0;
	bt_tx_long_bytes = 0;
	while (sent < size) {
		unsigned len = size - sent;

		if (len > BT_FW_SEG_MAX) {
			len = BT_FW_SEG_MAX;
		}
		frame[0] = 0x01;
		frame[1] = 0x00;
		frame[2] = 0xfc;
		frame[3] = (uint8_t)(len + 2u);
		frame[4] = 0x1e;
		frame[5] = (uint8_t)len;
		for (unsigned i = 0; i < len; i++) {
			frame[6u + i] = fw[sent + i];
		}
		err = bt_uart_tx_long(frame, len + 6u, what);
		if (err) {
			bt_tx_long_quiet = false;
			printf("PANDORA BT: %s: frame %u/%u failed (error %d) after %u bytes\n",
			    what, seg + 1u, nseg, err, sent);
			pandora_log_sync();
			return err;
		}
		sent += len;
		seg++;
		if (per_frame_cc) {
			/* The trace's per-frame ack is 04 0e 05 01 00 fc 00 1e:
			 * plen 5, one command, opcode 0xfc00, status 0, and the
			 * subcommand echo last. Late acks from the previous bulk
			 * stage look like 04 0e 08 01 00 fc 00 23 ... (plen 8),
			 * so they are logged and skipped instead of being taken
			 * for this frame's ack or aborting the stage. */
			unsigned tries = 0;
			bool acked = false;

			/* Time budget. The trace spaces phase C one frame every 2.70 ms
			 * and the ROM answers inside 2 ms, so 40 ms per try is a 15x
			 * margin. Eight 200 ms tries would allow 1.6 s per frame and
			 * 91 s for the 57 frames - past the whole 30 s trial. Four tries
			 * at 40 ms caps the stage at 9.1 s in the worst case. */
			while (!acked && tries < 1u) {
				tries++;
				/* bt_peri_wait_cc8() returns only when the exact 8-byte
				 * Command Complete has been matched, so there is nothing left
				 * to validate here - and nothing that can fail. An earlier
				 * revision kept the old got>=8 && ev[2]==5 checks after the
				 * switch to the matcher, but `got` is never advanced by it:
				 * those tests were permanently false and phase C would have
				 * failed on every frame even with a perfect ack. */
				err = bt_peri_wait_cc8(200u, ev, what);
				if (err) {
					bt_tx_long_quiet = false;
					printf("PANDORA BT: %s: frame %u/%u got no Command Complete (error %d)\n",
					    what, seg, nseg, err);
					pandora_log_sync();
					return err;
				}
				acked = true;
				last_sub = ev[7];
				ccs++;
				continue;
			}
			if (!acked) {
				bt_tx_long_quiet = false;
				printf("PANDORA BT: %s: frame %u/%u never acked after %u event(s)\n",
				    what, seg, nseg, tries);
				pandora_log_sync();
				return EPROTO;
			}
		}
		if (!per_frame_cc && (seg & 63u) == 0u && sent < size) {
			/* Same rule as tlv_stage: keep the last frame's answer for the
			 * caller's drain instead of throwing it away here. */
			bt_peri_flush(4096u, &flushed, &wakes);
			pandora_log_sync();
		}
	}
	bt_tx_long_quiet = false;
	/* Level 20.56: the bulk path must consume its own final Command Complete.
	 *
	 * Only the per-frame path (phase C) waits for a CC, so the 1,374-frame bulk
	 * stage reported "0 Command Complete(s)". btqca states the last segment is
	 * always acknowledged, and the v2050 log shows the cost of ignoring it: the
	 * next command reported "no sub 19 CC within 500 ms (7965 byte(s) dropped)",
	 * i.e. B's trailing CC was eaten by the following window.
	 *
	 * Wait once, bounded, and say so in the log. */
	if (!per_frame_cc && sent != 0u) {
		uint8_t lcc[BT_PERI_EVT_MAX];
		int cerr = bt_peri_wait_cc8(500u, lcc, what);

		if (cerr == 0) {
			last_sub = lcc[7];
			ccs++;
		}
		printf("PANDORA BT: %s: final Command Complete %s (error %d)\n",
		    what, cerr == 0 ? "received" : "missing", cerr);
		pandora_log_sync();
	}
	printf("PANDORA BT: %s: %u frames sent (%u bytes), %u Command Complete(s), last sub %02x, %u wake(s), %u byte(s) flushed\n",
	    what, seg, sent, ccs, last_sub, wakes, flushed);
	printf("PANDORA BT: %s: %u TX command(s), %llu byte(s) on the wire, no per-frame log\n",
	    what, bt_tx_long_frames, (unsigned long long)bt_tx_long_bytes);
	pandora_log_sync();
	return 0;
}

/* Level 20.21: send one 5-byte 0xfc00 vendor command (01 00 fc 01 <subcmd>) the
 * way HciSendVsCmd does, and record the answer without making it fatal: the
 * trace shows three of them (0x19 opens the mbn stage, 0x23 opens the nv stage,
 * 0x20 closes the map) and their answers differ in length but never in shape.
 * Returns 0 when any HCI event came back, ETIMEDOUT when the window closed. */
static int
bt_peri_vs_cmd(uint8_t sub, unsigned window_ms, const char *what)
{
	bt_peri_record_state_reset();
	uint8_t request[5] = { 0x01, 0x00, 0xfc, 0x01, 0x00 };
	uint8_t ev[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	unsigned tlen = 0;
	int err;

	request[4] = sub;
	printf("PANDORA BT: %s: VS command 01 00 fc 01 %02x\n", what, sub);
	pandora_log_sync();
	err = bt_uart_tx(request, sizeof(request), "PERI TME-L VS command");
	if (err) {
		printf("PANDORA BT: %s: VS command TX failed (error %d)\n", what, err);
		pandora_log_sync();
		return err;
	}
	/* The ROM echoes the subcommand in ev[7]: the trace answers 0x19 with
	 * 04 0e 05 01 00 fc 00 19, 0x23 with ... 00 23 and 0x20 with ... 00 20.
	 * Accepting any event here let a stale reply stand in for this command
	 * (the real one was then eaten by the next stage), so match the echo and
	 * skip up to four foreign events before giving up. */
	err = ETIMEDOUT;
	for (unsigned tries = 0; tries < 4u; tries++) {
		unsigned w = (tries == 0u) ? window_ms : 50u;
		/* Exact-prefix matcher instead of the generic reader: the generic one
		 * enters its 34 00 ff record state on the bytes preceding the answer
		 * and then swallows the whole event (measured: 147 bytes dropped,
		 * record state 4, 0x23 reported unanswered). */
		err = bt_peri_wait_cc_sub(sub, w, ev, sizeof(ev), &got,
			ev + 8u, sizeof(ev) - 8u, &tlen, what);
		if (err) {
			break;
		}
		if (ev[0] == 0x04u && ev[1] == 0x0eu && got >= 8u && ev[7] == sub) {
			if (tlen != 0u) {
				/* The payload is what carries the evidence for 0x20
				 * (oBTFW.GANGES in a 117-byte build-info answer). Without this
				 * line the plan's criterion cannot be checked from the log at
				 * all - tlen was captured and then never reported. */
				bool has_tag = false;
				unsigned lim = (tlen > 96u) ? 96u : tlen;

				for (unsigned i = 0u; i + 5u <= tlen; i++) {
					if (__builtin_memcmp(ev + 8u + i, "oBTFW", 5) == 0) {
						has_tag = true;
						break;
					}
				}
				printf("PANDORA BT: %s: VS command %02x payload %u byte(s), oBTFW %s\n",
				    what, sub, tlen, has_tag ? "present" : "absent");
				bt_dump("VS payload head", ev + 8u, lim);
				pandora_log_sync();
			}
			if (ev[6] != 0x00u) {
				printf("PANDORA BT: %s: VS command %02x answered status %u\n",
				    what, sub, ev[6]);
			} else {
				/* Level 20.59: success used to be silent, so "map B open got its
				 * sub 19 CC" - a pre-registered criterion for the next run - had no
				 * line to grep. A criterion that cannot be observed is not a
				 * criterion; this lane has lost hours to exactly that pattern. */
				printf("PANDORA BT: %s: VS command %02x answered (status 0, %u byte(s))\n",
				    what, sub, got);
			}
			pandora_log_sync();
			err = 0;
			break;
		}
		printf("PANDORA BT: %s: VS command %02x skipped foreign event %02x %02x len %u echo %02x\n",
		    what, sub, ev[0], got > 1u ? ev[1] : 0u, got > 2u ? ev[2] : 0u,
		    got >= 8u ? ev[7] : 0x00u);
		pandora_log_sync();
	}
	if (err) {
		printf("PANDORA BT: %s: VS command %02x answered nothing in %u ms (error %d)\n",
		    what, sub, window_ms, err);
		pandora_log_sync();
		return err;
	}
	/* Status is ev[6] and the subcommand echo is ev[7]: the trace's
	 * 04 0e 08 01 00 fc 00 23 02 00 00 (the 0x23 answer) and
	 * 04 0e 75 01 00 fc 00 20 6f 42 54 46 ... (the 0x20 answer, whose
	 * payload is the ASCII "oBTFW...") both put status first. */
	printf("PANDORA BT: %s: VS command answered event %02x %02x len %u status %u sub %02x\n",
	    what, ev[0], got > 1u ? ev[1] : 0u, got > 2u ? ev[2] : 0u,
	    (ev[0] == 0x04u && got >= 7u) ? ev[6] : 0xffu,
	    (ev[0] == 0x04u && got >= 8u) ? ev[7] : 0x00u);
	bt_dump_wide("PERI VS answer", ev, got < sizeof(ev) ? got : sizeof(ev));
	pandora_log_sync();
	return 0;
}

/* Level 20.61 (v2055-A): both 0x19 windows closed and the B stage was
 * withheld. Two states produce that log and the fix differs: the ROM
 * stopped answering, or it still lives and only the 0x19 open is rejected.
 * Ask the two paths that answered before the B open, each with a 400 ms
 * window (the post-B liveness probe uses the same 400 ms and answered at
 * 0.44 s in the 0568 capture). GetVer(00) goes first so a 0x19 answer is
 * not masked by the PERI frame in front of it. Observation only: two TX
 * commands, no retry, no stage change; the caller returns either way. */
static void
bt_peri_b_open_liveness(void)
{
	int gerr = bt_peri_getver_window(400u);
	int verr = bt_peri_vs_cmd(0x19u, 400u,
	    "PERI map B open liveness probe (0x19)");
	const char *g = (gerr == 0) ? "answered" : "silent";
	const char *v = (verr == 0) ? "answered" : "silent";
	const char *why;

	if (gerr == 0 && verr == 0) {
		why = "ROM alive, only the 0x19 open rejected";
	} else if (gerr == 0) {
		why = "ROM alive on GetVer, 0x19 path stalled";
	} else if (verr == 0) {
		why = "0x19 answered, GetVer path stalled";
	} else {
		why = "ROM stalled, no probe answered";
	}
	printf("PANDORA BT: map B open liveness: GetVer(00) %s (error %d), 0x19 %s (error %d) -> %s\n",
	    g, gerr, v, verr, why);
	pandora_log_sync();
}

/* Level 20.61 (v2055-A): keep the f0 04 dc..df vendor records whole. The
 * 0568 capture put four of them (dc/dd/de/df) in the first 1024 bytes after
 * the withheld B open, each inside a 34 00 ff fc record; bt_peri_raw_dump
 * keeps a flat 1024-byte window, so a record can be cut at the cap and the
 * log carries no boundary to say which bytes belong to which packet. Parse
 * the record header here and print 4 + plen bytes per match, so the payload
 * can be decoded offline without guessing where a record starts. */
static void
bt_peri_vendor_dcdf_dump(unsigned window_ms, const char *what)
{
	static const uint8_t ack = 0xfc;
	uint8_t buf[2048];
	unsigned n = 0;
	unsigned records = 0;
	unsigned matches = 0;
	unsigned cut = 0;
	uint64_t deadline;

	printf("PANDORA BT: %s: vendor watch %u ms, whole 34 00 ff packet(s)\n",
	    what, window_ms);
	pandora_log_sync();
	clock_interval_to_deadline(window_ms, NSEC_PER_MSEC, &deadline);
	while (n < sizeof(buf) && mach_absolute_time() < deadline) {
		uint8_t byte = 0;
		unsigned field = 0;
		int err;

		err = bt_rx_exact(&byte, 1, &field, deadline);
		if (err) {
			break;
		}
		if (byte == 0xfdu) {
			(void)bt_uart_tx(&ack, 1, "vendor watch ACK FC");
		}
		buf[n++] = byte;
	}
	printf("PANDORA BT: %s: vendor watch %u byte(s)\n", what, n);

	for (unsigned i = 0; i + 4u <= n; ) {
		unsigned plen;
		const uint8_t *body;

		if (buf[i] != 0x34u || buf[i + 1u] != 0x00u || buf[i + 2u] != 0xffu) {
			i++;
			continue;
		}
		plen = buf[i + 3u];
		if (i + 4u + plen > n) {
			cut++;
			printf("PANDORA BT: %s: record at %u declares %u body byte(s), %u captured\n",
			    what, i, plen, n - i - 4u);
			break;
		}
		body = buf + i + 4u;
		records++;
		if (plen >= 7u && body[0] == 0xf0u && body[1] == 0x04u &&
		    body[2] >= 0xdcu && body[2] <= 0xdfu) {
			matches++;
			printf("PANDORA BT: %s: record %u at %u: plen %u, vendor event f0 04 %02x, %u byte(s) whole\n",
			    what, records, i, plen, body[2], 4u + plen);
			bt_dump_wide("PERI f0 04 dc-df record", buf + i, 4u + plen);
			pandora_log_sync();
		}
		i += 4u + plen;
	}
	if (matches == 0u && n != 0u) {
		bt_dump("PERI vendor watch head", buf, n < 32u ? n : 32u);
	}
	printf("PANDORA BT: %s: %u record(s), %u matching f0 04 dc-df, %u truncated\n",
	    what, records, matches, cut);
	pandora_log_sync();
}

/* Level 20.21: drain whatever the ROM left after a bulk-answered stage, then
 * answer its wake request. Phases A and B produce no per-frame event, but the
 * ROM does raise 0xfd once the batch is complete - and the trace shows that
 * 0xfd must be answered 0xfc before the next command is accepted. */
static void
bt_peri_bulk_drain(unsigned window_ms, const char *what)
{
	bt_peri_record_state_reset();
	uint8_t ev[BT_PERI_EVT_MAX] = {0};
	unsigned got = 0;
	unsigned wakes = 0;

	/* Drain what the ROM left, not just the first event: a single leftover
	 * event would otherwise be consumed by the next VS command and the real
	 * reply would stall phase C until its 8 tries are gone. */
	unsigned n = 0;
	while (n < 8u) {
		/* Only the first read may use the caller's full window: passing
		 * window_ms to every iteration turned a 1,000 ms drain into eight
		 * seconds and would have eaten a 30 s trial on its own. Later
		 * events are already queued, so a short settle is enough. */
		unsigned wait = (n == 0u) ? window_ms : 30u;
		if (bt_peri_cc_read(wait, ev, sizeof(ev), &got, &wakes, what, true) != 0) {
			break;
		}
		n++;
		printf("PANDORA BT: %s: bulk answer %u event %02x %02x len %u\n",
		    what, n, ev[0], got > 1u ? ev[1] : 0u, got > 2u ? ev[2] : 0u);
		bt_dump_wide("PERI bulk answer", ev, got);
	}
	if (n == 0u) {
		printf("PANDORA BT: %s: no bulk answer in %u ms (%u wake(s))\n",
		    what, window_ms, wakes);
	} else {
		printf("PANDORA BT: %s: %u bulk answer(s) drained\n", what, n);
	}
	pandora_log_sync();
}

/* Level 20 orchestrator: after the level-19 download chain passes, reset
 * the PERI, then replay the Android trace's three map phases in order. */
static int
bt_peri_level20(void)
{
	bt_peri_record_state_reset();
	int err;

	printf("PANDORA BT: level 20: TME-L map A %u B (TLV) + B %u B + C %u B (HCI 0xfc00) (" BT_PERI_VER ")\n",
	    (unsigned)sizeof(pandora_peri_tmel_elf),
	    (unsigned)sizeof(pandora_peri_tmel_mbn),
	    (unsigned)sizeof(pandora_peri_tmel_nvm));
	pandora_log_sync();
	/* Level 20.19: GetVer(00) and ActivateSS now happen in the level-19 chain
	 * (trace order), so the TME-L phase starts with the same three frames
	 * Android sends at 9.929180-9.930829: reset (31 00 f1 ff 01 03), the
	 * fd wake, arbitrate v3, GetVer(03). No second ActivateSS. */
	err = bt_peri_reset();
	if (err) {
		return err;
	}
	err = bt_peri_arbitrate_v3();
	if (err) {
		return err;
	}
	err = bt_peri_version_v3();
	if (err) {
		return err;
	}
	/* Phase A (trace 9.949244-10.145364): the 68,952-byte map ELF as 284
	 * sub-op 06 03 TLV frames at wire speed - the trace's 196 ms for 71,284
	 * bytes is exactly the 4 Mbaud wire time, so the old 4 ms/segment pacing
	 * was a guess that cost 0.94 s of silence the ROM never asked for.
	 * Level 20.62: the final 243-byte segment is now gated on its TLV ACK.
	 * Android's captured map carried no 34-prefixed RX, but our ROM is not
	 * Android's: the v2055-A boot put A's tail at 0.501 s and then lost 0x19
	 * and GetVer altogether. Ask map A first, before interpreting B. */
	err = bt_peri_tlv_stage(pandora_peri_tmel_elf,
	    sizeof(pandora_peri_tmel_elf), "PERI TME-L map A", 0x03,
	    BT_PERI_ASEG_LAST_ACK_MS);
	if (err) {
		printf("PANDORA BT: level 20 phase A failed (error %d)\n", err);
		pandora_log_sync();
		bt_peri_raw_dump(2000u, "PERI TME-L map A failure raw");
		return err;
	}
	/* Measured from the trace: phase A's last frame to the 0x19 command is
	 * 54.1 ms, and phase A produces no ROM traffic, so 60 ms covers a wake
	 * request without holding the next command back by the old 150 ms. */
	/* Level 20.53: drain map A to silence instead of a fixed 60 ms.
	 *
	 * Once map A is paced (20.51), its bulk answer arrives later than the 60 ms
	 * window allowed: the v2050 log shows "map A: no bulk answer in 60 ms" and then
	 * "map B open: no sub 19 CC within 500 ms (7965 byte(s) dropped)" - those 7,965
	 * bytes are map A's late answer arriving inside the next command's window and
	 * burying it. Pacing fixed the ROM dump but moved the answer past the drain.
	 *
	 * Silence is the right criterion here for the same reason it was right after
	 * phase B: the gap is what tells us the stage is over, not a constant. */
	(void)bt_peri_drain_silence(4u, 500u, "PERI TME-L map A tail");
	/* Phase B (trace 10.199460 start command, then 1374 frames to 11.189057):
	 * the 333,868-byte gngbtfw20.mbn as HCI 0xfc00/subcmd 0x1e frames of 243
	 * bytes (last 229). Wire speed: Android's stage spans 0.99 s for 342 KB,
	 * i.e. no artificial pacing - the UART itself is the limiter. */
	/* Level 20.60 (v2054): the 0x19 open is the only gate between map A's
	 * tail and 333,868 bytes of B frames. v2053 gave it a single 500 ms window,
	 * logged "no sub 19 CC within 500 ms (7911 byte(s) dropped)" and then sent
	 * all 1,374 B frames anyway - into a ROM that had not answered: 0 Command
	 * Complete, last sub 00. Give the open 1500 ms and one explicit retry; if
	 * both windows close, withhold the B frames so a failed open is the logged
	 * cause instead of a 334 KB stage whose silence has to be interpreted. */
	err = bt_peri_vs_cmd(0x19u, 1500u, "PERI TME-L map B open");
	if (err) {
		printf("PANDORA BT: level 20 phase B open retry after 1500 ms (error %d)\n", err);
		pandora_log_sync();
		err = bt_peri_vs_cmd(0x19u, 1500u, "PERI TME-L map B open retry");
	}
	if (err) {
		printf("PANDORA BT: level 20 phase B open command unanswered after 2 x 1500 ms (error %d); withholding %u B frame(s)\n",
		    err, (unsigned)sizeof(pandora_peri_tmel_mbn));
		pandora_log_sync();
		bt_peri_b_open_liveness();
		bt_peri_vendor_dcdf_dump(2000u, "PERI TME-L map B open failure raw");
		return err;
	}
	err = bt_peri_hci_stage(pandora_peri_tmel_mbn,
	    sizeof(pandora_peri_tmel_mbn), "PERI TME-L map B", false);
	if (err) {
		printf("PANDORA BT: level 20 phase B failed (error %d)\n", err);
		pandora_log_sync();
		bt_peri_raw_dump(2000u, "PERI TME-L map B failure raw");
		return err;
	}
	/* Measured: phase B's last frame is answered at t=11.209250, 100 us before
	 * the 0x23 command itself (20.3 ms after the frame). The old 1000 ms window
	 * delayed the next command by ~980 ms for no reason; 40 ms still catches
	 * that trailing Command Complete. */
	/* Drain to silence before asking for the board id: upstream qbt_geni uses
	 * exactly this criterion, and the fixed windows tried earlier are why the
	 * 0x23 answer kept being buried in phase B's residual stream. */
	(void)bt_peri_drain_silence(4u, 200u, "PERI TME-L map B tail");
	/* Level 20.52: ask about liveness BEFORE the baud probe.
	 *
	 * The probe reconfigures the SE six times and discards whatever arrives
	 * during 720 ms. Running it first therefore contaminates the very verdict
	 * the liveness check is supposed to produce: "0x19 silent" would be
	 * indistinguishable from "0x19 answered but the probe ate it". Order matters
	 * more than the 0.7 s saved by doing otherwise. */

	/* Level 20.48: probe liveness before asking for the board id.
	 *
	 * Two boots in a row (19:5x and 20:52) measured the same thing after phase B:
	 * 165,005 bytes of unstructed RX (drain head 5b 59 1d ee ...), 7,715 more bytes
	 * inside the 0x23 window, six ROM diagnostic dumps and no BID answer. CTS reads
	 * idle low on this board, so flow control is not an option and pacing or a
	 * re-sync is. Before redesigning phase B, settle what state the ROM is in:
	 * ask something it has already answered today (0x19 at 0.44 s). A reply means
	 * the ROM lives and only the BID path is broken; silence means phase B knocked
	 * it over and the fix belongs in how phase B transmits. */
	{
		uint8_t lev[BT_PERI_EVT_MAX];
		unsigned lgot = 0;
		int lerr = bt_peri_vs_cmd(0x19u, 400u, "PERI post-B liveness probe (0x19)");

		(void)lev; (void)lgot;
		printf("PANDORA BT: post-B liveness: 0x19 %s (error %d)\n",
		    lerr == 0 ? "answered" : "silent", lerr);
		pandora_log_sync();
	}
	/* Level 20.58: the baud scan used to sit here, between the liveness probe and
	 * the 0x23 request. It reconfigures the SE six times, so putting a diagnostic
	 * directly in front of a command we need answered is backwards. It now runs
	 * after the phase C attempt, where it cannot disturb a command/answer pair. */
	/* Phase C (trace 11.209352 0x23, then 57 frames to 11.380534): the nv
	 * stage carries gngbtnv20.bin behind a 4-byte 04 22 4c 00 header. This
	 * is the only stage the ROM answers frame by frame, so it runs with the
	 * per-frame Command Complete check. */
	err = bt_peri_vs_cmd(0x23u, 500u, "PERI TME-L map C open");
	if (err) {
		printf("PANDORA BT: level 20 phase C open command unanswered (error %d); continuing\n", err);
		pandora_log_sync();
	}
	{
		/* 04 22 4c 00 + the nv bytes, exactly the stream the trace carries
		 * for this stage (13,836 B -> 57 frames, last 228 B). */
		static uint8_t nv_stage[4u + sizeof(pandora_peri_tmel_nvm)];
		nv_stage[0] = 0x04;
		nv_stage[1] = 0x22;
		nv_stage[2] = 0x4c;
		nv_stage[3] = 0x00;
		memcpy(&nv_stage[4], pandora_peri_tmel_nvm, sizeof(pandora_peri_tmel_nvm));
		err = bt_peri_hci_stage(nv_stage, 4u + sizeof(pandora_peri_tmel_nvm),
		    "PERI TME-L map C", true);
		if (err) {
			printf("PANDORA BT: level 20 phase C failed (error %d)\n", err);
			pandora_log_sync();
			bt_peri_raw_dump(2000u, "PERI TME-L map C failure raw");
			return err;
		}
	}
	/* Measured: the 0x20 close command follows phase C's last frame by 380.9 ms
	 * in the trace, so 400 ms keeps our cadence where Android's is instead of
	 * 1000 ms. */
	bt_peri_bulk_drain(400u, "PERI TME-L map C");
	/* Phase D (trace 11.761406): the closing 0x20, answered with the 117-byte
	 * build-info event whose payload carries "oBTFW.GANGES.". Android reaches
	 * a live HCI state right after it. */
	bt_peri_baud_probe();
	err = bt_peri_vs_cmd(0x20u, 2000u, "PERI TME-L map close");
	if (err) {
		printf("PANDORA BT: level 20 close command unanswered (error %d)\n", err);
		pandora_log_sync();
	}
	/* Verdict: the same two observation frames the HAL sends in TmelSocInit,
	 * then a read-only window for the Patch Ntf. */
	(void)bt_peri_version_v3();
	(void)bt_peri_tme_state_probe("PERI TME-L post-map");
	bt_peri_tme_verdict_watch(3000u, "PERI TME-L post-map");
	printf("PANDORA BT: level 20 TME-L done; license phase skipped (no cnss_softsku_peach.pfm on this device - HAL does the same)\n");
	pandora_log_sync();
	return 0;
}

/* Level 19 orchestrator: the HAL download chain at the proven 4 Mbps link.
 * Arbitrate -> ram patch (142 segments, last-segment ACK only) -> board
 * id -> NVM (4 segments) -> build info gate. No reset, no ActivateSS,
 * no further state change (level 20). */
static int
bt_peri_download(void)
{
	bt_peri_record_state_reset();
	uint16_t bid = 0xffff;
	int err;

	printf("PANDORA BT: level 19 download: ram patch %u B + NVM %u B, 243-byte segments, last-segment ACK at 4 Mbps\n",
	    (unsigned)sizeof(pandora_peri_fw_mbn), (unsigned)sizeof(pandora_peri_nvm_bin));
	pandora_log_sync();
	/* PatchConfigReq skipped exactly like the HAL's no_value property
	 * path: that path sets the per-segment skip mode (SKIP_EVT_VSE_CC)
	 * and skips the config command; both behaviors are replicated by
	 * the segment loop below (non-last segments do not wait). */
	printf("PANDORA BT: PatchConfigReq skipped (HAL no_value attribute path: non-last segments skip the ACK wait)\n");
	pandora_log_sync();
	/* Level 20.19: the trace sends ActivateSS (31 00 f1 ff 02 02 0f) at
	 * 9.773776, right after GetVer(00) and BEFORE Arbitrate + the ram patch.
	 * 20.15-20.18 sent it after the patch (inside the level-20 phase); the
	 * 20.18 device run then answered the (Android-proven) TLV end frame with
	 * the ROM's diagnostic dump instead of the 12-byte ACK + sub-09 build
	 * info push. The only known state difference at TLV end time was that
	 * ActivateSS had never been sent, so replay the trace order here. */
	/* Only level 20 replays the trace's ActivateSS position. A plain level-19
	 * run must keep the exact wire sequence it was accepted with, so these two
	 * frames stay out of that path. */
	if (bt_level >= 20) {
		(void)bt_peri_getver_peri();
		(void)bt_peri_activate_ss();
	}
	err = bt_peri_arbitrate();
	if (err) {
		return err;
	}
	/* Level 20.50: pace the ram patch the same way the NVM is paced.
	 *
	 * This driver already inserts BT_PERI_NVM_PACE_US between NVM segments - the
	 * author knew full speed is risky - yet the ram patch went out at pace 0u.
	 * That patch is the 1,374-frame bulk write after which two boots measured
	 * 165 KB of unstructured RX, six ROM diagnostic dumps and a board-id request
	 * that never got an answer. 1,374 x 1.5 ms costs 2.06 s; the level budget
	 * moves from 23.18 s to 25.2 s and the image timer is 30 s, so it fits.
	 *
	 * CTS is not an option here: this board reads IOS 0x1, so CTS idles low and
	 * hardware flow control cannot back-pressure us. The gap between segments is
	 * the only throttle available. */
	err = bt_peri_tlv_download(pandora_peri_fw_mbn, sizeof(pandora_peri_fw_mbn),
	    "PERI ram patch", BT_PERI_NVM_PACE_US, 1000u);
	if (err) {
		return err;
	}
	err = bt_peri_board_id_download(&bid);
	if (err) {
		return err;
	}
	if (bid && bid != 0xffffu) {
		printf("PANDORA BT: board id %04x != 0000: HAL would load a .b%04x NVM variant; continuing with the embedded default variant as evidence only\n",
		    bid, bid);
		pandora_log_sync();
	}
	err = bt_peri_tlv_download(pandora_peri_nvm_bin, sizeof(pandora_peri_nvm_bin),
	    "PERI NVM", BT_PERI_NVM_PACE_US, BT_PERI_NVM_LAST_ACK_MS);
	if (err) {
		return err;
	}
	/* Level 20.20: do NOT send the TLV end here. Both device runs that sent it
	 * (20.18 and 20.19) got the ROM's diagnostic dump instead of the 12-byte
	 * ACK + sub-09 build info push, even with ActivateSS already sent before
	 * the patch; build info then read 0 bytes and level 19 failed. Keep the
	 * function for the deferred (b) route, but leave the proven 20.17b chain:
	 * NVM -> build info VSC. */
	err = bt_peri_build_info();
	if (err) {
		printf("PANDORA BT: level 19 download %s (error %d)\n",
		    err ? "FAIL" : "PASS", err);
		pandora_log_sync();
		return err;
	}
	printf("PANDORA BT: level 19 download PASS (error 0); no reset, no ActivateSS, link stays at 4 Mbps\n");
	pandora_log_sync();
	return 0;
}

static void
bt_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	printf("PANDORA BT: thread start level=%d\n", bt_level);
	pandora_log_sync();
	if (bt_map_all()) {
		printf("PANDORA BT: map_all FAILED\n");
		pandora_log_sync();
		goto out;
	}
	printf("PANDORA BT: mapped vote=%#llx rcg=%#llx halt=%#llx se=%#llx sw=%#llx uart=%#llx\n",
	    (unsigned long long)bt_wins[BT_W_VOTE].va, (unsigned long long)bt_wins[BT_W_RCG].va,
	    (unsigned long long)bt_wins[BT_W_HALT].va, (unsigned long long)bt_wins[BT_W_SE].va,
	    (unsigned long long)bt_wins[BT_W_SWCTRL].va, (unsigned long long)bt_wins[BT_W_UART].va);
	pandora_log_sync();
	if (bt_level == 7) {
		/* No BT rail votes, reset pulse, or TLMM programming in this mode.
		 * The QUP clocks and UART configuration are still changed. */
		if (bt_clocks()) {
			goto out;
		}
		bt_loopback();
		bt_report();
		goto out;
	}
	if (bt_level >= 2) {
		if (bt_power()) {
			bt_report();
			goto out;
		}
		if (bt_rf_clk()) {
			goto out;
		}
		if (bt_level < 3 || bt_level == 6 || bt_level >= 8) {
			/* level 6 also needs the SPMI windows mapped for its retries. */
			if (bt_en_pulse()) {
				goto out;
			}
		} else {
			/* Preserve the inherited pad configuration. Its output level and
			 * controller readiness have not been established by MODE alone. */
			printf("PANDORA BT: level 3 keeps the iBoot BT_RESET level\n");
			pandora_log_sync();
		}
		/* CTS in, RTS out LOW (the asserted "ready to receive" level Android
		 * shows), TX out high, RX in; the UART mux is function 1. */
		bt_pin(24, 1, 0, 2, -1);
		bt_pin(25, 1, 1, 2, 0);
		bt_pin(26, 1, 3, 2, 1);
		bt_pin(27, 1, 0, 2, -1);
		printf("PANDORA BT: RX pin level before the UART %#x (1 = WCN TX idle high)\n",
		    bt_rd(BT_W_UART, 3 * 0x1000u + 0x4) & BT_PIN_INPUT);
		pandora_log_sync();
		if (bt_level == 4) {
			/* Isolated historical wait experiment; cold retries must not
			 * silently inherit its 60-second delay. */
			unsigned waited = 0;
			uint32_t lvl = 0;
			for (unsigned i = 0; i < 600; i++) {
				lvl = bt_rd(BT_W_UART, 3 * 0x1000u + 0x4) & BT_PIN_INPUT;
				if (lvl) {
					break;
				}
				bt_sleep(100 * 1000);
				waited += 100;
			}
			printf("PANDORA BT: level 4 waited %u ms for the chip, RX %#x\n", waited, lvl);
			pandora_log_sync();
		}
		if (bt_clocks()) {
			bt_report();
			goto out;
		}
		if (bt_level >= 8) {
			int err = bt_uart_init(115200, false);
			if (!err) {
				bt_uart_dump();
				err = bt_peri_probe();
				if (!err && bt_level >= 16) {
					/* Single board-id inquiry right after the successful
				 * version exchange; silence is evidence, not a retry. */
					err = bt_peri_board_id();
				}
				if (!err && bt_level >= 17) {
					/* 4 Mbps negotiation after the read-only probes;
					 * ends stopped at 4 Mbps for this one-shot probe. */
					err = bt_peri_baud_switch();
				}
				if (!err && bt_level >= 19) {
					/* Level 19: PERI firmware download at the proven
					 * 4 Mbps link; the HAL's own gates are the success
					 * criteria (per-segment ACK status 0, the level16
					 * board-id reply, the post-download build info).
					 * Level 20 continues with PeriReset + TME-L. */
					err = bt_peri_download();
					if (!err && bt_level >= 20) {
						err = bt_peri_level20();
						if (!err && bt_hci_on) {
							err = bt_hci_probe();
						}
					}
				}
				bt_uart_dump();
			}
			int stop_err = bt_uart_stop();
			printf("PANDORA BT: PERI probe ended (error %d, UART stop %d)\n", err, stop_err);
			bt_report();
			goto out;
		}
		for (unsigned attempt = 1; attempt <= 3; attempt++) {
			if (bt_uart_init(bt_level == 5 ? 4000000 : 115200, false) == 0) {
				bt_uart_dump();
				if (bt_try_hci_reset()) {
					printf("PANDORA BT: controller answered on attempt %u\n", attempt);
					pandora_log_sync();
					break;
				}
			}
			if (bt_level < 6 || attempt == 3) {
				break;
			}
			/* hci_qca retries qca_power_on after a failed setup: drop the
			 * enable pad, wait, then bring it back up before retrying. */
			printf("PANDORA BT: attempt %u failed (RX %#x): power cycling\n", attempt,
			    bt_rd(BT_W_UART, 3 * 0x1000u + 0x4) & BT_PIN_INPUT);
			pandora_log_sync();
			if (bt_spmi_gpio(bt_bus0, bt_bus1, BT_SPMI_GPIO_PPID, 0x00, 1, "retry BT_RESET low")) {
				goto out;
			}
			bt_sleep(100 * 1000);
			if (bt_spmi_gpio(bt_bus0, bt_bus1, BT_SPMI_GPIO_PPID, 0x01, 1, "retry BT_RESET high")) {
				goto out;
			}
			bt_sleep(150 * 1000);
		}
	} else {
		bt_pmic_report();
		printf("PANDORA BT: about to read RCG\n");
		bt_rate = bt_rcg_rate();
	}
	printf("PANDORA BT: about to report\n");
	pandora_log_sync();
	bt_report();
out:
	pandora_log_sync();
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
pandora_bt_init(void)
{
	(void)PE_parse_boot_argn("pandora_bt", &bt_level, sizeof(bt_level));
	(void)PE_parse_boot_argn("pandora_bt_hci", &bt_hci_on, sizeof(bt_hci_on));
	if (!bt_level) {
		return;
	}
	if (bt_level < 1 || bt_level > 20) {
		printf("PANDORA BT: unsupported pandora_bt=%d (expected 1..20)\n", bt_level);
		return;
	}
	thread_t thread;
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* PANDORA */






