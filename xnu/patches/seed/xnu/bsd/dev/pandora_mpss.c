/*
 * PANDORA modem (MPSS) bring-up for the X85 on SM8850 (canoe).
 *
 * Boot-arg pandora_mpss=1 brings the modem up on a thread beside the system's start and leaves it
 * up; pandora_mpss_step=N runs steps 1..N and stops, which is how each stage is proven on its own
 * before the next is attempted.
 *
 * The sequence, as drivers/remoteproc/qcom_q6v5_pas.c and drivers/soc/qcom/qcom_aoss.c do it, and
 * as the working ADSP bring-up (bsd/dev/pandora_adsp.c) already does it on this same phone:
 *
 *   1 survey    the shared-memory table: our partition with the modem, its items, whether it ran
 *   2 firmware  image/modem.mdt and image/modem_dtb.mdt out of modemfirmware_<slot>, checked
 *               against the carveout before anything is asked of TrustZone
 *   3 mailbox   the AOP's mailbox, unless an earlier kernel left it open
 *   4 dtb       modem_dtb.mdt (pas 38) into q6_mpss_dtb_region, authenticated and reset
 *   5 header    modem.mdt's metadata (pas 4), and where its image will be
 *   6 image     modem.mdt's segments into mpss_region, written and read back
 *   7 item      our SMP2P item 428 with "master-kernel", the GLINK marks, the doorbells
 *   8 start     the rails up, the AOP told "modem: on", PAS_AUTH_AND_RESET, then its first words
 *   9 queues    the modem's GLINK FIFOs, decoded
 *  10 link      our side of GLINK (version, IPCRTR both ways, our intents), then a thread listens
 *  11 qrtr      QRTR: hello both ways, and the services the modem says it has
 *
 * The modem is the same shape as the ADSP and the SOCCP links this kernel already runs, only its
 * numbers differ: pid 1, SMP2P item 428 out and 435 in, IPCC client 2 with signal 0 for GLINK and 2
 * for SMP2P. Two things are its own: it needs TWO images loaded in order (the DTB one first), and
 * its firmware is 67 MiB and comes off the phone's own modemfirmware partition rather than out of
 * the firmware pack, which is why bsd/dev/pandora_fw.c reads it in place.
 *
 * What this file does NOT do: put a baseband node in the ADT. CommCenter takes a "has baseband"
 * path when one is there and faults in ApplePDPHelperInterface on a null mutex, every few seconds;
 * the data path is the fake ethernet interface of bsd/dev/pandora_cell.c instead.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
/* pmap_find_phys lives in osfmk/arm/pmap/pmap.h on arm, which is not on this file's include path;
 * without a prototype clang treats the call as an implicit declaration, which is an error in CI.
 * The prototype below is copied verbatim from that header. */
extern ppnum_t pmap_find_phys(pmap_t map, addr64_t va);
#include "qcom/QcomSmem.h"
#include "qcom/QcomSmp2p.h"
#include "qcom/QcomGlink.h"
#include "pandora_fw.h"
#include "pandora_part.h"
#include "pandora_pas.h"
#include "pandora_modem.h"
#include "pandora_qrtr.h"
#include "pandora_ipa.h"
#include "pandora_cell.h"

extern kern_return_t thread_terminate(thread_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern int pandora_rpmh_arc(const char *name, uint32_t level);
extern void pandora_scm_call5(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4,
    uint64_t x5, uint64_t *a0, uint64_t *a1);
extern void pandora_scm_call7(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4,
    uint64_t x5, uint64_t x6, uint64_t x7, uint64_t x8, uint64_t *a0, uint64_t *a1);
/* The two-value form the PAS_IS_SUPPORTED probe uses (defined in pandora_adsp.c beside the other
 * wrappers).  Without this declaration CI's clang rejects the call as implicit -- locally it only
 * produced a warning, which is why 0516 built file-by-file and failed in CI. */
extern void pandora_scm_call(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3,
    uint64_t *a0, uint64_t *a1);

/* ---- the phone's own numbers (devicetree: work/device-recon/01-reserved-memory-decoded.txt) ---- */

#define MP_PID            1u
#define MP_ITEM_OUT       428u           /* ours: "master-kernel" (smp2p-modem qcom,smem = <435 428>) */
#define MP_ITEM_IN        435u           /* the modem's: "slave-kernel", bit 0 fatal 1 ready 2 handover */
#define MP_ITEM_GL_DESC   478u
#define MP_ITEM_GL_TX     479u
#define MP_ITEM_GL_RX     480u
#define MP_GL_FIFO        0x4000u
/*
 * The channel that carries QRTR (dt qcom,modem_qrtr: qcom,glink-channels = "IPCRTR", and
 * qcom,intents = <0x800 5 0x2000 3 0x4400 2> -- three sizes, five/three/two of each, the same
 * numbers HakiOS uses for its single channel at hakios.mpss.c:2596). Our number for it is 1, which
 * is what the DSP's OPEN names.
 */
#define MP_GL_CHANNEL     "IPCRTR"
#define MP_GL_OURS         1u
#define MP_GL_INTENT_MAX   64

#define MP_MEM_PA         0x8aa00000ull  /* mpss_region@8aa00000: 0x0e100000 (225 MiB), end 0x98b00000 */
#define MP_MEM_SIZE       0x0e100000ull
#define MP_DTB_PA         0x99500000ull  /* q6_mpss_dtb_region@99500000: 0x80000 */
#define MP_DTB_SIZE       0x80000ull
/*
 * The two PAS ids.  canoe's device tree names qcom,pas-id for every other processor but NOT for
 * the modem, so these were decoded from canoe_mpss_resource; the 2026-11-21 probe reports what
 * TrustZone accepts for each candidate.  Both are boot arguments, so the accepted value can be
 * used without rebuilding the kernel: pandora_mpss_pas= (main image), pandora_mpss_pas_dtb= (DTB).
 */
#define MP_PAS            4u             /* canoe_mpss_resource, decoded from qcom_q6v5_pas.ko */
#define MP_PAS_DTB        0x26u          /* 38 */
#define MP_PAS_CONTROL    13u            /* the ADSP's zap id: known-good for INIT_IMAGE */
#define MP_PAS_ADSP1      36u            /* the ADSP's second id, also accepted in every boot so far */
static unsigned mp_pas = MP_PAS, mp_pas_dtb = MP_PAS_DTB;
#define MP_IPA_FW_PA      0x99580000ull  /* ipa_fw_region@99580000: 0x10000 */
#define MP_IPA_FW_SIZE    0x10000ull
#define MP_IPA_GSI_PA     0x99590000ull  /* ipa_gsi_region@99590000: 0xa000 -- what the IPA driver picks */
#define MP_IPA_GSI_SIZE   0xa000ull
#define MP_PAS_IPA        15u

#define MP_QMP_PA         0x0c300000u    /* power-controller@c300000 (qcom,aoss-qmp) */
#define MP_QMP_SIZE       0x400u
#define MP_IPCC_PA        0x01106000u    /* qcom,ipcc@1106000 */
#define MP_IPCC_SIZE      0x1000u
#define MP_SMEM_PA        0x81d00000u    /* smem_region@81d00000 */
#define MP_SMEM_SIZE      0x00200000u
/*
 * The TCSR hardware mutex that SMEM allocation takes.
 *
 * 0x01f43000 is HakiOS's constant (hakios.mpss.c:1610) for Redwood, and the porting spec calls it
 * "confirmed for canoe (TCSR at 0x1f40000, hwlock 3)".  That is a coincidence claim, not evidence:
 * canoe's own device tree says the hwlock provider is
 *     hwlock { compatible = "qcom,tcsr-mutex"; syscon = <&syscon@1f40000 0x0 0x1000>; }
 * so a DT-derived lock word would be 0x1f40000 + 4 * id, and the two readings differ.  Rather than
 * pick one without proof, both the base and the lock id are boot arguments and the code prints
 * what it actually uses -- one boot with pandora_mpss_step=7 settles it.
 */
#define MP_MUTEX_PA       0x01f43000u    /* the TCSR hardware mutex SMEM allocation takes */
#define MP_MUTEX_SIZE     0x1000u
#define MP_MUTEX_LOCK     0u             /* the lock word inside the window */

/* SCM encoding for the one query this file makes itself (pandora_pas.c has its own copy, but its
 * macros are not visible here -- using them from this translation unit linked as calls to
 * undefined functions _SCM_FN / _SCM_ARGS). */
#define MP_SCM_FN(svc, cmd)  ((1ULL << 30) | (2ULL << 24) | (((uint64_t)(svc) & 0xff) << 8) | \
                              ((uint64_t)(cmd) & 0xff))
#define MP_SCM_ARGS(n)       ((uint64_t)(n) & 0xf)

#define MP_CLIENT         2u
#define MP_SIG_GLINK      0u
#define MP_SIG_SMP2P      2u

#define MP_SLAVE_FATAL    1u
#define MP_SLAVE_READY    2u
#define MP_SLAVE_HANDOVER 4u

/* IPCC registers (drivers/mailbox/qcom-ipcc.c) */
#define IPCC_SEND         0x0cu
#define IPCC_RECV_ID      0x10u
#define IPCC_RECV_ENABLE  0x14u
#define IPCC_RECV_CLEAR   0x1cu
#define IPCC_NONE         0xffffffffu

/* AOP QMP message memory (drivers/soc/qcom/qcom_aoss.c) */
#define QMP_MAGIC         0x00u
#define QMP_MAGIC_MAIL    0x4d41494cu     /* "MAIL" */
#define QMP_THEIR_LINK    0x0cu
#define QMP_OUR_LINK      0x24u
#define QMP_OUR_BOX_SIZE  0x34u
#define QMP_OUR_BOX       0x38u
#define QMP_UP            0x0000ffffu
#define QMP_DOWN          0xffff0000u
#define QMP_MESSAGE       64u

#define MP_FW_PART        "modemfirmware"  /* the modem's own image; NOT Android's firmware_mnt */
#define MP_STEPS          11

/*
 * pandora_mpss_attach=1: observe and talk, load nothing.
 *
 * Declared here because step_mailbox() reads it; the meaning is explained beside mp_run_steps().
 */
static bool mp_attach;

static vm_offset_t mp_qmp, mp_ipcc, mp_smem_va, mp_mutex;
static uint32_t mp_mutex_off, mp_mutex_pa;
static QcomSmem mp_smem;
static QcomSmp2p mp_p2p;
static QcomSmemPartition mp_part;
static QcomGlink mp_gl;
/*
 * The channel above, and the buffers its intents point into. Three groups, as the DT's qcom,intents
 * says: 5 x 0x800, 3 x 0x2000, 2 x 0x4400. QcomGlink takes one size and one count, so what it
 * advertises is the largest group's count at the largest size -- 5 x 0x4400, 34 KiB, which is more
 * than the modem needs and is what one channel object can say. The DSP's own three groups are all
 * served by that one advertisement: it sends us frames of any of the three sizes and GLINK's
 * rx_done carries the length.
 */
static uint8_t *mp_gl_storage;                 /* 5 * 0x4400, the intents the DSP may send into */
#define MP_GL_INTENT_SIZE  0x4400u
#define MP_GL_INTENT_COUNT 5u
static bool mp_link_running, mp_link_stop;
static bool mp_cell_started;
static bool mp_mapped, mp_qmp_open, mp_p2p_on, mp_gl_on;

/*
 * The router's channel, and the three calls the QRTR block (bsd/dev/pandora_qrtr.c) makes back
 * into this file. Declared here because step_link() creates them; the definitions are below with
 * the rest of the QRTR-to-GLINK glue.
 */
static QcomGlinkChannel *mp_qrtr_channel;
/*
 * 0552: the link and the channel of a QRTR client attached to a subsystem other than the
 * modem (pandora_qrtr_attach(), the ADSP's IPCRTR).  Both NULL when the modem's link is used.
 */
static QcomGlink *mp_qrtr_attached_gl;
static QcomGlinkChannel *mp_qrtr_attached_channel;
static void mp_qrtr_receive(void *context, QcomGlinkChannel *channel, const uint8_t *data, uint32_t length);
static void mp_qrtr_state(void *context, QcomGlinkChannel *channel, int up);
static void mp_link_thread(void *parameter, wait_result_t result);

static uint32_t mp_last_step, mp_new_from, mp_pause_ms;
static bool mp_keep, mp_leaving, mp_started, mp_image_written, mp_dtb_written;
static uint32_t mp_slave, mp_out_entry;
static uint64_t mp_t0;
static unsigned mp_bells_smp2p, mp_bells_glink, mp_bells_other;
static uint32_t mp_survey_dtb_end, mp_survey_main_end, mp_survey_segments;

LCK_GRP_DECLARE(mp_grp, "pandora-mpss");
LCK_MTX_DECLARE(mp_lock, &mp_grp);

static int mp_chan;

/* ---- small helpers, as bsd/dev/pandora_adsp.c has them ---------------------------------- */

static vm_offset_t
mp_map(uint64_t pa, uint64_t len, uint32_t wimg)
{
	return ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)((len + 0xfff) & ~0xfffull), wimg);
}

static uint64_t
mp_ms(uint64_t since)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / 1000000;
}

static void
mp_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&mp_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static uint32_t
mp_rd(vm_offset_t b, uint32_t o)
{
	uint32_t v = *(volatile uint32_t *)(b + o);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
mp_wr(vm_offset_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static bool
mp_option(const char *name)
{
	uint32_t on = 0;
	return PE_parse_boot_argn(name, &on, sizeof(on)) && on != 0;
}

/*
 * Is the data path wanted?  The step machine decides whether the IPA step runs at all, so the
 * two switches are read here: pandora_ipa_off=1 skips it, pandora_ipa=0 skips it, and with
 * neither present it is brought up (spec 9.3's defaults).  mp_option() takes the whole name,
 * unlike pandora_ipa.c's own ipa_option(), which supplies the pandora_ipa_ prefix itself.
 */
/*
 * Hand the modem's two DSM regions to MSS before anything is asked of TrustZone.
 *
 * canoe's modem node lists five memory-region phandles -- mpss_region, q6_mpss_dtb_region,
 * linux,cma, dsm_partition_1 (0x85000000 + 0x4f00000) and dsm_partition_2 (0x89f00000 + 0x100000)
 * -- and Linux's qcom_q6v5_pas assigns regions [idx, idx+count) = the two DSMs to the modem.
 * This port skipped that as "not needed for B1"; INIT_IMAGE is the first call that could notice.
 *
 * The call shape is the one pandora_rmtfs.c already uses successfully on this phone:
 *   pandora_scm(MP_ASSIGN, ARGUMENTS, pa, size, pa + 64, pa + 240, &answer)
 * i.e. the vmid list at +64 and the permission list at +240 inside the same page.
 * Off by default; enable with pandora_mpss_assign=1 so one boot can test it.
 */
/*
 * Hand a memory region to the modem, in the shape TrustZone actually expects.
 *
 * Linux's __qcom_scm_assign_mem builds three structures in one buffer and passes their PHYSICAL
 * ADDRESSES alongside their sizes:
 *
 *   args[0] = mem_region (phys)   struct { u64 addr; u64 size; }        args[1] = sizeof = 16
 *   args[2] = src (phys)          array of u32 vmids                    args[3] = 4 * count
 *   args[4] = dest (phys)         array of { u32 vmid, perm, ctx, ctx_size }  args[5] = 16 * count
 *   args[6] = 0
 *   arginfo = QCOM_SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) = 0x1117
 *
 * This file used to pass (region_pa, size, vmids_pa, perms_pa) -- addresses in the length positions
 * -- and TrustZone answered 0xffffffffffffffff, which is the SMC's own rejection of a malformed
 * descriptor rather than a judgement about the memory.
 */
/*
 * Ask the secure world which of the calls this stage uses it actually implements.
 *
 * `qcom_scm_is_call_available` is svc 6 cmd 1 with one argument, svc<<8|cmd, and the answer in a0.
 * Every refusal so far arrives as a bare error code, and one of them -- the assign's
 * 0xffffffffffffffff -- would look exactly like "this command does not exist here".  One boot that
 * asks settles it, and it costs nine SMC calls.
 */
static void
mp_probe_scm_calls(void)
{
	static const struct {
		const char *what;
		unsigned svc, cmd;
	} calls[] = {
		{ "PAS_INIT_IMAGE",       2, 1 },
		{ "PAS_MEM_SETUP",        2, 2 },
		{ "PAS_AUTH_AND_RESET",   2, 5 },
		{ "PAS_SHUTDOWN",         2, 6 },
		{ "PAS_IS_SUPPORTED",     2, 7 },
		{ "MP_ASSIGN",            0xc, 0x16 },
		{ "SHM_BRIDGE_ENABLE",    0xc, 0x1c },
		{ "SHM_BRIDGE_DELETE",    0xc, 0x1d },
		{ "SHM_BRIDGE_CREATE",    0xc, 0x1e },
	};

	if (!mp_option("pandora_mpss_pas_probe")) {
		return;
	}
	for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
		uint64_t a0 = 0, a1 = 0;
		pandora_scm_call(MP_SCM_FN(6, 1), MP_SCM_ARGS(1),
		    ((uint64_t)calls[i].svc << 8) | calls[i].cmd, 0, &a0, &a1);
		/*
		 * The answer arrives in a1 on this device, not a0: `pas_is_supported(4)` prints
		 * `a0 0 a1 0x1` for an id that is supported, and upstream reads `res.result[0]` -- which
		 * with the SMC results in x1/x2/x3 is a1 here.  An earlier version of this line treated
		 * (a0 || a1) as "not available", i.e. it would have reported every working call as
		 * missing, which is the exact false lead this probe exists to avoid.
		 */
		printf("PANDORA MPSS: is_call_available(%#x, %#x) %-18s -> a0 %#llx a1 %#llx %s\n",
		    calls[i].svc, calls[i].cmd, calls[i].what, a0, a1,
		    (a0 == 0 && a1 != 0) ? "available" : "NOT available");
	}
}

static bool
mp_assign_region(uint64_t region_pa, uint64_t region_size)
{
	/*
	 * How TrustZone is actually given this call, taken from HakiOS's own modem driver
	 * (oosexgang/hakios-xnu-kernel, drivers/board/mpss.c, rmtfs_share()):
	 *
	 *   struct {
	 *       uint64_t address, size;          // +0   the memory
	 *       uint64_t pad0[6];
	 *       uint32_t sources[3];             // +64  who has it
	 *       uint32_t pad1[13];
	 *       struct {                         // +128 who is to have it, 24 bytes each
	 *           uint32_t vmid, permission;
	 *           uint64_t context;
	 *           uint32_t context_size, unused;
	 *       } destinations[3];
	 *       uint8_t pad2[40];
	 *       uint64_t more[7];                // +240 the arguments beyond the registers
	 *   } *page;
	 *
	 *   scm(..., SCM_MP_ASSIGN, SCM_ASSIGN_ARGUMENTS, pa, 16, pa + 64, pa + 240, &answer);
	 *   //                                    arg0 arg1   arg2     arg3
	 *   page->more[0] = sources * 4;             // argument 4: how big the sources are
	 *   page->more[1] = pa + 128;                // argument 5: the destinations
	 *   page->more[2] = destinations * 24;       // argument 6: how big they are
	 *   page->more[3] = 0;                       // argument 7: spare
	 *
	 * Only FOUR values go in registers; arginfo still says seven, and TrustZone reads the last
	 * three out of the memory that arg3 points at.  This file used to put seven values in x2..x8,
	 * which the SMC interface cannot carry at all: x1 is taken by the arginfo, so x2..x7 is the
	 * most it can hold and the answer was always 0xffffffffffffffff (2026-11-22 08:0x and 23:1x).
	 */
	uint8_t *page = NULL;
	uint64_t pa, a0 = 0, a1 = 0;

	if (kmem_alloc(kernel_map, (vm_offset_t *)&page, PAGE_SIZE,
	    KMA_DATA | KMA_ZERO | KMA_KOBJECT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("PANDORA MPSS: no page for the assign structures\n");
		return false;
	}
	*(uint64_t *)(void *)(page + 0) = region_pa;
	*(uint64_t *)(void *)(page + 8) = region_size;
	*(uint32_t *)(void *)(page + 64) = PANDORA_VMID_HLOS;
	*(uint32_t *)(void *)(page + 128) = PANDORA_VMID_MSS_MSA;
	*(uint32_t *)(void *)(page + 132) = PANDORA_VMID_PERM_RW;
	pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)(vm_offset_t)page));
	*(uint64_t *)(void *)(page + 240) = 4;                 /* sources: one u32 */
	*(uint64_t *)(void *)(page + 248) = pa + 128;          /* destinations */
	*(uint64_t *)(void *)(page + 256) = 24;                /* one destination, 24 bytes */
	*(uint64_t *)(void *)(page + 264) = 0;                 /* spare */
	flush_dcache64((addr64_t)pa, PAGE_SIZE, TRUE);
	__asm__ volatile ("dsb sy" ::: "memory");
	pandora_scm_call5(PANDORA_SCM_MP_ASSIGN, PANDORA_SCM_ASSIGN_ARGUMENTS, pa, 16, pa + 64,
	    pa + 240, &a0, &a1);
	/*
	 * Print every address that went into the call, not just the answer.
	 *
	 * The 2026-11-23 03:1x boot ran the upstream-shaped call and still got
	 * 0xffffffffffffffff, which for an SMC64 means the secure world did not accept the call at
	 * all.  With the page's physical address in the log the next run can say whether that is
	 * because pmap_find_phys() returned something unusable (the one thing the code cannot check
	 * before the call) or because the descriptor itself is still wrong.
	 */
	printf("PANDORA MPSS: assign %#llx+%#llx to MSS (page %#llx src %#llx dest %#llx more %#llx) "
	    "-> a0 %#llx a1 %#llx %s\n", region_pa, region_size, pa, pa + 64, pa + 128, pa + 240,
	    a0, a1, (a0 || a1) ? "REFUSED" : "ok");
	kmem_free(kernel_map, (vm_offset_t)page, PAGE_SIZE);
	return (a0 == 0 && a1 == 0);
}

/*
 * The two DSM regions canoe's modem node lists, assigned to HLOS+MSS as Linux does.
 * Off by default; pandora_mpss_assign=1 enables it.
 */
static bool
mp_assign_dsm(void)
{
	static const struct {
		uint64_t pa, size;
	} dsm[] = {
		{ 0x85000000ull, 0x4f00000ull },
		{ 0x89f00000ull, 0x100000ull },
	};
	bool ok = true;

	if (!mp_option("pandora_mpss_assign")) {
		return true;
	}
	/*
	 * Known-broken as of 2026-11-23, deliberately still reachable only by an explicit boot
	 * argument.  The vendor does NOT issue a raw seven-argument SMC here: qcom_scm_assign_mem
	 * builds a struct qcom_scm_desc (arginfo 0x1117 at +40, svc 0xc, the argument addresses) and
	 * calls qcom_scm_call(dev, &desc, res).  An SMC carries x0..x7 with x1 taken by the arginfo, so
	 * at most six arguments can be expressed this way and the seven-argument form always comes
	 * back 0xffffffffffffffff.  Boots on 2026-11-22 23:0x and 08:0x both showed exactly that.
	 * Say so out loud rather than let the next person believe the call worked.
	 */
	printf("PANDORA MPSS: WARNING pandora_mpss_assign is known to return -1 (the seven-argument SMC "
	    "cannot be expressed; the vendor uses a desc struct + qcom_scm_call instead)\n");
	for (unsigned i = 0; i < sizeof(dsm) / sizeof(dsm[0]); i++) {
		if (!mp_assign_region(dsm[i].pa, dsm[i].size)) {
			ok = false;
		}
	}
	return ok;
}

static bool
mp_ipa_wanted(void)
{
	uint32_t on = 1;

	if (mp_option("pandora_ipa_off")) {
		return false;
	}
	if (PE_parse_boot_argn("pandora_ipa", &on, sizeof(on))) {
		return on != 0;
	}
	return true;
}

/*
 * ---- what the rest of the modem stack calls (bsd/dev/pandora_modem.h) ------------------
 *
 * HakiOS keeps the whole modem in one file, so its say()/tell()/settle()/option() were statics.
 * Here the stack is four files -- this one, pandora_rmtfs.c, pandora_qrtr.c, pandora_ipa.c --
 * so they are exported, with their HakiOS names and their HakiOS behaviour.
 */

uint32_t pandora_step;
uint32_t pandora_modem_steps = MP_STEPS;

bool
pandora_option(const char *name)
{
	return mp_option(name);
}

int
pandora_say(const char *format, ...)
{
	va_list ap;
	int said;

	va_start(ap, format);
	said = vprintf(format, ap);
	va_end(ap);
	return said;
}

int
pandora_tell(const char *format, ...)
{
	va_list ap;
	int said;

	va_start(ap, format);
	said = vprintf(format, ap);
	va_end(ap);
	/* HakiOS also copies this into the loader's log there; here everything the kernel prints is
	 * already on the console log that sweet_ufs.c writes to the pinned file. */
	return said;
}

void
pandora_announce(const char *what)
{
	printf("PANDORA MPSS: %u: %s\n", pandora_step, what);
}

void
pandora_settle(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	delay(1);
}

void
pandora_sleep_ms(uint32_t ms)
{
	mp_sleep(ms);
}

/*
 * The SCM call in HakiOS's encoding (SCM_CALL(service, command) = service << 8 | command) lifted
 * into the SMCCC one that pandora_adsp.c's scm_smc() takes. Going through scm_smc() rather than a
 * private "smc #0" is the point: that is where SCM_INTERRUPTED is retried and where a
 * SCM_WAITQ_SLEEP is resumed through GET_WQ_CTX, without which every later TrustZone call of the
 * kernel comes back 2 (see the comment above scm_smc in bsd/dev/pandora_adsp.c).
 */
int32_t
pandora_scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first,
    uint64_t second, uint64_t third, uint64_t fourth, uint64_t *answer)
{
	uint64_t a0 = 0, a1 = 0;
	/* SCM_CALL's 16-bit layout -> SCM_FN's: svc = function >> 8, cmd = function & 0xff. */
	uint64_t fn = (1ull << 30) | (2ull << 24) |
	    (((function >> 8) & 0xffull) << 8) | (function & 0xffull);

	pandora_scm_call5(fn, arguments, first, second, third, fourth, &a0, &a1);
	if (answer) {
		*answer = a1;
	}
	if (what) {
		printf("PANDORA MPSS: %u: SCM %s: fn %#llx args %#llx -> %#llx answer %#llx\n", pandora_step,
		    what, fn, arguments, a0, a1);
	}
	return (int32_t)(a0 & 0xffffffffull);
}

/*
 * A file of image/ from whichever partition has it (HakiOS root_file(), with the third source the
 * old docs wanted instead of staging 85 MB into the root file system: pandora_fw.c reads the
 * phone's own FAT partitions in place).
 */
const uint8_t *
pandora_root_file(const char *name, uint64_t *size)
{
	static const char *const prefixes[] = {MP_FW_PART, "modem"};
	static uint8_t *buffer;
	static uint64_t buffer_size;
	struct pandora_fw *file = NULL;
	uint64_t bytes = 0;
	int rc = ENOENT;

	buffer_size = 0;
	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]) && rc; i++) {
		rc = pandora_fw_open(prefixes[i], name, &file, &bytes);
	}
	if (rc) {
		if (size) {
			*size = 0;
		}
		return NULL;
	}
	if (bytes == 0) {
		pandora_fw_close(file);
		if (size) {
			*size = 0;
		}
		return NULL;
	}
	if (bytes > 0x4000000ull) {          /* 64 MiB: a firmware file larger than this is a mistake */
		printf("PANDORA MPSS: %u: %s is %llu bytes: refused\n", pandora_step, name, bytes);
		pandora_fw_close(file);
		if (size) {
			*size = 0;
		}
		return NULL;
	}
	if (buffer == NULL || bytes > buffer_size) {
		if (buffer) {
			kfree_data(buffer, buffer_size);
			buffer = NULL;
			buffer_size = 0;
		}
		buffer = kalloc_data((vm_size_t)bytes, Z_WAITOK | Z_ZERO);
		if (buffer == NULL) {
			printf("PANDORA MPSS: %u: no memory for %s (%llu bytes)\n", pandora_step, name, bytes);
			pandora_fw_close(file);
			if (size) {
				*size = 0;
			}
			return NULL;
		}
		buffer_size = bytes;
	}
	rc = pandora_fw_file_read(file, 0, buffer, bytes);
	pandora_fw_close(file);
	if (rc) {
		printf("PANDORA MPSS: %u: %s: read error %d\n", pandora_step, name, rc);
		if (size) {
			*size = 0;
		}
		return NULL;
	}
	if (size) {
		*size = bytes;
	}
	return buffer;
}

/*
 * A whole GPT partition by name. HakiOS reads these through its own loader (hakios.ufs.c); this
 * kernel already has the read (bsd/dev/sweet_ufs.c, patch 0229), and bsd/dev/pandora_fw.c wraps it.
 * With a NULL buffer only the size is filled in.
 */
int
pandora_ufs_read_partition(const char *name, uint64_t offset, void *buffer, uint64_t length,
    uint64_t *size)
{
	struct pandora_part *part = NULL;
	int rc = pandora_part_open(name, &part);
	if (rc) {
		return rc;
	}
	if (size) {
		*size = pandora_part_size(part);
	}
	if (buffer != NULL && length != 0) {
		rc = pandora_part_read(part, offset, buffer, length);
	}
	pandora_part_close(part);
	return rc;
}


/* ---- step 1: the shared-memory table ------------------------------------------------ */

static volatile uint8_t *
mp_smem_item(uint16_t item, uint32_t *size)
{
	uint32_t at = 0, bytes = 0;
	if (qcom_smem_find(&mp_smem, &mp_part, item, &at, &bytes)) {
		return NULL;
	}
	if (size) {
		*size = bytes;
	}
	return (volatile uint8_t *)mp_smem_va + at;
}

static void
mp_smem_survey(const char *when)
{
	uint16_t items[5] = {MP_ITEM_OUT, MP_ITEM_IN, MP_ITEM_GL_DESC, MP_ITEM_GL_TX, MP_ITEM_GL_RX};
	char have[96];
	have[0] = 0;
	for (unsigned i = 0; i < 5; i++) {
		uint32_t size = 0;
		if (mp_smem_item(items[i], &size)) {
			char one[16];
			snprintf(one, sizeof(one), " %u:%u", items[i], size);
			strlcat(have, one, sizeof(have));
		}
	}
	printf("PANDORA MPSS: SMEM %s: partition at %#x size %#x hosts %u/%u, cacheline %u; items there:%s\n", when,
	    mp_part.offset, mp_part.size, mp_part.host0, mp_part.host1, mp_part.cacheline, have[0] ? have : " none");
}

static bool
step_survey(void)
{
	int rc = qcom_smem_partition(&mp_smem, QCOM_SMEM_HOST_APPS, MP_PID, &mp_part);
	if (rc) {
		printf("PANDORA MPSS: no SMEM partition apps-mpss (host %u to %u): %d\n", QCOM_SMEM_HOST_APPS, MP_PID, rc);
		return false;
	}
	mp_smem_survey("before the image");
	volatile uint8_t *in = mp_smem_item(MP_ITEM_IN, NULL);
	if (in) {
		QcomSmp2p view;
		bzero(&view, sizeof(view));
		view.in = (volatile uint32_t *)in;
		int index = qcom_smp2p_check_in(view.in, 0, MP_PID) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
		printf("PANDORA MPSS: SMP2P from an earlier start: slave-kernel %#x\n",
		    index >= 0 ? qcom_smp2p_in_value(&view, index) : 0xffffffffu);
	}
	printf("PANDORA MPSS: carveout %#llx+%#llx (ends %#llx), DTB region %#llx+%#llx, IPCC %#x client %u, SMEM %#lx\n",
	    MP_MEM_PA, MP_MEM_SIZE, MP_MEM_PA + MP_MEM_SIZE, MP_DTB_PA, MP_DTB_SIZE, MP_IPCC_PA, MP_CLIENT,
	    (unsigned long)MP_SMEM_PA);
	return true;
}

/* ---- step 2: the firmware, found and checked before TrustZone is asked anything -------- */

/* Reads image/<name> whole. The caller frees. */
static uint8_t *
mp_fw_read(const char *name, uint64_t *size_out)
{
	struct pandora_fw *f = NULL;
	uint64_t size = 0;
	int err = pandora_fw_open(MP_FW_PART, name, &f, &size);
	if (err) {
		printf("PANDORA MPSS: %s/image/%s not readable: %d\n", MP_FW_PART, name, err);
		return NULL;
	}
	uint8_t *buf = kalloc_data((vm_size_t)size, Z_WAITOK);
	if (!buf) {
		pandora_fw_close(f);
		return NULL;
	}
	err = pandora_fw_file_read(f, 0, buf, size);
	pandora_fw_close(f);
	if (err) {
		printf("PANDORA MPSS: %s/image/%s read failed: %d\n", MP_FW_PART, name, err);
		kfree_data(buf, (vm_size_t)size);
		return NULL;
	}
	if (size_out) {
		*size_out = size;
	}
	return buf;
}

struct mp_elf {
	uint32_t phoff, phnum, hash, hashes;
	uint64_t min, max;
	bool reloc;
};

/* Checks base.mdt the way both the bootloader and this kernel's PAS loader will see it. */
static bool
mp_mdt_check(const char *base, uint64_t carveout_pa, uint64_t carveout_size, struct mp_elf *out)
{
	char name[PAS_FW_NAME];
	snprintf(name, sizeof(name), "%s.mdt", base);
	uint64_t size = 0;
	uint8_t *buf = mp_fw_read(name, &size);
	if (!buf) {
		return false;
	}
	if (size < 52 || size > 0x10000) {
		printf("PANDORA MPSS: %s is %llu bytes, not a sane MDT header\n", name, size);
		kfree_data(buf, (vm_size_t)size);
		return false;
	}
	struct elf32_phdr {
		uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
	};
	memcpy(&out->phoff, buf + 28, 4);
	out->phnum = (uint32_t)(buf[44] | (buf[45] << 8));
	if (memcmp(buf, "\177ELF", 4) || buf[4] != 1 || out->phnum < 2 || out->phnum > 64 ||
	    (uint64_t)out->phoff + (uint64_t)out->phnum * sizeof(struct elf32_phdr) > size) {
		printf("PANDORA MPSS: %s is not a 32-bit ELF (phnum %u)\n", name, out->phnum);
		kfree_data(buf, (vm_size_t)size);
		return false;
	}
	const struct elf32_phdr *ph = (const struct elf32_phdr *)(buf + out->phoff);
	out->hash = 0;
	out->hashes = 0;
	out->min = ~0ull;
	out->max = 0;
	out->reloc = false;
	unsigned segments = 0;
	uint64_t bytes = 0;
	for (unsigned i = 0; i < out->phnum; i++) {
		if (!out->hash && i && ((ph[i].flags >> 24) & 7) == 2) {
			out->hash = i;
			out->hashes = ph[i].filesz;
			continue;
		}
		if (ph[i].type != 1 || ph[i].memsz == 0) {
			continue;
		}
		out->reloc = out->reloc || (ph[i].flags & (1u << 27)) != 0;
		out->min = MIN(out->min, (uint64_t)ph[i].paddr);
		out->max = MAX(out->max, ((uint64_t)ph[i].paddr + ph[i].memsz + 0xfff) & ~0xfffull);
		segments++;
		bytes += ph[i].filesz;
	}
	bool ok = true;
	if (!out->hash || ph[0].type == 1) {
		printf("PANDORA MPSS: %s: no hash segment (ph[0] type %u)\n", name, ph[0].type);
		ok = false;
	} else if (out->max > carveout_pa + carveout_size || out->min < carveout_pa) {
		printf("PANDORA MPSS: %s loads %#llx-%#llx, outside its carveout %#llx+%#llx\n", name, out->min,
		    out->max, carveout_pa, carveout_size);
		ok = false;
	} else if (52 + 32ull * out->phnum + out->hashes != size) {
		/* the header plus the program headers plus the hash segment is the whole file */
		printf("PANDORA MPSS: %s is %llu bytes; header+phdrs+hash says %llu\n", name, size,
		    52 + 32ull * out->phnum + out->hashes);
		ok = false;
	}
	printf("PANDORA MPSS: %s: %llu bytes, %u segments (%llu bytes of them), hash %u (%u bytes), loads %#llx-%#llx "
	    "in %#llx+%#llx%s%s\n", name, size, segments, bytes, out->hash, out->hashes, out->min, out->max, carveout_pa,
	    carveout_size, out->reloc ? ", relocatable" : "", ok ? "" : " -- NOT USABLE");
	kfree_data(buf, (vm_size_t)size);
	return ok;
}

/* Whether every segment file the header names is there and the size it claims. */
static bool
mp_mdt_segments_present(const char *base, const struct mp_elf *e)
{
	char name[PAS_FW_NAME];
	snprintf(name, sizeof(name), "%s.mdt", base);
	uint64_t size = 0;
	uint8_t *buf = mp_fw_read(name, &size);
	if (!buf) {
		return false;
	}
	struct elf32_phdr {
		uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
	};
	const struct elf32_phdr *ph = (const struct elf32_phdr *)(buf + e->phoff);
	unsigned missing = 0, wrong = 0, checked = 0;
	for (unsigned i = 0; i < e->phnum; i++) {
		if (ph[i].type != 1 || ph[i].memsz == 0 || ((ph[i].flags >> 24) & 7) == 2 || ph[i].filesz == 0) {
			continue;
		}
		char segname[PAS_FW_NAME];
		snprintf(segname, sizeof(segname), "%s.b%02u", base, i);
		struct pandora_fw *f = NULL;
		uint64_t got = 0;
		checked++;
		if (pandora_fw_open(MP_FW_PART, segname, &f, &got)) {
			/* an image whose segments are inside the .mdt is fine too */
			if ((uint64_t)ph[i].offset + ph[i].filesz > size) {
				printf("PANDORA MPSS: %s missing and not inside %s\n", segname, name);
				missing++;
			}
			continue;
		}
		pandora_fw_close(f);
		if (got != ph[i].filesz) {
			printf("PANDORA MPSS: %s is %llu bytes, segment %u wants %u\n", segname, got, i, ph[i].filesz);
			wrong++;
		}
	}
	kfree_data(buf, (vm_size_t)size);
	printf("PANDORA MPSS: %s: %u segment files checked, %u missing, %u the wrong size\n", base, checked, missing,
	    wrong);
	return missing == 0 && wrong == 0;
}

static bool
step_firmware(void)
{
	struct mp_elf dtb, main_image;
	if (!mp_mdt_check("modem_dtb", MP_DTB_PA, MP_DTB_SIZE, &dtb)) {
		return false;
	}
	if (!mp_mdt_check("modem", MP_MEM_PA, MP_MEM_SIZE, &main_image)) {
		return false;
	}
	/* the modem's own check, and the one the PAS loader relies on: the lowest segment is the base */
	if (main_image.min != MP_MEM_PA) {
		printf("PANDORA MPSS: modem.mdt's lowest segment is %#llx, not the carveout's base %#llx\n",
		    main_image.min, MP_MEM_PA);
		return false;
	}
	if (dtb.min != MP_DTB_PA) {
		printf("PANDORA MPSS: modem_dtb.mdt's lowest segment is %#llx, not the DTB region's base %#llx\n",
		    dtb.min, MP_DTB_PA);
		return false;
	}
	if (!mp_mdt_segments_present("modem_dtb", &dtb) || !mp_mdt_segments_present("modem", &main_image)) {
		return false;
	}
	mp_survey_dtb_end = (uint32_t)(dtb.max - MP_DTB_PA);
	mp_survey_main_end = (uint32_t)(main_image.max - MP_MEM_PA);
	mp_survey_segments = main_image.phnum;
	printf("PANDORA MPSS: the firmware is whole: the main image ends %#llx with %#llx to spare in the carveout\n",
	    main_image.max, MP_MEM_PA + MP_MEM_SIZE - main_image.max);

	/*
	 * The modem's own file systems, read now for the same reason HakiOS reads them here (hakios.mpss.c:1175):
	 * the modem asks for them over RMTFS the moment it is out of reset, and a modem whose RMTFS never answers
	 * "offers no services but its own -- DMS and NAS stay away". Nothing here is fatal: a missing partition
	 * leaves that file absent and RMTFS answers ENOENT, which is the modem's problem to report, not ours.
	 */
	unsigned files = pandora_rmtfs_load();
	(void)files;
	pandora_servreg_load();
	return true;
}

/* ---- step 3: the AOP's mailbox -------------------------------------------------------- */

static bool
mp_qmp_open_mailbox(void)
{
	uint64_t t0 = mach_absolute_time();
	if (mp_rd(mp_qmp, QMP_MAGIC) != QMP_MAGIC_MAIL) {
		printf("PANDORA MPSS: the mailbox's magic is %#x, not MAIL\n", mp_rd(mp_qmp, QMP_MAGIC));
		return false;
	}
	/*
	 * qcom_aoss_qmp_init: our link word up and the box's size, then the AOP's answer. A kernel
	 * before this one may have left it open (the mailbox is memory the AOP keeps), which is fine:
	 * the handshake is idempotent.
	 */
	mp_wr(mp_qmp, QMP_OUR_LINK, QMP_UP);
	mp_wr(mp_qmp, QMP_OUR_BOX_SIZE, QMP_MESSAGE);
	for (unsigned n = 0; n < 100 && mp_rd(mp_qmp, QMP_THEIR_LINK) != QMP_UP; n++) {
		mp_sleep(1);
	}
	bool up = mp_rd(mp_qmp, QMP_THEIR_LINK) == QMP_UP;
	printf("PANDORA MPSS: the AOP's mailbox %s after %llu ms (its link %#x, ours %#x, box %#x at %#x)\n",
	    up ? "is open" : "DID NOT OPEN", mp_ms(t0), mp_rd(mp_qmp, QMP_THEIR_LINK), mp_rd(mp_qmp, QMP_OUR_LINK),
	    mp_rd(mp_qmp, QMP_OUR_BOX_SIZE), QMP_OUR_BOX);
	if (up) {
		mp_qmp_open = true;
	}
	return up;
}

static void
mp_mailbox_send(const char *text)
{
	if (!mp_qmp_open) {
		return;
	}
	size_t len = strlen(text);
	if (len >= QMP_MESSAGE) {
		len = QMP_MESSAGE - 1;
	}
	/*
	 * The box is a register window at offset 0x38, so it is 8-byte aligned but NOT 16-byte
	 * aligned, and like most of this block it wants 32-bit accesses.  Two separate hazards,
	 * two separate answers:
	 *
	 *   16-byte alignment: `memset(box, 0, 64)` is a 64-byte zeroing that clang vectorises into
	 *     16-byte NEON stores (`stp q0, q1`), and this kernel runs with strict alignment -- the
	 *     2026-11-21 fault (esr 0x96000061, far = box + 0) was exactly that.  Fixed by staging
	 *     into a stack buffer that is explicitly 16-byte aligned.
	 *
	 *   access width: writing the window byte by byte was the first fix, and on the next run
	 *     the boot stopped leaving any trace at all (not a panic -- a panic does get flushed to
	 *     the ring; this looked like a stalled bus and a watchdog reset).  So the window is only
	 *     ever touched with 32-bit stores, which is what the hardware expects.
	 */
	uint8_t staged[QMP_MESSAGE] __attribute__((aligned(16)));
	memset(staged, 0, sizeof(staged));
	memcpy(staged, text, len);
	volatile uint32_t *box = (volatile uint32_t *)(mp_qmp + QMP_OUR_BOX);
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		uint32_t word;

		memcpy(&word, staged + i * 4, 4);
		box[i] = word;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	mp_wr(mp_ipcc, IPCC_SEND, 0u << 16 | 0u);       /* IPCC client 0 (the AOP), signal 0 */
	printf("PANDORA MPSS: told the AOP: %s\n", text);
}

static bool
step_mailbox(void)
{
	if (!mp_qmp_open) {
		if (!mp_qmp_open_mailbox()) {
			return false;
		}
	}
	/*
	 * Attach mode opens the mailbox and stops there.
	 *
	 * "modem: off" is a write telling the AOP that this host believes the modem is down.  The whole
	 * point of attach is to reach a modem somebody else started, so saying that -- and then announcing
	 * ourselves in step 7 while we wait for the modem's FIFO in step 10 -- contradicts itself.  Ring
	 * 1795494675 did exactly that: "told the AOP: {... name: modem, val: off}" at 0.207 s, four lines
	 * before "the modem has not made its FIFO (item 480)".
	 */
	if (mp_attach) {
		printf("PANDORA MPSS: the mailbox is open; attach mode leaves its state alone\n");
		return true;
	}
	mp_mailbox_send("{class: image, res: load_state, name: modem, val: off}");
	return true;
}

/* ---- step 4: the modem's DTB image (pas 38) ------------------------------------------- */

/*
 * A probe, for one boot: try INIT_IMAGE for a list of candidate PAS ids with the same metadata
 * blob and print what TrustZone answers for each.
 *
 * Why: the first hardware run of the DTB stage came back a0 0xffcfffbb (-3145797), and canoe's
 * device tree carries a qcom,pas-id for every other processor but NOT for the modem, so the id
 * this port uses was decoded from a resource blob rather than read from the DT.  Rather than burn
 * one window per guess, this maps the whole candidate space in a single bounded boot.
 * Enabled only by pandora_mpss_pas_probe=1; it is not part of the bring-up.
 */
int pandora_pas_init_only(const char *prefix, const char *base, unsigned pas, uint64_t *answer);

static void
mp_probe_pas_ids(void)
{
	/*
	 * Only the modem's own ids go through INIT_IMAGE here.
	 *
	 * This list used to be nine ids wide -- 15 (the IPA), 24, 28, 33, 34, 36 (the ADSP), 63 and 0 --
	 * because the question at the time was "which id does TrustZone know".  That question is
	 * answered and stays answered by the PAS_IS_SUPPORTED probe below, which only queries.  What
	 * this loop does is different: it hands TrustZone an INIT_IMAGE carrying THIS image's metadata
	 * under an id belonging to some other subsystem -- and for pas 13 (the ADSP) TrustZone accepts
	 * it (`pas 13 init_image -> a0 0` appears in rings from before the ADSP driver was switched
	 * off).  That is a live PIL state for a subsystem this kernel is not loading, and the best
	 * explanation for this lane's boots producing LOGO_LOOP while another lane's image reaches
	 * DESKTOP_OK on the same volume minutes earlier.
	 */
	static const unsigned ids[] = {4, 0x26};
	if (!mp_option("pandora_mpss_pas_probe")) {
		return;
	}
	/*
	 * First ask whether TrustZone even knows these ids: PAS_IS_SUPPORTED (SCM_FN(2,7)) answers in
	 * a1 on this device -- the ADSP's own probe logs `pas_is_supported(36) -> a0 0 a1 0x1` for an
	 * id that then loads fine.  Upstream returns `!!res.result[0]`, so a non-zero answer means
	 * supported.
	 */
	static const unsigned asked[] = {4, 0x26, 13, 36, 0};
	for (unsigned i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
		uint64_t a0 = 0, a1 = 0;
		pandora_scm_call(MP_SCM_FN(2, 7), MP_SCM_ARGS(1), asked[i], 0, &a0, &a1);
		printf("PANDORA MPSS: pas_is_supported(%u) -> a0 %#llx a1 %#llx (%s)\n", asked[i], a0, a1,
		    (a0 == 0 && a1) ? "supported" : "NOT supported");
	}
	printf("PANDORA MPSS: probing INIT_IMAGE for %u candidate PAS ids with the DTB's metadata\n",
	    (unsigned)(sizeof(ids) / sizeof(ids[0])));
	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		uint64_t answer = 0;
		if (pandora_pas_init_only(MP_FW_PART, "modem_dtb", ids[i], &answer) == 0) {
			printf("PANDORA MPSS: probe pas %u -> %s (a0 %#llx)\n", ids[i],
			    answer ? "refused" : "ACCEPTED", answer);
		}
	}
}

/*
 * Cross the two images with the two PAS ids, each image with its OWN metadata.
 *
 * The first probe (0510) sent the DTB's metadata for all nine candidate ids, so its "every id is
 * refused" result cannot separate two very different failures:
 *   - the id is unknown to TrustZone, or
 *   - the id exists but the metadata does not describe that id's image.
 * TrustZone may well compare the metadata's hash against the image it expects for a given id, and
 * a DTB blob sent for the main image's id would then be refused for the second reason while looking
 * exactly like the first.
 *
 * 0520 therefore asks four questions in one boot:
 *     (modem_dtb.mdt, pas 0x26)   the path the ladder actually uses
 *     (modem_dtb.mdt, pas 4)
 *     (modem.mdt,     pas 4)      the main image with its own metadata
 *     (modem.mdt,     pas 0x26)
 * Off by default; pandora_mpss_pas_probe2=1 enables it.
 */
static void
mp_probe_cross(void)
{
	static const char *const images[] = { "modem_dtb", "modem" };
	/*
	 * Not just the modem's own ids.  Two questions are worth one boot each way:
	 *
	 *   - is the refusal about the ID?  Then the modem's blob paired with an id the secure world
	 *     already accepts for other images (13, 36 -- the ADSP's) should be taken;
	 *   - or is it about the IMAGE?  Then the ADSP's own zap, which TrustZone accepts as pas 13,
	 *     should be refused when sent as pas 4.
	 *
	 * Whichever way it comes out, the answer stops the guessing: until now every cross was inside
	 * {4, 38} and so could not separate the two.
	 */
	/*
	 * The modem's own ids only, for the same reason as the probe above: 0534 widened this to pas
	 * 13 and 36 to separate "the id is refused" from "the image is refused", and that question is
	 * worth asking once, not on every boot -- the answer in hand is that pas 13 is ACCEPTED, i.e.
	 * the id is not the refusal.  Sending the modem's metadata under the ADSP's id again would
	 * keep touching a subsystem this kernel does not load.
	 */
	static const unsigned ids[] = { MP_PAS, MP_PAS_DTB };

	if (!mp_option("pandora_mpss_pas_probe2")) {
		return;
	}
	printf("PANDORA MPSS: crossing %u images with %u modem PAS ids, each with its own metadata\n",
	    (unsigned)(sizeof(images) / sizeof(images[0])), (unsigned)(sizeof(ids) / sizeof(ids[0])));
	for (unsigned i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
		for (unsigned j = 0; j < sizeof(ids) / sizeof(ids[0]); j++) {
			uint64_t answer = 0;
			int err = pandora_pas_init_only(MP_FW_PART, images[i], ids[j], &answer);
			printf("PANDORA MPSS: %s.mdt -> pas %u: %s (a0 %#llx)\n", images[i], ids[j],
			    err ? "no call" : (answer ? "refused" : "ACCEPTED"), answer);
		}
	}
}

/*
 * Put the peripheral back into reset before asking TrustZone anything.
 *
 * The ladder shuts the modem down at step 5, i.e. AFTER step 4's first INIT_IMAGE.  But when this
 * kernel starts, the modem is whatever the previous boot left it: Android boots the modem on every
 * start, and a warm reset does not necessarily clear it.  If the secure world insists that a
 * peripheral be in reset before it will accept a fresh image, every INIT_IMAGE from here would be
 * refused no matter how correct the metadata or the bridge is.
 *
 * Off by default; pandora_mpss_shutdown_first=1 enables it.  PAS_SHUTDOWN on an id that is not
 * running is harmless (it answers something other than 0 and nothing else changes).
 */
static void
mp_shutdown_first(void)
{
	/*
	 * The modem's own two ids, and nothing else.
	 *
	 * This list carried the ADSP's 13 as a "control": TrustZone accepts INIT_IMAGE for 13 in the
	 * same boot (logs/1795302306 and 1795302772 show `pas 13 init_image -> a0 0`), so its answer to
	 * PAS_SHUTDOWN was meant to say whether 0xffcfffb8 means "this id may not be touched" or
	 * "that peripheral is not running".  The answer came back: b8 for every id, so the control
	 * taught nothing -- while actually SHUTTING THE ADSP DOWN is not a neutral act.  A subsystem
	 * this kernel does not own is not a control group.
	 */
	static const unsigned ids[] = { MP_PAS, MP_PAS_DTB };

	if (!mp_option("pandora_mpss_shutdown_first")) {
		return;
	}
	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		(void)pandora_pas_shutdown(ids[i]);
	}
}

static bool
step_dtb(void)
{
	mp_shutdown_first();
	mp_probe_scm_calls();
	mp_probe_pas_ids();
	mp_probe_cross();
	if (!mp_assign_dsm()) {
		printf("PANDORA MPSS: the DSM regions were not assigned; continuing anyway\n");
	}
	if (pandora_pas_load(MP_FW_PART, "modem_dtb", mp_pas_dtb, MP_DTB_PA, MP_DTB_SIZE)) {
		printf("PANDORA MPSS: modem_dtb.mdt did not load\n");
		return false;
	}
	if (pandora_pas_auth(mp_pas_dtb)) {
		printf("PANDORA MPSS: TrustZone refused the DTB image\n");
		return false;
	}
	mp_dtb_written = true;
	printf("PANDORA MPSS: the DTB image is in %#llx and authenticated (pas %u)\n", MP_DTB_PA, mp_pas_dtb);
	return true;
}

/* ---- steps 5 and 6: the main image --------------------------------------------------- */

static bool
step_header(void)
{
	uint32_t in = 0;
	if (mp_smem_item(MP_ITEM_IN, NULL) && !mp_option("pandora_mpss_again")) {
		QcomSmp2p view;
		bzero(&view, sizeof(view));
		view.in = (volatile uint32_t *)mp_smem_item(MP_ITEM_IN, NULL);
		int index = qcom_smp2p_check_in(view.in, 0, MP_PID) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
		if (index >= 0 && (qcom_smp2p_in_value(&view, index) & (MP_SLAVE_READY | MP_SLAVE_FATAL))) {
			printf("PANDORA MPSS: the modem's words say %#x: it may be running. Asking it to stop.\n",
			    qcom_smp2p_in_value(&view, index));
			(void)pandora_pas_shutdown(mp_pas);
		}
	}
	(void)in;
	/* The metadata is what pandora_pas_load() sends; INIT_IMAGE happens there, so this step only
	 * proves the carveout is the right one and reports it. */
	printf("PANDORA MPSS: the main image goes to %#llx+%#llx, its base is the carveout's base\n", MP_MEM_PA,
	    MP_MEM_SIZE);
	return true;
}

static bool
step_image(void)
{
	if (pandora_pas_load(MP_FW_PART, "modem", mp_pas, MP_MEM_PA, MP_MEM_SIZE)) {
		printf("PANDORA MPSS: modem.mdt did not load\n");
		return false;
	}
	mp_image_written = true;
	return true;
}

/* ---- step 7: our SMP2P item and the GLINK marks -------------------------------------- */

static bool
mp_mutex_take(void)
{
	for (int i = 0; i < 1000; i++) {
		mp_wr(mp_mutex, mp_mutex_off, 1);
		if (mp_rd(mp_mutex, mp_mutex_off) == 1) {
			return true;
		}
		delay(10);
	}
	/*
	 * Never silent.  A failure here stops step 7 with no other symptom, and the difference
	 * between "the lock word is at the wrong address" and "the lock is held by somebody else"
	 * is exactly what the printed address is for.
	 */
	printf("PANDORA MPSS: the TCSR mutex at %#x+%#x did not come free in 1000 tries\n", mp_mutex_pa,
	    mp_mutex_off);
	return false;
}

static void
mp_mutex_give(void)
{
	mp_wr(mp_mutex, mp_mutex_off, 0);
}

static int
mp_smem_alloc(uint16_t item, uint32_t size)
{
	if (!mp_mutex_take()) {
		return EBUSY;
	}
	int rc = qcom_smem_alloc(&mp_smem, &mp_part, item, size);
	mp_mutex_give();
	if (rc && rc != QcomSmemExists) {
		printf("PANDORA MPSS: SMEM item %u (%u bytes) not allocated: %d\n", item, size, rc);
		return EIO;
	}
	return 0;
}

static bool
step_our_item(void)
{
	/*
	 * The same existence rule as the GLINK items: if the item is already there, use it.
	 *
	 * mp_smem_alloc() answers QcomSmemExists for an item that exists, and the test below used to
	 * read any non-zero answer as failure -- so a second boot in the same power cycle would fail at
	 * step 7 for the very reason that step 7 is meant to handle.  mp_smem_item() reads the table
	 * step 1 read; if it finds the item, the allocator is not called at all.
	 */
	uint32_t ohave = 0;
	bool out_kept = mp_smem_item(MP_ITEM_OUT, &ohave) != NULL;
	if (!out_kept && mp_smem_alloc(MP_ITEM_OUT, QCOM_SMP2P_ITEM_BYTES)) {
		return false;
	}
	(void)ohave;
	uint32_t osize = 0;
	volatile uint8_t *out = mp_smem_item(MP_ITEM_OUT, &osize);
	if (!out || osize < QCOM_SMP2P_ITEM_BYTES) {
		printf("PANDORA MPSS: SMP2P item %u is %u bytes\n", MP_ITEM_OUT, osize);
		return false;
	}
	qcom_smp2p_init_out(&mp_p2p, (volatile uint32_t *)out, 0, MP_PID);
	mp_out_entry = qcom_smp2p_add_entry(&mp_p2p, "master-kernel");
	mp_wr(mp_ipcc, IPCC_RECV_ENABLE, (MP_CLIENT << 16) | MP_SIG_SMP2P);
	mp_wr(mp_ipcc, IPCC_RECV_ENABLE, (MP_CLIENT << 16) | MP_SIG_GLINK);
	mp_p2p_on = true;
	mp_wr(mp_ipcc, IPCC_SEND, (MP_CLIENT << 16) | MP_SIG_SMP2P);
	printf("PANDORA MPSS: SMP2P item %u made (entry master-kernel %d), doorbells enabled (client %u)\n", MP_ITEM_OUT,
	    mp_out_entry, MP_CLIENT);
	return true;
}

/* ---- step 8: power ------------------------------------------------------------------- */

static void
mp_rails(uint32_t level)
{
	/*
	 * The modem's supplies are voted through the RPMh ARC resources in the command DB. Which rails
	 * a given SoC names is not guessable: HakiOS's Redwood uses "cx.lvl" and "mss.lvl", this
	 * phone's camera and Wi-Fi use "mx.lvl"/"mmcxc.lvl"/"lmx.lvl", and canoe's MSS node carries a
	 * single cx-supply. Vote every candidate and report which ones the command DB actually has, so
	 * the first boot says rather than guesses.
	 */
	static const char *const names[] = {"cx.lvl", "mss.lvl", "mx.lvl", "lmx.lvl", "mmcx.lvl"};
	unsigned voted = 0;
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		int rc = pandora_rpmh_arc(names[i], level);
		if (!rc) {
			voted++;
		} else {
			printf("PANDORA MPSS: rail %s: %d (no such ARC resource, not voted)\n", names[i], rc);
		}
	}
	printf("PANDORA MPSS: %u rails voted to level %u\n", voted, level);
}

static void
mp_ipcc_poll(void)
{
	for (int n = 0; n < 32; n++) {
		uint32_t id = mp_rd(mp_ipcc, IPCC_RECV_ID);
		if (id == IPCC_NONE) {
			break;
		}
		mp_wr(mp_ipcc, IPCC_RECV_CLEAR, id);
		if (id == ((MP_CLIENT << 16) | MP_SIG_SMP2P)) {
			__atomic_fetch_add(&mp_bells_smp2p, 1, __ATOMIC_RELAXED);
		} else if (id == ((MP_CLIENT << 16) | MP_SIG_GLINK)) {
			__atomic_fetch_add(&mp_bells_glink, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&mp_bells_other, 1, __ATOMIC_RELAXED);
		}
	}
}

/* Services SMP2P; returns the modem's words. */
static uint32_t
mp_p2p_service(void)
{
	if (!mp_p2p_on) {
		return 0;
	}
	if (!mp_p2p.in) {
		uint32_t size = 0;
		volatile uint8_t *in = mp_smem_item(MP_ITEM_IN, &size);
		if (!in) {
			return 0;
		}
		mp_p2p.in = (volatile uint32_t *)in;
		printf("PANDORA MPSS: SMP2P item %u (%u bytes) there after %llu ms: check %d\n", MP_ITEM_IN, size,
		    mp_ms(mp_t0), qcom_smp2p_check_in(mp_p2p.in, 0, MP_PID));
	}
	uint32_t value = 0, changed = 0;
	if (qcom_smp2p_service(&mp_p2p, "slave-kernel", &value, &changed)) {
		mp_wr(mp_ipcc, IPCC_SEND, (MP_CLIENT << 16) | MP_SIG_SMP2P);
	}
	if (changed) {
		printf("PANDORA MPSS: slave-kernel %#x (changed %#x) after %llu ms\n", value, changed, mp_ms(mp_t0));
	}
	mp_slave = value;
	return value;
}

static bool
step_start(void)
{
	uint32_t wait_ms = 10000;
	(void)PE_parse_boot_argn("pandora_mpss_wait", &wait_ms, sizeof(wait_ms));
	if (!mp_dtb_written || !mp_image_written) {
		printf("PANDORA MPSS: the images are not in place (dtb %d, main %d)\n", mp_dtb_written,
		    mp_image_written);
		return false;
	}
	/*
	 * The buffer the modem keeps its four file systems in, and TrustZone told to let it in (HakiOS at
	 * :2445-2451, before the rails and before AUTH_AND_RESET, because the modem starts asking for those
	 * files as soon as it runs). Without boot-arg modem_buffer there is no address to share -- canoe's
	 * rmtfs_sharedmem@0 reg is a bootloader placeholder, not memory -- so the modem starts anyway and
	 * will offer little; pandora_rmtfs_buffer_make() has already printed why.
	 */
	/*
	 * The IPA first, and here: spec 9.4 puts bring-up inside step_start(), after IPCC is enabled
	 * (step 7) and before the buffer is made, because the modem reads the IPA's local memory,
	 * its canaries and its default route the moment it runs.  A failure is not fatal -- the
	 * modem still reaches READY and answers NAS and SMS with no data path, which is how HakiOS
	 * treats it too -- so the result is reported and the step carries on.
	 */
	if (mp_ipa_wanted()) {
		if (pandora_ipa_bringup()) {
			printf("PANDORA MPSS: %u: the IPA is up, so the modem has a data path to join\n", pandora_step);
		} else {
			printf("PANDORA MPSS: %u: THE IPA DID NOT COME UP: the modem is started all the same, and will "
			    "have no data path\n", pandora_step);
		}
	} else {
		printf("PANDORA MPSS: %u: the IPA is not started (pandora_ipa=0 or pandora_ipa_off)\n", pandora_step);
	}
	if (pandora_option("modem_share_off")) {
		printf("PANDORA MPSS: %u: the buffer is not shared with the modem (modem_share_off)\n", pandora_step);
	} else if (!pandora_rmtfs_buffer_make() || !pandora_rmtfs_share(true)) {
		printf("PANDORA MPSS: THE MODEM GETS NO BUFFER FOR ITS FILES: it is started all the same, and will offer "
		    "little\n");
	}
	mp_rails(384);
	mp_mailbox_send("{class: image, res: load_state, name: modem, val: on}");
	if (pandora_pas_auth(mp_pas)) {
		printf("PANDORA MPSS: TrustZone refused the modem's image\n");
		return false;
	}
	mp_started = true;
	mp_t0 = mach_absolute_time();
	printf("PANDORA MPSS: the modem has been let out of reset; watching for its words for %u ms\n", wait_ms);
	for (unsigned waited = 0; waited < wait_ms; waited += 20) {
		mp_ipcc_poll();
		uint32_t words = mp_p2p_service();
		if (words & MP_SLAVE_FATAL) {
			printf("PANDORA MPSS: THE MODEM CRASHED: its words %#x after %llu ms\n", words, mp_ms(mp_t0));
			return false;
		}
		if (words & MP_SLAVE_READY) {
			printf("PANDORA MPSS: THE MODEM IS READY (%#x) %llu ms after the reset%s\n", words, mp_ms(mp_t0),
			    (words & MP_SLAVE_HANDOVER) ? ", and has handed over" : "");
			return true;
		}
		mp_sleep(20);
	}
	printf("PANDORA MPSS: the modem did not say it was ready in %u ms (its words %#x); doorbells SMP2P %u GLINK %u "
	    "other %u\n", wait_ms, mp_slave, mp_bells_smp2p, mp_bells_glink, mp_bells_other);
	return false;
}

/* ---- steps 9 and 10: GLINK ------------------------------------------------------------ */

static void
mp_gl_kick(void *ctx)
{
	(void)ctx;
	mp_wr(mp_ipcc, IPCC_SEND, (MP_CLIENT << 16) | MP_SIG_GLINK);
}

static bool
step_queues(void)
{
	uint32_t dsize = 0, was[4] = {0, 0, 0, 0};
	volatile uint8_t *old = mp_smem_item(MP_ITEM_GL_DESC, &dsize);
	if (old && dsize >= 16) {
		const volatile uint32_t *w = (const volatile uint32_t *)old;
		for (unsigned i = 0; i < 4; i++) {
			was[i] = w[i];
		}
		printf("PANDORA MPSS: GLINK descriptor from an earlier session: our FIFO tail %u head %u, theirs tail %u head "
		    "%u\n", was[0], was[1], was[2], was[3]);
	}
	/*
	 * Exists means attach, not failure.
	 *
	 * qcom_smem_alloc() returns QcomSmemExists when the item is already in the table, and it does
	 * not touch the payload in that case (QcomSmem.c:97-101 returns early).  This step used to
	 * treat that non-zero code as an error and bail out -- which made the whole attach path
	 * unreachable, because "the items are already there" is exactly the state attach is built on,
	 * and it also made a second boot in the same session fail at step 9 for the same reason.
	 */
	/*
	 * Existence is asked with mp_smem_item(), not with mp_smem_alloc()'s return code.
	 *
	 * The 0540 version expected qcom_smem_alloc() to answer QcomSmemExists for an item that is
	 * already there.  Ring 1795494675 shows it does not: step 1 had just printed
	 * "items there: 478:32 479:16384", and step 9 still said "allocated now" with err 0 -- the
	 * allocator walked past both items and rewrote their headers and payload.  For the GLINK
	 * descriptor that means zeroing the FIFO pointers of a session that may still be live.
	 * mp_smem_item() reads the same table step 1 read, so if it finds the item, the item is there
	 * and is used untouched.
	 */
	uint32_t dhave = 0, thave = 0;
	bool desc_kept = mp_smem_item(MP_ITEM_GL_DESC, &dhave) != NULL;
	bool tx_kept = mp_smem_item(MP_ITEM_GL_TX, &thave) != NULL;
	int err = 0;
	if (!desc_kept) {
		err = mp_smem_alloc(MP_ITEM_GL_DESC, 32);
	}
	if (!err && !tx_kept) {
		err = mp_smem_alloc(MP_ITEM_GL_TX, MP_GL_FIFO);
	}
	uint32_t tsize = 0;
	volatile uint8_t *desc = mp_smem_item(MP_ITEM_GL_DESC, &dsize), *txf = mp_smem_item(MP_ITEM_GL_TX, &tsize);
	printf("PANDORA MPSS: GLINK items %u (%u bytes, %s) %u (%u bytes, %s) -> %d\n", MP_ITEM_GL_DESC, dsize,
	    desc_kept ? "kept from the earlier session" : "allocated now", MP_ITEM_GL_TX, tsize,
	    tx_kept ? "kept" : "allocated now", err);
	if (err || !desc || !txf || dsize < 32) {
		return false;
	}
	volatile uint32_t *d = (volatile uint32_t *)desc;
	QcomGlinkFifo tx = {&d[1], &d[0], txf, tsize}, rx = {&d[3], &d[2], NULL, 0};
	qcom_glink_init(&mp_gl, tx, rx, mp_gl_kick, NULL);
	/*
	 * qcom_glink_init zeroes *tx.head and *rx.tail.  That is right when this boot is the one that
	 * creates the FIFOs, and wrong when they are being reused: d[0] is our write pointer and d[2] is
	 * the modem's write pointer into our FIFO, both of which the earlier session may well have moved.
	 * Clearing them would make the modem's tail disagree with our head and the link would look full
	 * or hand us stale bytes.  Put back exactly what was read above.
	 */
	if (desc_kept) {
		d[0] = was[0];
		d[2] = was[2];
		printf("PANDORA MPSS: FIFO pointers kept: our head %u, their tail %u (their head %u)\n",
		    was[0], was[2], was[3]);
	}
	mp_gl_on = true;
	return true;
}

static bool
step_link(void)
{
	if (!mp_gl_on) {
		printf("PANDORA MPSS: the queues are not there\n");
		return false;
	}
	if (!mp_gl.rx.data) {
		uint32_t size = 0;
		volatile uint8_t *rx = mp_smem_item(MP_ITEM_GL_RX, &size);
		if (!rx) {
			printf("PANDORA MPSS: the modem has not made its FIFO (item %u)\n", MP_ITEM_GL_RX);
			return false;
		}
		qcom_glink_set_rx(&mp_gl, rx, size);
		printf("PANDORA MPSS: GLINK item %u (%u bytes) there after %llu ms\n", MP_ITEM_GL_RX, size, mp_ms(mp_t0));
	}
	(void)qcom_glink_poll(&mp_gl);
	printf("PANDORA MPSS: GLINK version %s, messages in %u out %u data %u, opens nobody serves %u (%s)\n",
	    mp_gl.version_agreed ? "agreed" : "not agreed yet", mp_gl.rx_messages, mp_gl.tx_messages, mp_gl.rx_data,
	    mp_gl.unknown_opens, mp_gl.unknown_names);

	/*
	 * Our side of the router's channel (hakios.mpss.c:2607 glink_offer, then :3004 glink_send's
	 * neighbour glink_open). QcomGlink takes the open_now flag at creation, so the open is sent from
	 * here once the version is agreed -- before that the DSP would not understand it.
	 */
	if (!mp_qrtr_channel && mp_gl.version_agreed) {
		/*
		 * The DT's profile for the modem's IPCRTR edge: qcom,intents = <0x800 5 0x2000 3 0x4400 2>.
		 * Five small buffers matter: with one 17408-byte group every 2 KiB message from the modem
		 * consumed a whole intent and five of them exhausted the supply.
		 */
		static const QcomGlinkIntentGroup groups[] = {{0x800u, 5u}, {0x2000u, 3u}, {0x4400u, 2u}};
		const uint32_t bytes = 0x800u * 5u + 0x2000u * 3u + 0x4400u * 2u;

		if (mp_gl_storage == NULL) {
			mp_gl_storage = kalloc_data(bytes, Z_WAITOK | Z_ZERO);
		}
		if (mp_gl_storage == NULL) {
			printf("PANDORA MPSS: no memory for the router's intents (%u bytes)\n", bytes);
			return false;
		}
		static const QcomGlinkClient client = {mp_qrtr_state, mp_qrtr_receive};
		mp_qrtr_channel = qcom_glink_channel_intents(&mp_gl, MP_GL_CHANNEL, groups,
		    sizeof(groups) / sizeof(groups[0]), mp_gl_storage, &client, NULL, 1);
		printf("PANDORA MPSS: channel %s %s (%u intents: %u+%u+%u bytes)\n", MP_GL_CHANNEL,
		    mp_qrtr_channel != NULL ? "opened" : "NOT OPENED", 10u, 0x800u, 0x2000u, 0x4400u);
		if (mp_qrtr_channel == NULL) {
			return false;
		}
	}

	/*
	 * RMTFS, TFTP and servreg, on their own QRTR ports (HakiOS at :252, in the step that announces
	 * GLINK's version). They are what the modem's four file systems are served over, and what the
	 * modem reads its RF configuration from, so they must be up before NAS can register.
	 */
	if (pandora_rmtfs_start()) {
		printf("PANDORA MPSS: RMTFS on port %u, and the services published\n", pandora_our_servers[0].port);
	} else {
		printf("PANDORA MPSS: THE MODEM'S FILES ARE NOT SERVED: no RMTFS port\n");
	}

	/*
	 * The thread that keeps GLINK served and the doorbells answered while the system runs
	 * (hakios.mpss.c:3441 link_thread, started at :2528). Without it nothing polls, the modem's
	 * QRTR HELLO is never read, and RMTFS never answers a request.
	 */
	if (!mp_link_running) {
		thread_t thread;

		mp_link_stop = false;
		if (kernel_thread_start(mp_link_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("PANDORA MPSS: no thread for the link: the modem's services are not answered\n");
			return false;
		}
		thread_deallocate(thread);
		printf("PANDORA MPSS: the link's thread started\n");
	}
	return mp_gl.version_agreed != 0;
}

/*
 * Attach the QRTR client to a GLINK that is not the modem's.
 *
 * The ADSP's link is the one that already works on this phone, and its peer opens IPCRTR there while
 * nothing on this side serves it (ring 1795494675: "opens nobody serves ... IPCRTR").  Opening the same
 * channel on that link exercises exactly the code the modem path needs -- the grouped intents, the
 * QRTR hello, the service directory parse, the port table -- without touching the modem at all, which
 * is the thing the task book and the lane must not touch while there is no evidence for starting it.
 *
 * Caller owns the boot-arg gate; this only does the work.
 */
QcomGlinkChannel *
pandora_qrtr_attach(QcomGlink *gl, const char *name)
{
	static const QcomGlinkIntentGroup groups[] = {{0x800u, 5u}, {0x2000u, 3u}, {0x4400u, 2u}};
	static const QcomGlinkClient client = {mp_qrtr_state, mp_qrtr_receive};
	const uint32_t bytes = 0x800u * 5u + 0x2000u * 3u + 0x4400u * 2u;

	if (!gl || !name) {
		return NULL;
	}
	uint8_t *storage = kalloc_data(bytes, Z_WAITOK | Z_ZERO);
	if (!storage) {
		printf("PANDORA MPSS: no memory for %s's intents (%u bytes)\n", name, bytes);
		return NULL;
	}
	QcomGlinkChannel *c = qcom_glink_channel_intents(gl, name, groups, sizeof(groups) / sizeof(groups[0]),
	    storage, &client, NULL, 1);
	if (!c) {
		kfree_data(storage, bytes);
		printf("PANDORA MPSS: %s could not be opened on the other link\n", name);
		return NULL;
	}
	printf("PANDORA MPSS: %s opened on another subsystem's link, intents %u+%u+%u bytes\n", name, 0x800u,
	    0x2000u, 0x4400u);
	/* 0552: remember which link this channel lives on: the QRTR block sends through it. */
	mp_qrtr_attached_gl = gl;
	mp_qrtr_attached_channel = c;
	return c;
}

/* ---- the steps, and their thread ------------------------------------------------------- */

static bool
step_qrtr(void)
{
	/* The QRTR block (bsd/dev/pandora_qrtr.c) owns the port table; this proves the link carries it. */
	uint32_t listen = 3;
	(void)PE_parse_boot_argn("pandora_mpss_listen", &listen, sizeof(listen));
	printf("PANDORA MPSS: watching the link for %u s\n", listen);
	for (unsigned waited = 0; waited < listen * 1000; waited += 20) {
		mp_ipcc_poll();
		(void)mp_p2p_service();
		(void)qcom_glink_poll(&mp_gl);
		mp_sleep(20);
	}
	printf("PANDORA MPSS: GLINK after the watch: version %s, in %u out %u data %u, opens nobody serves %u (%s), "
	    "doorbells SMP2P %u GLINK %u\n", mp_gl.version_agreed ? "agreed" : "NOT AGREED", mp_gl.rx_messages,
	    mp_gl.tx_messages, mp_gl.rx_data, mp_gl.unknown_opens, mp_gl.unknown_names, mp_bells_smp2p, mp_bells_glink);
	/*
	 * The cell layer last, and only once the link has carried a datagram: it needs QRTR to reach
	 * DMS/NAS/WDS, and there is nothing for it to do before HELLO.  pandora_cell_start() has its
	 * own switches (pandora_cell=0 and the pandora_cell_* family, spec 10.6) and its own thread,
	 * so it returns at once; it is called here rather than from the link thread because that
	 * thread is what it will be polling through.
	 */
	if (!mp_cell_started && mp_gl.version_agreed) {
		mp_cell_started = true;
		if (pandora_cell_start() == 0) {
			printf("PANDORA MPSS: %u: the cell layer is running; en1 and the modem's services are its "
			    "business now\n", pandora_step);
		} else {
			printf("PANDORA MPSS: %u: THE CELL LAYER IS NOT RUNNING: the modem still answers, but there "
			    "is no en1 and no data\n", pandora_step);
		}
	}
	return mp_gl.version_agreed != 0;
}

/*
 * ---- QRTR's channel (bsd/dev/pandora_qrtr.c) ------------------------------------------------
 *
 * Everything of the router's channel that is GLINK's business is here: the channel object, the
 * intents it advertises, the callback that hands each frame to the QRTR block, and the thread that
 * keeps GLINK and the IPCC polls running while the system is up (hakios.mpss.c:3441 link_thread).
 */

/* A frame from the DSP on IPCRTR: one QRTR datagram (hakios.mpss.c:3476). */
static void
mp_qrtr_receive(void *context, QcomGlinkChannel *channel, const uint8_t *data, uint32_t length)
{
	(void)context;
	(void)channel;
	pandora_qrtr_input(data, length);
}

/* A channel came up, or went (hakios.mpss.c:3462). */
static void
mp_qrtr_state(void *context, QcomGlinkChannel *channel, int up)
{
	(void)context;
	printf("PANDORA MPSS: channel %s %s\n", channel->name, up ? "up" : "down");
	/*
	 * 0569: the service probe goes in here, at the channel's up edge, because this is the last
	 * point that runs before the HELLO and the directory the peer sends next: its lookups must
	 * already be in the router's table when those announcements are parsed.  With the attach ring
	 * stopping at step 10 this edge is reached and step_qrtr()'s pandora_cell_start() is not.
	 */
	if (up) {
		pandora_cell_qmi_probe();
	}
}

/* The link's thread: GLINK, the doorbells, the fresh lookups, and the modem's words (hakios.mpss.c:3441). */
static void
mp_link_thread(__unused void *parameter, __unused wait_result_t result)
{
	lck_mtx_lock(&mp_lock);
	pandora_qrtr_link_thread = current_thread();
	mp_link_running = true;
	lck_mtx_unlock(&mp_lock);
	printf("PANDORA MPSS: the link's thread is running\n");
	while (!mp_link_stop) {
		mp_ipcc_poll();
		(void)mp_p2p_service();
		(void)qcom_glink_poll(&mp_gl);
		pandora_qrtr_fresh();
		mp_sleep(20);
	}
	lck_mtx_lock(&mp_lock);
	mp_link_running = false;
	pandora_qrtr_link_thread = NULL;
	lck_mtx_unlock(&mp_lock);
	printf("PANDORA MPSS: the link's thread is over (GLINK in %u out %u data %u)\n", mp_gl.rx_messages,
	    mp_gl.tx_messages, mp_gl.rx_data);
	thread_terminate(current_thread());
}

/*
 * ---- the three calls the QRTR block makes into this file ------------------------------------
 *
 * The QRTR block is the source's, and it talks to GLINK through three calls it cannot make
 * itself because the channel belongs to this file (hakios.mpss.c:2591 CHANNEL_QRTR, :2625
 * glink_send, :3004 its open flag). These are those three, in the names the block uses.
 */
struct pandora_glink_channel *pandora_mpss_glink_channel(const char *name);
struct pandora_glink_channel *
pandora_mpss_glink_channel(const char *name)
{
	QcomGlinkChannel *channel = mp_qrtr_channel;

	if (name == NULL) {
		return NULL;
	}
	if (channel != NULL && channel->up && strcmp(channel->name, name) == 0) {
		return (struct pandora_glink_channel *)channel;
	}
	/*
	 * 0552: when step 10 failed there is no modem channel, and the only IPCRTR is the one
	 * pandora_qrtr_attach() opened on the ADSP's link.  The QRTR block asks by name and cannot
	 * tell the two links apart, so the attached channel stands in for the modem's.
	 */
	channel = mp_qrtr_attached_channel;
	if (channel != NULL && channel->up && strcmp(channel->name, name) == 0) {
		return (struct pandora_glink_channel *)channel;
	}
	return NULL;
}

int pandora_mpss_glink_send(struct pandora_glink_channel *channel, const void *data, uint32_t length);
int
pandora_mpss_glink_send(struct pandora_glink_channel *channel, const void *data, uint32_t length)
{
	/*
	 * 0552: a channel opened on another subsystem's link is sent on THAT link's gl.  Sending
	 * it through mp_gl wrote to the modem's FIFO, which this boot never created (step 10
	 * FAILED), so qcom_glink_send() returned argument error and the HELLO that came in on
	 * the ADSP was answered into nothing.
	 */
	if (channel != NULL && (QcomGlinkChannel *)channel == mp_qrtr_attached_channel &&
	    mp_qrtr_attached_gl != NULL) {
		return qcom_glink_send(mp_qrtr_attached_gl, (QcomGlinkChannel *)channel, data, length);
	}
	return qcom_glink_send(&mp_gl, (QcomGlinkChannel *)channel, data, length);
}

static bool (*const mp_steps[MP_STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_dtb, step_header, step_image, step_our_item, step_start,
	step_queues, step_link, step_qrtr,
};

static void
mp_steps_over(uint32_t done)
{
	lck_mtx_lock(&mp_lock);
	if (mp_started && done == mp_last_step && mp_keep) {
		printf("PANDORA MPSS: THE MODEM STAYS ON while the system runs\n");
	} else if (mp_started) {
		(void)pandora_pas_shutdown(MP_PAS);
		mp_started = false;
	}
	lck_mtx_unlock(&mp_lock);
}

/*
 * Attach instead of load.
 *
 * The lane's task book (UniXNU_Baseband_X85_SM8850_Lane_Handoff_2026-11-23.md, section 5 Phase 1 and
 * section 10) draws the line this file crossed: the first milestone is to observe a modem that is
 * ALREADY RUNNING -- "in the premise of not restarting, not reflashing and not modifying the X85/MPSS
 * firmware" -- and to build the AP<->modem IPC and QRTR discovery on top of that.  Section 7.1
 * forbids triggering modem crash/SSR as an early debugging tool, which is what PAS_SHUTDOWN was.
 *
 * So steps 4..6 and 8 (INIT_IMAGE for the DTB and the main image, the segment copy, and the
 * AUTH_AND_RESET that would start what we copied) are the reload path and are skipped in attach
 * mode.  Step 7 stays: writing our SMP2P "master-kernel" item and the GLINK marks is how this side
 * ANNOUNCES ITSELF to a modem that is already running -- it starts nothing, and without it the modem
 * never creates the FIFO step 10 waits for (ring 1795494675: "the modem has not made its FIFO
 * (item 480)", which is exactly what skipping the announcement produces).  What is kept is what
 * observes and what talks: the SMEM survey, the firmware identity, the mailbox, our item, the GLINK
 * queues, our side of the link, and QRTR.
 */
static void
mp_run_steps(void)
{
	uint32_t done = 0;
	for (uint32_t s = 1; s <= mp_last_step; s++) {
		pandora_step = s;
		if (mp_attach && ((s >= 4 && s <= 6) || s == 8)) {
			printf("PANDORA MPSS: step %u skipped (attach mode: no firmware is loaded or reset)\n", s);
			continue;
		}
		if (!mp_steps[s - 1]()) {
			printf("PANDORA MPSS: step %u FAILED; the steps after it are not attempted\n", s);
			break;
		}
		printf("PANDORA MPSS: step %u done\n", s);
		done = s;
	}
	mp_new_from = MP_STEPS + 1;
	mp_steps_over(done);
	printf("PANDORA MPSS: over after step %u\n", done);
	pandora_step = 0;
}

static void
mp_steps_thread(__unused void *parameter, __unused wait_result_t result)
{
	mp_run_steps();
	thread_terminate(current_thread());
}

static void
mp_whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	mp_run_steps();
	if (mp_started && mp_gl_on && mp_gl.version_agreed) {
		printf("PANDORA MPSS: THE MODEM IS UP AND LINKED, %llu ms after the kernel began on it\n", mp_ms(mp_t0));
	}
	thread_terminate(current_thread());
}

/* The windows both halves use. */
static int
mp_map_windows(void)
{
	if (mp_mapped) {
		return 0;
	}
	mp_qmp = mp_map(MP_QMP_PA, MP_QMP_SIZE, VM_WIMG_IO);
	mp_ipcc = mp_map(MP_IPCC_PA, MP_IPCC_SIZE, VM_WIMG_IO);
	mp_smem_va = mp_map(MP_SMEM_PA, MP_SMEM_SIZE, VM_WIMG_IO);
	uint32_t mutex_pa = MP_MUTEX_PA, mutex_lock = MP_MUTEX_LOCK;
	(void)PE_parse_boot_argn("pandora_mpss_mutex", &mutex_pa, sizeof(mutex_pa));
	(void)PE_parse_boot_argn("pandora_mpss_lock", &mutex_lock, sizeof(mutex_lock));
	mp_mutex_pa = mutex_pa;
	mp_mutex_off = mutex_lock * 4;
	mp_mutex = mp_map(mutex_pa, MP_MUTEX_SIZE, VM_WIMG_IO);
	if (!mp_qmp || !mp_ipcc || !mp_smem_va || !mp_mutex) {
		printf("PANDORA MPSS: windows not mapped (qmp %d ipcc %d smem %d mutex %d)\n", mp_qmp != 0,
		    mp_ipcc != 0, mp_smem_va != 0, mp_mutex != 0);
		return ENOMEM;
	}
	printf("PANDORA MPSS: TCSR mutex at %#x lock %u (word %#x + %#x)\n", mutex_pa, mutex_lock,
	    mutex_pa, mp_mutex_off);
	mp_smem.base = (volatile uint8_t *)mp_smem_va;
	mp_smem.size = MP_SMEM_SIZE;
	mp_mapped = true;
	return 0;
}

void pandora_mpss_stop(void);
void
pandora_mpss_stop(void)
{
	lck_mtx_lock(&mp_lock);
	mp_link_stop = true;
	pandora_rmtfs_stop();
	if (mp_started) {
		(void)pandora_pas_shutdown(MP_PAS);
		mp_started = false;
		printf("PANDORA MPSS: the modem is off\n");
	}
	lck_mtx_unlock(&mp_lock);
}

void pandora_mpss_quiesce(void);
void
pandora_mpss_quiesce(void)
{
	if (!mp_started) {
		return;
	}
	mp_leaving = true;
	mp_link_stop = true;
	pandora_rmtfs_stop();
	(void)pandora_pas_shutdown(MP_PAS);
}

/*
 * Boot-arg pandora_mpss: 1 brings the whole modem up on a thread beside the system's start;
 * pandora_mpss_step=N runs steps 1..N and stops, which is how each stage is proven on its own.
 */
void pandora_mpss_init(void);
void
pandora_mpss_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("pandora_mpss_step", &mp_last_step, sizeof(mp_last_step));
	(void)PE_parse_boot_argn("pandora_mpss_pas", &mp_pas, sizeof(mp_pas));
	(void)PE_parse_boot_argn("pandora_mpss_pas_dtb", &mp_pas_dtb, sizeof(mp_pas_dtb));
	bool whole = PE_parse_boot_argn("pandora_mpss", &on, sizeof(on)) && on == 1;
	{
		uint32_t attach = 0;
		mp_attach = PE_parse_boot_argn("pandora_mpss_attach", &attach, sizeof(attach)) && attach == 1;
	}
	/*
	 * Say which way this went, always.
	 *
	 * On 2026-11-21 two boots produced no modem line at all and there was no way to tell
	 * "the step argument never reached the kernel" from "the windows failed to map" from
	 * "the machine ran and did nothing" -- all three look like silence.  One line here makes
	 * the three distinguishable, and it costs nothing when the feature is off.
	 */
	if (mp_last_step == 0 && !whole) {
		printf("PANDORA MPSS: not started (pandora_mpss_step absent or 0, and pandora_mpss is "
		    "not 1); no modem work will be done this boot\n");
		return;
	}
	printf("PANDORA MPSS: asked for step %u%s%s\n", mp_last_step, whole ? " (whole stack)" : "",
	    mp_attach ? " ATTACH (steps 4-6 and 8 skipped: nothing is loaded or reset; step 7 announces us)" : "");
	if (mp_map_windows()) {
		return;
	}
	if (mp_last_step == 0) {
		mp_last_step = MP_STEPS;
		mp_keep = true;
		mp_pause_ms = 0;
		mp_new_from = MP_STEPS + 1;
		if (kernel_thread_start(mp_whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("PANDORA MPSS: no thread: the modem is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		printf("PANDORA MPSS: the modem is being brought up beside the system's start\n");
		return;
	}
	if (mp_last_step > MP_STEPS) {
		mp_last_step = MP_STEPS;
	}
	mp_keep = mp_option("pandora_mpss_keep");
	mp_new_from = mp_last_step;
	PE_parse_boot_argn("pandora_mpss_new", &mp_new_from, sizeof(mp_new_from));
	PE_parse_boot_argn("pandora_mpss_pause", &mp_pause_ms, sizeof(mp_pause_ms));
	printf("PANDORA MPSS: steps up to %u; those from %u on wait %u ms; PAS main %u, DTB %u\n",
	    mp_last_step, mp_new_from, mp_pause_ms, mp_pas, mp_pas_dtb);
	if (kernel_thread_start(mp_steps_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("PANDORA MPSS: no thread: the steps are not performed\n");
		return;
	}
	thread_deallocate(thread);
}
