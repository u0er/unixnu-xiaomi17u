/*
 * PANDORA USB. pandora_usb=2 (with qcom-usb-debug=1): the console log as a USB serial port (CDC
 * ACM; Windows binds usbser, a COM port) through QcomXnuUsbDebug (bsd/dev/qcomusb, from
 * nabu-usb-cdc's module, profile soc/Sm8850.h). The bootloader hands the controller over clocked,
 * in device role and halted (usb1), which is the state the module takes over without bringing
 * anything up. A thread bound to the boot CPU (the module serves the hardware from there only)
 * starts the module, then every PU_PERIOD_MS hands it the console ring's new bytes
 * (sweet_log_copy, from the start of the ring, so the boot is included) and polls the
 * controller, which completes enumeration and moves data. Bytes the module cannot take yet are
 * offered again; a reader that falls a whole ring behind skips ahead (sweet_log_copy). Before any
 * reset the rest goes out from the resetting CPU (pandora_usb_final).
 * pandora_usb=1, read only: the state the bootloader leaves the primary USB controller in when
 * it hands over, which decides what the serial console has to bring up itself.
 * pandora_usb=3 adds the cold bring-up the hand-over path lacks -- the reset pulse, the five
 * clocks, GUCTL1[10] (snps,resume-hs-terminations) and the device role's VBUS override, i.e.
 * what dwc3_qcom_probe, dwc3_core_init and dwc3_qcom_vbus_override_enable bring on for SM8850
 * -- before the serial console. Every step that fails only logs and falls back to the
 * hand-over state; the module is still let in.
 * - GCC (gcc-kaanapali.c): the five clocks of the live DT's ssusb@a600000 (core = usb30_prim_master
 *   0x39018, iface = cfg_noc_usb3_prim_axi 0x39090, bus_aggr = aggre_usb3_prim_axi 0x39094, utmi =
 *   usb30_prim_mock_utmi 0x3902c, sleep = usb30_prim_sleep 0x39028; CLK_OFF bit 31, enable bit 0),
 *   the controller's reset (BCR 0x39000) and power domain (GDSCR 0x39004, PWR_ON bit 31;
 *   CFG_GDSCR 0x39008).
 * - Only with the core and iface clocks running and the power domain on: the DWC3 (0xa600000)
 *   identity, global, device and event-buffer registers, twice 100 ms apart (an event count or
 *   state that moves means someone still runs it), and the Qualcomm QSCRATCH registers.
 * The PHY (eUSB2, 0x88e3000) is not read: its clocks are not ours to check here. The apps SMMU's
 * entry for the USB stream (0x40) is already known from the audio survey: group 3 -> bank 3,
 * translation off (spk6), so the controller's DMA sees physical addresses.
 */
#if defined(PANDORA)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <kern/cpu_number.h>
#include <kern/processor.h>
#include "qcomusb/include/QcomXnuUsbDebug.h"

extern kern_return_t thread_terminate(thread_t);
extern uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
extern uint32_t sweet_log_copy_any(uint64_t *pos, char *out, uint32_t max);   /* 0258: unfinished bytes too */
/* osfmk's, not in the headers BSD code sees (kern/processor.h, kern/sched_prim.h); master_processor
 * itself is a per-CPU macro there */
extern processor_t cpu_to_processor(int cpu);
extern processor_t thread_bind(processor_t processor);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
void pandora_usb_init(void);

#define PU_GCC_PA     0x00139000u      /* GCC 0x100000 + the USB30_PRIM block */
#define PU_DWC3_PA    0x0a60c000u      /* DWC3 global and device registers (0xc000-0xcfff) */
#define PU_QSCR_PA    0x0a6f8000u      /* QSCRATCH at 0xf8800 */
#define PU_CLK_OFF    (1u << 31)
#define PU_PWR_ON     (1u << 31)

/* Cold bring-up (pandora_usb=3). BCR/GDSCR bits are the GCC ones the read-only probe already
 * names; GUCTL1 is DWC3 0xc11c seen from the 0xc000 the mapping starts at; QSCRATCH sits at
 * map + 0x800, as the probe's 0x808/0x810/0x830 reads show. */
#define PU_GCC_BCR      0x000u          /* BCR, USB3_PRIM block reset: bit 0 */
#define PU_BCR_RESET    (1u << 0)
#define PU_CLK_EN       (1u << 0)       /* CBCR branch enable; PU_CLK_OFF is the halt status */
#define PU_GUCTL1       0x11Cu          /* DWC3 GUCTL1 */
#define PU_GUCTL1_RESUME_OPMODE_HS_HOST (1u << 10)  /* snps,resume-hs-terminations */
#define PU_QSCR_HS_PHY_CTRL 0x810u      /* QSCRATCH HS_PHY_CTRL */
#define PU_QSCR_SS_PHY_CTRL 0x830u      /* QSCRATCH SS_PHY_CTRL */
#define PU_HS_UTMI_OTG_VBUS_VALID (1u << 20)  /* device role: VBUS valid */
#define PU_HS_SW_SESSVLD_SEL      (1u << 28)  /* device role: session valid select */
#define PU_SS_LANE0_PWR_PRESENT   (1u << 24)  /* device role: lane 0 power present */

static const struct {
	uint32_t off;
	const char *name;
} pu_clk[5] = {{0x018, "core"}, {0x090, "iface"}, {0x094, "aggr"}, {0x02c, "utmi"}, {0x028, "sleep"}};

static uint32_t
pu_rd(vm_offset_t base, uint32_t off)
{
	const uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
pu_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dmb oshst" ::: "memory");
}

/* a) Reset pulse, dwc3_qcom_probe's reset array: assert, usleep_range(10, 1000), release, then
 * wait up to 10 ms for the block to leave reset. The bit is left released on every path. */
static bool
pu_reset_pulse(vm_offset_t g)
{
	const uint32_t bcr = pu_rd(g, PU_GCC_BCR);
	unsigned n;
	pu_wr(g, PU_GCC_BCR, bcr | PU_BCR_RESET);
	delay(10);
	pu_wr(g, PU_GCC_BCR, bcr & ~PU_BCR_RESET);
	for (n = 0; n < 1000; n++) {
		if (!(pu_rd(g, PU_GCC_BCR) & PU_BCR_RESET)) {
			printf("PANDORA USB: BCR reset pulse: released after %u us (BCR %08x -> %08x)\n",
			    n * 10, bcr, pu_rd(g, PU_GCC_BCR));
			return true;
		}
		delay(10);
	}
	printf("PANDORA USB: BCR reset pulse: bit stays asserted (%08x); clocks left untouched\n",
	    pu_rd(g, PU_GCC_BCR));
	return false;
}

/* b) Clock enable, clk_bulk_prepare_enable's five branches (the same table the probe reads).
 * A branch that will not come on is logged and makes the bring-up incomplete; no panic. */
static bool
pu_clocks_on(vm_offset_t g)
{
	bool ok = true;
	bool on;
	unsigned i, n;
	uint32_t before, after;
	for (i = 0; i < 5; i++) {
		before = pu_rd(g, pu_clk[i].off);
		if (!(before & PU_CLK_OFF)) {
			continue;
		}
		pu_wr(g, pu_clk[i].off, before | PU_CLK_EN);
		on = false;
		for (n = 0; n < 1000; n++) {
			if (!(pu_rd(g, pu_clk[i].off) & PU_CLK_OFF)) {
				on = true;
				break;
			}
			delay(10);
		}
		after = pu_rd(g, pu_clk[i].off);
		if (!on) {
			printf("PANDORA USB: clock %s stays off (CBCR %08x -> %08x); bring-up incomplete\n",
			    pu_clk[i].name, before, after);
			ok = false;
		} else {
			printf("PANDORA USB: clock %s on (CBCR %08x -> %08x)\n", pu_clk[i].name, before, after);
		}
	}
	return ok;
}

/* d) GUCTL1[10], snps,resume-hs-terminations (needed once the port resumes in host mode; the
 * M31 eUSB2 does not do it for us). RMW with pu_rd/pu_wr's dmb oshld/oshst as the barriers;
 * the read-back is the proof. Puts the old value back if the bit does not stick. */
static bool
pu_resume_hs_terminations(vm_offset_t d)
{
	const uint32_t before = pu_rd(d, PU_GUCTL1);
	const uint32_t want = before | PU_GUCTL1_RESUME_OPMODE_HS_HOST;
	uint32_t after;
	if (want == before) {
		printf("PANDORA USB: GUCTL1 %08x already has RESUME_OPMODE_HS_HOST (bit 10)\n", before);
		return true;
	}
	pu_wr(d, PU_GUCTL1, want);
	after = pu_rd(d, PU_GUCTL1);
	if (after & PU_GUCTL1_RESUME_OPMODE_HS_HOST) {
		printf("PANDORA USB: GUCTL1 %08x -> %08x (bit 10 RESUME_OPMODE_HS_HOST)\n", before, after);
		return true;
	}
	pu_wr(d, PU_GUCTL1, before);
	printf("PANDORA USB: GUCTL1 bit 10 did not stick (%08x -> %08x); wrote %08x back\n",
	    before, after, before);
	return false;
}

struct pu_vbus_state {
	uint32_t hs, ss;
	bool valid;
};

/* c) VBUS override, device role, dwc3_qcom_vbus_override_enable's QSCRATCH writes with the
 * values the survey lists: HS UTMI_OTG_VBUS_VALID|SW_SESSVLD_SEL, SS LANE0_PWR_PRESENT. The
 * values found are kept so a failure can put them back. */
static bool
pu_vbus_override(vm_offset_t q, struct pu_vbus_state *saved)
{
	const uint32_t hs = pu_rd(q, PU_QSCR_HS_PHY_CTRL);
	const uint32_t ss = pu_rd(q, PU_QSCR_SS_PHY_CTRL);
	uint32_t hs_new, ss_new, hs_after, ss_after;
	saved->hs = hs;
	saved->ss = ss;
	saved->valid = true;
	hs_new = hs | PU_HS_UTMI_OTG_VBUS_VALID | PU_HS_SW_SESSVLD_SEL;
	ss_new = ss | PU_SS_LANE0_PWR_PRESENT;
	pu_wr(q, PU_QSCR_HS_PHY_CTRL, hs_new);
	pu_wr(q, PU_QSCR_SS_PHY_CTRL, ss_new);
	hs_after = pu_rd(q, PU_QSCR_HS_PHY_CTRL);
	ss_after = pu_rd(q, PU_QSCR_SS_PHY_CTRL);
	printf("PANDORA USB: VBUS override device role: HS_PHY_CTRL %08x -> %08x, "
	    "SS_PHY_CTRL %08x -> %08x\n", hs, hs_after, ss, ss_after);
	if ((hs_after & (PU_HS_UTMI_OTG_VBUS_VALID | PU_HS_SW_SESSVLD_SEL)) !=
	    (PU_HS_UTMI_OTG_VBUS_VALID | PU_HS_SW_SESSVLD_SEL) ||
	    !(ss_after & PU_SS_LANE0_PWR_PRESENT)) {
		printf("PANDORA USB: VBUS override did not stick\n");
		return false;
	}
	return true;
}

static void
pu_vbus_restore(vm_offset_t q, const struct pu_vbus_state *saved)
{
	if (!saved->valid) {
		return;
	}
	pu_wr(q, PU_QSCR_HS_PHY_CTRL, saved->hs);
	pu_wr(q, PU_QSCR_SS_PHY_CTRL, saved->ss);
	printf("PANDORA USB: VBUS override rolled back: HS_PHY_CTRL %08x, SS_PHY_CTRL %08x\n",
	    saved->hs, saved->ss);
}

/*
 * Cold bring-up, opt-in with pandora_usb=3: reset pulse -> clocks -> power domain -> GUCTL1
 * -> device-role VBUS override. Every failure is a log line and a return; the module still
 * gets the controller as found, and nothing panics.
 */
static bool
pu_bringup(void)
{
	vm_offset_t g, d, q;
	uint32_t bcr, gdscr;
	bool ok, done;
	struct pu_vbus_state saved;
	g = ml_io_map_unmappable(PU_GCC_PA, 0x1000, VM_WIMG_IO);
	if (!g) {
		printf("PANDORA USB: bring-up: GCC not mapped\n");
		return false;
	}
	/* 0554: the hand-over state can already be live (clocks on, reset released).
	 * Pulsing BCR then would reset a controller that sweet_usb has already
	 * initialised (0.180 s) and nothing re-initialises it afterwards.  Only
	 * reset when the controller is actually held or unclocked. */
	bcr = pu_rd(g, 0x000);
	gdscr = pu_rd(g, 0x004);
	bool running = !(bcr & PU_BCR_RESET) && (gdscr & PU_PWR_ON);
	for (unsigned i = 0; i < 5 && running; i++) {
		if (pu_rd(g, pu_clk[i].off) & PU_CLK_OFF) {
			running = false;
		}
	}
	if (running) {
		printf("PANDORA USB: bring-up: controller already on (BCR %08x GDSCR %08x); skipping BCR pulse\n",
		    bcr, gdscr);
		ok = true;
	} else {
		ok = pu_reset_pulse(g);
		if (ok) {
			ok = pu_clocks_on(g);
		}
	}
	bcr = pu_rd(g, 0x000);
	gdscr = pu_rd(g, 0x004);
	printf("PANDORA USB: bring-up: BCR %08x GDSCR %08x CFG_GDSCR %08x\n",
	    bcr, gdscr, pu_rd(g, 0x008));
	ml_io_unmap(g, 0x1000);
	if (!ok) {
		return false;
	}
	if (!(gdscr & PU_PWR_ON)) {
		printf("PANDORA USB: bring-up: power domain still off; controller registers not written\n");
		return false;
	}
	d = ml_io_map_unmappable(PU_DWC3_PA, 0x1000, VM_WIMG_IO);
	q = ml_io_map_unmappable(PU_QSCR_PA, 0x1000, VM_WIMG_IO);
	if (!d || !q) {
		printf("PANDORA USB: bring-up: DWC3 or QSCRATCH not mapped\n");
		if (d) {
			ml_io_unmap(d, 0x1000);
		}
		if (q) {
			ml_io_unmap(q, 0x1000);
		}
		return false;
	}
	done = pu_resume_hs_terminations(d);
	saved.hs = 0;
	saved.ss = 0;
	saved.valid = false;
	/* VBUS override is independent of GUCTL1: upstream writes it regardless of the
	 * resume-termination quirk, and coupling the two makes a single register failure
	 * hide the device-role VBUS setup. */
	if (!pu_vbus_override(q, &saved)) {
		pu_vbus_restore(q, &saved);
		done = false;
	}
	ml_io_unmap(d, 0x1000);
	ml_io_unmap(q, 0x1000);
	if (!done) {
		printf("PANDORA USB: bring-up incomplete; the module gets the controller as found\n");
	}
	return done;
}

static void
pu_dwc3(vm_offset_t d, vm_offset_t q, const char *when)
{
	/* offsets from 0xa600000, minus the 0xc000 the mapping starts at */
	printf("PANDORA USB: DWC3 %s: GSNPSID %08x GCTL %08x GSTS %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x DCFG %08x "
	    "DCTL %08x DEVTEN %08x DSTS %08x DALEPENA %08x GEVNT %08x:%08x size %08x count %08x\n", when,
	    pu_rd(d, 0x120), pu_rd(d, 0x110), pu_rd(d, 0x118), pu_rd(d, 0x200), pu_rd(d, 0x2c0), pu_rd(d, 0x700),
	    pu_rd(d, 0x704), pu_rd(d, 0x708), pu_rd(d, 0x70c), pu_rd(d, 0x720), pu_rd(d, 0x404), pu_rd(d, 0x400),
	    pu_rd(d, 0x408), pu_rd(d, 0x40c));
	printf("PANDORA USB: QSCRATCH %s: GENERAL_CFG %08x HS_PHY_CTRL %08x SS_PHY_CTRL %08x PWR_EVNT_IRQ_STAT %08x\n", when,
	    pu_rd(q, 0x808), pu_rd(q, 0x810), pu_rd(q, 0x830), pu_rd(q, 0x858));
}

static void
pu_probe(void)
{
	vm_offset_t g, d, q;
	uint32_t cbcr[5];
	uint32_t bcr, gdscr, cfg;
	bool on;
	unsigned i;
	g = ml_io_map_unmappable(PU_GCC_PA, 0x1000, VM_WIMG_IO);
	if (!g) {
		printf("PANDORA USB: GCC not mapped\n");
		return;
	}
	for (i = 0; i < 5; i++) {
		cbcr[i] = pu_rd(g, pu_clk[i].off);
	}
	bcr = pu_rd(g, 0x000);
	gdscr = pu_rd(g, 0x004);
	cfg = pu_rd(g, 0x008);
	ml_io_unmap(g, 0x1000);
	printf("PANDORA USB: clocks core %08x iface %08x aggr %08x utmi %08x sleep %08x; BCR %08x GDSCR %08x CFG_GDSCR %08x\n",
	    cbcr[0], cbcr[1], cbcr[2], cbcr[3], cbcr[4], bcr, gdscr, cfg);
	on = !(cbcr[0] & PU_CLK_OFF) && !(cbcr[1] & PU_CLK_OFF) && (gdscr & PU_PWR_ON) && !(bcr & 1u);
	if (!on) {
		printf("PANDORA USB: core or iface clock off, power domain off or reset held: the controller is not read\n");
		return;
	}
	d = ml_io_map_unmappable(PU_DWC3_PA, 0x1000, VM_WIMG_IO);
	q = ml_io_map_unmappable(PU_QSCR_PA, 0x1000, VM_WIMG_IO);
	if (!d || !q) {
		printf("PANDORA USB: DWC3 not mapped\n");
		return;
	}
	pu_dwc3(d, q, "at start");
	delay(100000);
	pu_dwc3(d, q, "100 ms later");
	ml_io_unmap(d, 0x1000);
	ml_io_unmap(q, 0x1000);
}

#define PU_PERIOD_MS 5u
#define PU_CHUNK     4096u

/* Who works on the console ring's bytes: the serial thread during a pass, pandora_usb_final once the
 * reset is coming (the thread then stops). */
#define PU_IDLE   0u
#define PU_THREAD 1u
#define PU_FINAL  2u

static int pu_level;
static int pu_wait;
static uint32_t pu_state, pu_up;
static char pu_chunk[PU_CHUNK];
static uint64_t pu_pos;
static uint32_t pu_held, pu_sent;    /* chunk bytes not yet taken by the module; of them already taken */

static void
pu_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&pu_wait, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
pu_status(const char *when)
{
	struct qcom_usb_debug_status s;
	qcom_usb_debug_get_status(&s);
	printf("PANDORA USB: serial %s: phase %u error %u core %d qcom %u restore %u dma mode %u lease %u at %#llx "
	    "width %u hwparams0 %#x; domain result %u stage %u bank %u slot %u; vbus %u/%#x phy %u/%u; polls %u, "
	    "dropped %llu, io failed %u\n", when, s.phase, s.error, s.core_result, s.qcom_result, s.restore_result,
	    s.dma_mode, s.dma_lease_active, s.dma_pa, s.dma_address_width, s.hwparams0, s.domain_result,
	    s.domain_stage, s.domain_bank, s.domain_slot, s.vbus_owned, s.vbus_saved, s.phy_owned, s.phy_applied,
	    s.poll_calls, s.dropped, s.io_failed);
}

/* The serial console: started and served from the boot CPU. */
static void
pu_serial(void)
{
	(void)thread_bind(cpu_to_processor(master_cpu));
	thread_block(THREAD_CONTINUE_NULL);
	if (cpu_number() != master_cpu) {
		printf("PANDORA USB: serial not started: not on the boot CPU\n");
		return;
	}
	if (pu_level >= 3) {
		printf("PANDORA USB: cold bring-up (pandora_usb=3); state as handed over:\n");
		pu_probe();
		if (pu_bringup()) {
			printf("PANDORA USB: cold bring-up complete; state now:\n");
		} else {
			printf("PANDORA USB: cold bring-up incomplete; state now:\n");
		}
		pu_probe();
	}
	/* the module masks interrupts while it works; its windows are mapped first, here */
	if (!qcom_usb_debug_map()) {
		printf("PANDORA USB: serial not started: register windows not mapped\n");
		return;
	}
	const int up = qcom_usb_debug_init();
	pu_status(up ? "started" : "refused");
	if (!up) {
		return;
	}
	__atomic_store_n(&pu_up, 1u, __ATOMIC_RELEASE);
	for (unsigned n = 1;; n++) {
		uint32_t idle = PU_IDLE;
		if (!__atomic_compare_exchange_n(&pu_state, &idle, PU_THREAD, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			for (;;) {    /* pandora_usb_final took over; the reset follows */
				pu_sleep(1000);
			}
		}
		if (pu_held == pu_sent) {
			pu_held = sweet_log_copy(&pu_pos, pu_chunk, PU_CHUNK);
			pu_sent = 0;
		}
		if (pu_held > pu_sent) {
			pu_sent += (uint32_t)qcom_usb_debug_write(pu_chunk + pu_sent, pu_held - pu_sent);
		}
		qcom_usb_debug_poll();
		__atomic_store_n(&pu_state, PU_IDLE, __ATOMIC_RELEASE);
		if (n == 2000 || n % 60000 == 0) {    /* 10 s after the start, then every 5 min */
			pu_status("running");
		}
		pu_sleep(PU_PERIOD_MS);
	}
}

/*
 * Right before the phone resets (sweet_ufs.c pl_psci_reset: a panic, a restart, pandora_reboot_after),
 * the bytes the serial thread has not handed over yet: usb4 lost the last two lines, written 1 ms before
 * the reset. The thread is stopped once its current pass ends (up to 20 ms; a panic can have stopped it
 * inside one, and then only what the module already holds goes out), the rest of the console ring goes
 * into the module, and the module sends it from this CPU (qcom_usb_debug_final_drain), for at most 2 s:
 * as long as a reset waits when nothing on the PC reads the port. The rest is every byte taken, stored
 * or not (sweet_log_copy_any): a CPU a panic stopped inside sweet_log_put must not hold back the lines
 * after it.
 */
void pandora_usb_final(void);
void
pandora_usb_final(void)
{
	if (!__atomic_load_n(&pu_up, __ATOMIC_ACQUIRE)) {
		return;
	}
	bool owned = false;
	for (unsigned i = 0; i < 200 && !owned; i++) {
		uint32_t idle = PU_IDLE;
		owned = __atomic_compare_exchange_n(&pu_state, &idle, PU_FINAL, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
		if (!owned) {
			delay(100);
		}
	}
	if (owned) {
		for (unsigned k = 0; k < 2048; k++) {    /* 8 MiB at most, twice the ring */
			if (pu_held == pu_sent) {
				pu_held = sweet_log_copy_any(&pu_pos, pu_chunk, PU_CHUNK);
				pu_sent = 0;
				if (!pu_held) {
					break;
				}
			}
			const size_t took = qcom_usb_debug_write(pu_chunk + pu_sent, pu_held - pu_sent);
			if (!took) {
				break;
			}
			pu_sent += (uint32_t)took;
		}
	}
	(void)qcom_usb_debug_final_drain(2000);
}

static void
pu_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	if (pu_level >= 2) {
		pu_serial();
	} else {
		pu_probe();
	}
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
pandora_usb_init(void)
{
	(void)PE_parse_boot_argn("pandora_usb", &pu_level, sizeof(pu_level));
	if (!pu_level) {
		return;
	}
	thread_t thread;
	if (kernel_thread_start(pu_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* PANDORA */
