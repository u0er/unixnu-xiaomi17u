/*
 * PANDORA: the modem's file systems for SM8850 "canoe" -- RMTFS, TFTP over QRTR, and the service
 * registry's locator (pd-mapper).
 *
 * This is one self-contained block of HakiOS's hakios.mpss.c, mechanically ported:
 *
 *   upstream-fetch/hakios/drivers/modem/hakios.mpss.c lines ~3490 - ~4700
 *     rmtfs_load, rmtfs_buffer_make, rmtfs_share, qmi_tlv, rmtfs_receive, qrtr_announce,
 *     qrtr_announce_all, rmtfs_start, rmtfs_stop, tftp_error, tftp_transfer_end,
 *     tftp_send_window, tftp_transfer_receive, tftp_file_of, tftp_receive, jsn_string,
 *     servreg_load, servreg_receive, with their structs, globals and constants.
 *
 * (The source block also forward-declares tftp_receive and servreg_receive, and reaches into the
 * IPA handshake's ipa_qmi_start/ipa_qmi_stop/ipa_host_port, which stay where they are; see the
 * "declared, not copied" list below.)
 *
 * What changed, and only this:
 *
 *   1. Every rmtfs_*, tftp_*, servreg_*, qmi_tlv, jsn_string and qrtr_announce* identifier, and
 *      every constant in the block, carries the pandora_/PANDORA_ prefix, so the block can be
 *      linked beside pandora_mpss.c and the other bsd/dev/qcom code.
 *   2. THE ONE LOGIC CHANGE -- the buffer's physical address. HakiOS's
 *
 *          #define RMTFS_BUFFER_PA_DEFAULT 0x9c700000ull
 *
 *      is a window into Redwood's reserved-memory cdsp@9c700000, and THAT REGION DOES NOT EXIST
 *      ON CANOE. Canoe reserves cdsp_region@9b500000+0x1900000 instead, and canoe's own
 *      /soc/qcom,rmtfs_sharedmem@0 node carries reg = <0x0 0x400000>, a placeholder that the
 *      bootloader patches at boot -- not a usable address in a local DTB. The driver relocates
 *      that node at boot, so the address must be an input, never a constant. On the observed
 *      device the live region is at 0xd3900000, size 0x400000, as /sys/class/uio/uio0/maps/map0
 *      reports it. Therefore:
 *
 *          modem_buffer       physical address of the buffer            REQUIRED
 *          modem_buffer_size  its size, default 0x400000 (4 MiB)        optional
 *
 *      With no modem_buffer the buffer is never mapped, the share call prints a diagnostic and
 *      returns false, and TrustZone is never handed a phantom range. Everything downstream
 *      (ALLOC_BUFF, the RW_IOVEC bounds check, page->size) uses the boot-arg size, so 4 MiB and
 *      HakiOS's 2.5 MiB both work as long as the size matches what the modem asks for.
 *      The substituted code is pandora_rmtfs_buffer_make() and the guard at the top of
 *      pandora_rmtfs_share(); both are marked "CANOE".
 *   3. Functions that pandora_mpss.c calls from its step machine are no longer static (see
 *      "exported" below), and the counters link_stop() prints are defined here.
 *
 * Everything else is byte-identical: the same QMI answer layout, the same QRTR announcement and
 * lookup-terminator behaviour, the same TFTP option parsing and OACK order, the same servreg TLV
 * build, the same tabs and the same comments. The log lines keep their "mpss:" prefix so this
 * file diffs cleanly against the source it came from.
 *
 * Not here, on purpose (declared as extern, not copied):
 *
 *   struct pandora_qrtr_port          the QRTR port (pandora_qrtr.h -- that header does not exist
 *                                     in the tree yet, so the struct is forward-declared below)
 *   pandora_mpss_qrtr_send()          qrtr_send(): one datagram to (node, port)
 *   pandora_qrtr_open/close()         qrtr_open()/qrtr_close()
 *   pandora_mpss_qrtr_out_packet()    qrtr_out_packet(): a control-port datagram
 *   pandora_our_servers[4]            our_servers[4] of hakios.mpss.c:3106, which the control port
 *                                     answers lookups from
 *   pandora_step, pandora_option, pandora_say, pandora_tell, pandora_announce, pandora_settle,
 *   pandora_sleep_ms, pandora_scm, pandora_root_file, pandora_ufs_read_partition,
 *   pandora_ipa_qmi_start/stop, pandora_ipa_host_port
 *                                     the step machine, the logging, the SCM call primitive, the
 *                                     firmware reader and the loader's UFS reader, all of which
 *                                     live in pandora_mpss.c / pandora_adsp.c
 *
 * Exported for pandora_mpss.c's steps (in HakiOS these were static because it was one file):
 *
 *   pandora_rmtfs_load()            step 2  (hakios.mpss.c:1171 declaration, :3586 definition)
 *   pandora_servreg_load()          step 2  (hakios.mpss.c:1172, :4557)
 *   pandora_rmtfs_buffer_make()     step 7  (hakios.mpss.c:3632, called at :2448)
 *   pandora_rmtfs_share()           step 7  (hakios.mpss.c:3659, called at :2448)
 *   pandora_rmtfs_start()           step 9  (hakios.mpss.c:3987, called at :252)
 *   pandora_rmtfs_stop()            shutdown (:4025)
 *   pandora_qrtr_announce()
 *   pandora_qrtr_announce_all()     the control port's NEW_SERVER path (:3955, :3969)
 */
#if defined(PANDORA)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <vm/memory_types.h>
#include <mach/vm_statistics.h>
#include <libkern/libkern.h>
#include "pandora_modem.h"
#include "pandora_part.h"

/* ---- the kernel's own facilities, as hakios.mpss.c declares them (:85-94) ---------------------------- */

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t kvtophys(vm_offset_t va);

/* ---- declared, not copied: what lives elsewhere in pandora_mpss.c ------------------------------------ */

/*
 * The QRTR port. hakios.mpss.c's struct hakios_qrtr_port (:3082) comes from sys/hakios.qrtr.h; on
 * this side it would be pandora_qrtr.h, which the build tree does not carry yet -- so it is
 * forward-declared, and only the calls below are made through it. When pandora_qrtr.h lands,
 * replace this forward declaration with the #include and delete these externs' prototypes in
 * favour of its own.
 */
struct pandora_qrtr_port;

/* qrtr_open(): a port of our node, and its callbacks (hakios.mpss.c:3356). */
extern struct pandora_qrtr_port *pandora_qrtr_open(void (*receive)(void *, uint32_t, uint32_t, const void *, size_t),
    void (*server)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), void *context);
/* qrtr_send(): one datagram to (node, port); 0, or an errno (:3376). */
extern int pandora_mpss_qrtr_send(struct pandora_qrtr_port *port, uint32_t node, uint32_t to, const void *data,
    size_t length);
/* qrtr_close(): no callback comes after this has returned (:3404). */
extern void pandora_qrtr_close(struct pandora_qrtr_port *port);
/*
 * A port's number -- its first field, `uint32_t number` (:3083), which rmtfs_start() publishes as
 * the service's port. The struct is incomplete in this file, so the field cannot be read through
 * it, and this is the only member this block touches. When pandora_qrtr.h lands: replace the four
 * calls below with `port->number` and delete this.
 */
extern uint32_t pandora_qrtr_port_number(const struct pandora_qrtr_port *port);
/* qrtr_out_packet(): one datagram of any type, the control port's included (:3114). */
extern int pandora_mpss_qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length);

/* QRTR's wire constants (:3067-3073); the names collided with pandora_qrtr.h's, so they are prefixed. */
#define PANDORA_QRTR_US                 1u
#define PANDORA_QRTR_CONTROL            0xfffffffeu     /* the control port */
#define PANDORA_QRTR_NEW_SERVER         4               /* enum QRTR_NEW_SERVER */

/* struct qrtr_control (:3077): a control-port message's command and its four words. */
struct pandora_qrtr_control {
	uint32_t command;
	uint32_t words[4];                      /* a server: service, instance, node, port */
};

/* our_servers[4] of hakios.mpss.c:3106: the services we publish, told of on hello and on lookup.
 * struct pandora_our_server and the array are declared in pandora_modem.h, because the control-port
 * handler in pandora_qrtr.c reads them too; the storage is here. */
struct pandora_our_server pandora_our_servers[4];

/* The step counter, option(), say()/tell()/announce(), settle(), the SCM call, the firmware read and
 * the raw partition read: defined in bsd/dev/pandora_mpss.c, declared in pandora_modem.h. */

/* (mpss.c's #define printf say, :180: the plain log; pandora_tell() goes to the loader's as well) */
#define printf pandora_say

/* ---- the modem's file systems: RMTFS, a service of ours on QRTR ----------------------------------- */

/*
 * The modem keeps its own files -- its settings, its calibration, what it has learnt of the
 * networks -- on four partitions of the phone's storage, which it cannot reach itself: the
 * application processor reads and writes them for it, through QMI service 14, "RMTFS" (Linux:
 * github.com/linux-msm/rmtfs, which this follows). Until that service is there the modem offers
 * nothing beyond SSCTL and its service registry (service 43 and 66: what the first run saw), and
 * waits. The modem opens a file by path (/boot/modem_fs1 and so on), asks for a buffer (2.5 MB
 * of memory both can reach: dt qcom,rmtfs_sharedmem@0; TrustZone is asked to let the modem into
 * it, as Linux's rmtfs_mem and Android's sharedmem do, and out again when it is shut down), and
 * then reads and writes sectors of 512 bytes through that buffer.
 *
 * Here the four partitions are read whole into memory of ours when the steps begin (the phone's
 * storage through the loader, hakios.ufs.c: ufs=2, which the ordinary run has), the modem is
 * served out of that, and what it writes goes into that memory and no further: the storage is
 * not written. The modem is content with that for a run; what it would have saved is lost when
 * the run ends, as the next run reads the partitions afresh.
 *
 * QRTR's name service is the application processor's job as well (Linux: net/qrtr/ns.c): the
 * modem is told of our service when it says hello and when it looks for one, with an empty
 * "new server" to end an answer to a lookup, as Linux ends it.
 */
#define PANDORA_RMTFS_SERVICE           14
#define PANDORA_RMTFS_VERSION           1
#define PANDORA_RMTFS_INSTANCE          0
#define PANDORA_RMTFS_SECTOR            512
/*
 * canoe: the size is an input now (boot-arg modem_buffer_size), and its default is the size canoe's
 * rmtfs_sharedmem@0 node claims and the observed device's live region has: 4 MiB, not HakiOS's
 * 0x280000. Both work; what matters is that it matches what the modem asks for in ALLOC_BUFF.
 */
#define PANDORA_RMTFS_BUFFER_SIZE_DEFAULT 0x400000u
#define PANDORA_RMTFS_BUFFER_SIZE_MAX   0x10000000u     /* (a mistyped boot argument must not zero 4 GB) */
#define PANDORA_RMTFS_OPEN              1
#define PANDORA_RMTFS_CLOSE             2
#define PANDORA_RMTFS_RW_IOVEC          3
#define PANDORA_RMTFS_ALLOC_BUFF        4
#define PANDORA_RMTFS_GET_DEV_ERROR     5
#define PANDORA_QMI_REQUEST             0
#define PANDORA_QMI_RESPONSE            2
#define PANDORA_QMI_RESULT_FAILURE      1
#define PANDORA_QMI_ERR_INTERNAL        1
#define PANDORA_QMI_ERR_MALFORMED       2
/* PANDORA_SCM_MP_ASSIGN, PANDORA_SCM_ASSIGN_ARGUMENTS, PANDORA_VMID_HLOS and
 * PANDORA_VMID_MSS_MSA come from pandora_modem.h, which pandora_mpss.c defines along with the
 * call itself. */
#define PANDORA_VMID_NAV                0x2b            /* the modem's navigation side; dt: qcom,vm-nav-path of qcom,rmtfs_sharedmem@0 */
#define PANDORA_VM_PERM_RW              6

static struct {
	const char *path, *partition;
	uint8_t *data;
	uint64_t size;
	bool open;
} pandora_rmtfs_files[4] = {
	{ "/boot/modem_fs1", "modemst1", NULL, 0, false },
	{ "/boot/modem_fs2", "modemst2", NULL, 0, false },
	{ "/boot/modem_fsc", "fsc",      NULL, 0, false },
	{ "/boot/modem_fsg", "fsg",      NULL, 0, false },
};
static struct pandora_qrtr_port *pandora_rmtfs_port;
static vm_offset_t pandora_rmtfs_buffer;        /* the buffer, as this kernel sees it; 0: none yet */
static volatile uint8_t *pandora_rmtfs_window;  /* ... and the uncached one it is used through */
static uint64_t pandora_rmtfs_buffer_pa;
static uint32_t pandora_rmtfs_buffer_size = PANDORA_RMTFS_BUFFER_SIZE_DEFAULT;  /* boot-arg modem_buffer_size */
static bool pandora_rmtfs_shared;               /* the modem has been let into it */

/* The counters link_stop() prints (hakios.mpss.c:3500-3504); its summary asks for these by name. */
uint32_t pandora_rmtfs_requests, pandora_rmtfs_reads, pandora_rmtfs_writes, pandora_rmtfs_sectors_read,
    pandora_rmtfs_sectors_written, pandora_rmtfs_refused;
uint32_t pandora_tftp_requests, pandora_tftp_served, pandora_tftp_refused, pandora_servreg_requests;

unsigned
pandora_rmtfs_load(void)
{
	unsigned loaded = 0;

	for (unsigned f = 0; f < 4; f++) {
		uint64_t size = 0;
		int error = pandora_ufs_read_partition(pandora_rmtfs_files[f].partition, 0, NULL, 0, &size);

		if (error != 0 || size == 0 || size > (64u << 20)) {
			printf("mpss: %u: the partition %s: %s (%d)\n", pandora_step, pandora_rmtfs_files[f].partition,
			    error == ENXIO ? "no storage to read it from (the loader was not asked for ufs=2)" : "not read", error);
			continue;
		}
		if (pandora_rmtfs_files[f].data == NULL || pandora_rmtfs_files[f].size != size) {
			if (pandora_rmtfs_files[f].data != NULL) {
				kfree_data(pandora_rmtfs_files[f].data, pandora_rmtfs_files[f].size);
			}
			pandora_rmtfs_files[f].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
			pandora_rmtfs_files[f].size = pandora_rmtfs_files[f].data == NULL ? 0 : size;
		}
		if (pandora_rmtfs_files[f].data == NULL) {
			printf("mpss: %u: no memory for %s (%llu bytes)\n", pandora_step, pandora_rmtfs_files[f].partition, size);
			continue;
		}
		error = pandora_ufs_read_partition(pandora_rmtfs_files[f].partition, 0, pandora_rmtfs_files[f].data, size, NULL);
		if (error != 0) {
			printf("mpss: %u: the partition %s: read error %d\n", pandora_step, pandora_rmtfs_files[f].partition, error);
			continue;
		}
		printf("mpss: %u: the partition %s (%s): %llu bytes read into memory of ours\n", pandora_step,
		    pandora_rmtfs_files[f].partition, pandora_rmtfs_files[f].path, size);
		loaded++;
	}
	return loaded;
}

/*
 * The buffer, once. The modem's requests carry addresses of 32 bits, so it has to be below 4 GB,
 * and the kernel's free memory there is not to be had in one piece of MBs; so it is a region the
 * bootloader has already reserved for it and that nothing of ours uses.
 *
 * CANOE -- the port's one logic change. HakiOS took the first 2.5 MB of the memory reserved for
 * the compute DSP (dt: reserved-memory cdsp@9c700000, 30 MB, no-map) and hardcoded it as
 *
 *      #define RMTFS_BUFFER_PA_DEFAULT 0x9c700000ull
 *
 * That window is Redwood's and DOES NOT EXIST on canoe (canoe reserves cdsp_region@9b500000 +
 * 0x1900000 instead). Canoe's own /soc/qcom,rmtfs_sharedmem@0 node is reg = <0x0 0x400000> -- a
 * placeholder the bootloader patches, so even the deployed DTB does not carry a usable address
 * until the relocating driver has run. On the observed device the live region is
 * 0xd3900000 + 0x400000, as /sys/class/uio/uio0/maps/map0 reports it. So the address is required
 * from the boot arguments and there is no default:
 *
 *      modem_buffer        0xd3900000      REQUIRED, physical, page-aligned
 *      modem_buffer_size   0x400000        default 0x400000 (4 MiB), a multiple of 8
 *
 * Without modem_buffer nothing is mapped, the diagnostic below says so, and pandora_rmtfs_share()
 * refuses -- TrustZone is never handed a range that is not memory.
 */
bool
pandora_rmtfs_buffer_make(void)
{
	uint64_t pa = 0;
	uint32_t size = PANDORA_RMTFS_BUFFER_SIZE_DEFAULT;

	if (pandora_rmtfs_window != NULL) {
		return true;
	}
	if (!PE_parse_boot_argn("modem_buffer", &pa, sizeof(pa)) || pa == 0) {
		printf("mpss: %u: THE MODEM GETS NO BUFFER: no boot-arg modem_buffer=<physical address>. Canoe's "
		    "rmtfs_sharedmem@0 reg is a bootloader placeholder (Redwood's cdsp window 0x9c700000 is not "
		    "memory here), so the address must be given: the live region is what "
		    "/sys/class/uio/uio0/maps/map0 calls rmtfs (observed: 0xd3900000, 0x400000)\n", pandora_step);
		return false;
	}
	(void)PE_parse_boot_argn("modem_buffer_size", &size, sizeof(size));   /* (optional: 4 MiB by default) */
	if ((pa & PAGE_MASK) != 0 || size < PAGE_SIZE || (size & 7) != 0 || size > PANDORA_RMTFS_BUFFER_SIZE_MAX) {
		printf("mpss: %u: THE MODEM GETS NO BUFFER: modem_buffer=%#llx modem_buffer_size=%#x is not a page-aligned "
		    "region of whole words (%u bytes at most)\n", pandora_step, pa, size, PANDORA_RMTFS_BUFFER_SIZE_MAX);
		return false;
	}
	pandora_rmtfs_buffer_pa = pa;
	pandora_rmtfs_buffer_size = size;
	pandora_rmtfs_window = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)pandora_rmtfs_buffer_pa,
	    pandora_rmtfs_buffer_size, VM_WIMG_WCOMB);
	if (pandora_rmtfs_window == NULL) {
		printf("mpss: %u: the modem's buffer at %#llx cannot be mapped\n", pandora_step, pandora_rmtfs_buffer_pa);
		return false;
	}
	pandora_rmtfs_buffer = (vm_offset_t)pandora_rmtfs_window;
	for (uint32_t i = 0; i < pandora_rmtfs_buffer_size; i += 8) {
		*(volatile uint64_t *)(pandora_rmtfs_window + i) = 0;
	}
	pandora_settle();
	printf("mpss: %u: the modem's buffer: %u bytes at %#llx (boot-arg modem_buffer / modem_buffer_size)\n",
	    pandora_step, pandora_rmtfs_buffer_size, pandora_rmtfs_buffer_pa);
	return true;
}

/*
 * TrustZone asked to let the modem into the buffer (Linux's qcom_scm_assign_mem(): the memory, who
 * has it now, who is to have it and how), or, with `in` false, out of it again.
 */
bool
pandora_rmtfs_share(bool in)
{
	struct {
		uint64_t address, size;                 /* +0: the memory */
		uint64_t pad0[6];
		uint32_t sources[3];                    /* +64: who has it */
		uint32_t pad1[13];
		struct {                                /* +128: who is to have it */
			uint32_t vmid, permission;
			uint64_t context;
			uint32_t context_size, unused;
		} destinations[3];
		uint8_t pad2[40];
		uint64_t more[7];                       /* +240: the arguments beyond the registers */
	} *page;
	vm_offset_t memory = 0;
	uint64_t answer = ~0ull, pa;
	unsigned sources, destinations;
	int32_t result;

	/*
	 * CANOE: with no buffer there is nothing to assign, and saying so is the point of the change --
	 * a false returned in silence here reads, in a log, exactly like a TrustZone refusal.
	 */
	if (pandora_rmtfs_buffer == 0 || pandora_rmtfs_window == NULL) {
		printf("mpss: %u: TRUSTZONE IS NOT ASKED TO %s: the modem's buffer has not been made (no boot-arg "
		    "modem_buffer=<physical address>); RMTFS cannot serve its files\n", pandora_step,
		    in ? "TAKE THE BUFFER IN" : "GIVE THE BUFFER BACK");
		return false;
	}
	if (pandora_rmtfs_shared == in) {
		return true;
	}
	if (kmem_alloc(kernel_map, &memory, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return false;
	}
	page = (void *)memory;
	page->address = pandora_rmtfs_buffer_pa;
	page->size = pandora_rmtfs_buffer_size;
	if (in) {
		page->sources[0] = PANDORA_VMID_HLOS;
		sources = 1;
		page->destinations[0].vmid = PANDORA_VMID_HLOS;
		page->destinations[0].permission = PANDORA_VM_PERM_RW;
		page->destinations[1].vmid = PANDORA_VMID_MSS_MSA;
		page->destinations[1].permission = PANDORA_VM_PERM_RW;
		page->destinations[2].vmid = PANDORA_VMID_NAV;
		page->destinations[2].permission = PANDORA_VM_PERM_RW;
		destinations = pandora_option("modem_no_nav") ? 2 : 3;
	} else {
		page->sources[0] = PANDORA_VMID_HLOS;
		page->sources[1] = PANDORA_VMID_MSS_MSA;
		page->sources[2] = PANDORA_VMID_NAV;
		sources = pandora_option("modem_no_nav") ? 2 : 3;
		page->destinations[0].vmid = PANDORA_VMID_HLOS;
		page->destinations[0].permission = PANDORA_VM_PERM_RW;
		destinations = 1;
	}
	pa = kvtophys(memory);
	page->more[0] = sources * 4;                                    /* argument 3: the size of the sources */
	page->more[1] = pa + 128;                                       /* 4: the destinations */
	page->more[2] = destinations * sizeof(page->destinations[0]);   /* 5: their size */
	page->more[3] = 0;                                              /* 6: spare */
	for (vm_offset_t line = memory; line < memory + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	pandora_settle();
	pandora_announce(in ? "ask TrustZone to let the modem into our buffer for its files (the memory assigned to HLOS and MSS, both "
	    "read and write)" : "ask TrustZone to take the buffer back from the modem (assigned to HLOS alone)");
	result = pandora_scm(in ? "to share the buffer with the modem" : "to take the buffer back", PANDORA_SCM_MP_ASSIGN,
	    PANDORA_SCM_ASSIGN_ARGUMENTS, pa, 16, pa + 64, pa + 240, &answer);
	kmem_free(kernel_map, memory, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT %s: the call returns %d, its answer is %#llx\n", pandora_step, in ? "SHARE THE BUFFER" :
		    "TAKE THE BUFFER BACK", result, answer);
		return false;
	}
	pandora_rmtfs_shared = in;
	printf("mpss: %u: %s\n", pandora_step, in ? "THE MODEM MAY USE THE BUFFER" : "the buffer is ours alone again");
	if (in && pandora_option("modem_share_test")) {
		/* (an experiment: is the buffer still ours to write, now that it is shared? said aloud before and after) */
		pandora_tell("mpss: %u: about to write a word into the shared buffer at %#llx, and read it back\n", pandora_step,
		    pandora_rmtfs_buffer_pa + 0x200);
		*(volatile uint32_t *)(pandora_rmtfs_window + 0x200) = 0x52545346;
		pandora_settle();
		pandora_tell("mpss: %u: the shared buffer takes our write: it reads %#x\n", pandora_step,
		    *(volatile uint32_t *)(pandora_rmtfs_window + 0x200));
	}
	return true;
}

/* A TLV of a QMI message: its value and length, or NULL. */
static const uint8_t *
pandora_qmi_tlv(const uint8_t *m, size_t length, uint8_t type, uint16_t *size)
{
	for (size_t at = 7; at + 3 <= length;) {
		uint16_t n = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (at + 3 + n > length) {
			return NULL;
		}
		if (m[at] == type) {
			*size = n;
			return m + at + 3;
		}
		at += 3 + n;
	}
	return NULL;
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | p[3] << 24);
}

/* The modem's request for its files: answered, the one TLV the answer carries besides the result made here. From the link's thread. */
static void
pandora_rmtfs_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *value;
	uint8_t answer[64], *tlv;
	uint16_t message, size = 0, result = 0, error = 0, extra = 0;
	unsigned file = 4;

	if (length < 7 || m[0] != PANDORA_QMI_REQUEST) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	pandora_rmtfs_requests++;
	bzero(answer, sizeof(answer));
	answer[0] = PANDORA_QMI_RESPONSE;
	answer[1] = m[1];
	answer[2] = m[2];
	answer[3] = m[3];
	answer[4] = m[4];
	tlv = answer + 7 + 7;                   /* (the result TLV, 7 bytes, comes first) */
	switch (message) {
	case PANDORA_RMTFS_OPEN:
		/* (the path: the TLV's value is the string itself, with no length in front -- the modem sends it so) */
		value = pandora_qmi_tlv(m, length, 1, &size);
		for (unsigned f = 0; value != NULL && f < 4; f++) {
			if (size == strlen(pandora_rmtfs_files[f].path) && memcmp(value, pandora_rmtfs_files[f].path, size) == 0) {
				file = f;
			}
		}
		if (file == 4 || pandora_rmtfs_files[file].data == NULL) {
			printf("mpss: rmtfs: the modem opens \"%.*s\": NOT HERE\n", value != NULL ? (int)(size < 64 ? size : 64) : 0,
			    value != NULL ? (const char *)value : "");
			result = PANDORA_QMI_RESULT_FAILURE;
			error = PANDORA_QMI_ERR_INTERNAL;
			pandora_rmtfs_refused++;
			break;
		}
		pandora_rmtfs_files[file].open = true;
		printf("mpss: rmtfs: the modem opens %s (%s, %llu bytes): caller %u\n", pandora_rmtfs_files[file].path,
		    pandora_rmtfs_files[file].partition, pandora_rmtfs_files[file].size, file + 1);
		tlv[0] = 0x10;                  /* the caller's id: the file's number plus one */
		tlv[1] = 4;
		tlv[2] = 0;
		tlv[3] = (uint8_t)(file + 1);
		extra = 7;
		break;
	case PANDORA_RMTFS_CLOSE:
		value = pandora_qmi_tlv(m, length, 1, &size);
		file = value != NULL && size == 4 && le32(value) >= 1 && le32(value) <= 4 ? le32(value) - 1 : 4;
		if (file < 4) {
			pandora_rmtfs_files[file].open = false;
			printf("mpss: rmtfs: the modem closes %s\n", pandora_rmtfs_files[file].path);
		}
		break;
	case PANDORA_RMTFS_ALLOC_BUFF:
		value = pandora_qmi_tlv(m, length, 2, &size);
		if (value == NULL || size != 4 || le32(value) > pandora_rmtfs_buffer_size || pandora_rmtfs_buffer == 0 ||
		    !pandora_rmtfs_shared) {
			printf("mpss: rmtfs: the modem asks for a buffer of %u bytes: NOT GIVEN (ours is %u, %s)\n", value != NULL && size == 4 ?
			    le32(value) : 0, pandora_rmtfs_buffer_size, pandora_rmtfs_shared ? "shared" : "NOT SHARED");
			result = PANDORA_QMI_RESULT_FAILURE;
			error = PANDORA_QMI_ERR_INTERNAL;
			pandora_rmtfs_refused++;
			break;
		}
		pandora_tell("mpss: rmtfs: the modem asks for a buffer of %u bytes: given ours at %#llx\n", le32(value),
		    pandora_rmtfs_buffer_pa);
		tlv[0] = 0x10;
		tlv[1] = 8;
		tlv[2] = 0;
		for (unsigned b = 0; b < 8; b++) {
			tlv[3 + b] = (uint8_t)(pandora_rmtfs_buffer_pa >> (8 * b));
		}
		extra = 11;
		break;
	case PANDORA_RMTFS_RW_IOVEC: {
		const uint8_t *direction = pandora_qmi_tlv(m, length, 2, &size), *entries;
		uint16_t direction_size = size, entries_size = 0;
		bool write;
		unsigned count;

		value = pandora_qmi_tlv(m, length, 1, &size);
		entries = pandora_qmi_tlv(m, length, 3, &entries_size);
		file = value != NULL && size == 4 && le32(value) >= 1 && le32(value) <= 4 ? le32(value) - 1 : 4;
		if (file == 4 || !pandora_rmtfs_files[file].open || direction == NULL || direction_size != 1 || entries == NULL ||
		    entries_size < 1 || entries_size != 1 + 12 * entries[0] || pandora_rmtfs_window == NULL) {
			result = PANDORA_QMI_RESULT_FAILURE;
			error = PANDORA_QMI_ERR_MALFORMED;
			pandora_rmtfs_refused++;
			break;
		}
		write = direction[0] != 0;
		count = entries[0];
		{
			/* (an experiment: the first request waited on, said aloud before and after, for the log to catch what follows) */
			static bool first = true;
			uint32_t delay = 0;

			if (first && PE_parse_boot_argn("modem_rmtfs_delay", &delay, sizeof(delay)) && delay != 0) {
				pandora_tell("mpss: rmtfs: the modem's first request (%s %u pieces of %s, from sector %u, %u sectors, to %#x): waiting %u s "
				    "before it is served\n", write ? "write" : "read", count, pandora_rmtfs_files[file].partition,
				    le32(entries + 1), le32(entries + 9), le32(entries + 5), delay);
				for (uint32_t ms = 0; ms < delay * 1000; ms++) {
					pandora_sleep_ms(1);
				}
				pandora_tell("mpss: rmtfs: serving it now\n");
			}
			first = false;
		}
		if (pandora_option("modem_rmtfs_rw_off")) {
			/* (an experiment: the modem is told no, and the buffer is not touched from here) */
			printf("mpss: rmtfs: the modem %s %u pieces of %s: REFUSED (modem_rmtfs_rw_off)\n", write ? "writes" : "reads", count,
			    pandora_rmtfs_files[file].partition);
			result = PANDORA_QMI_RESULT_FAILURE;
			error = PANDORA_QMI_ERR_INTERNAL;
			pandora_rmtfs_refused++;
			break;
		}
		for (unsigned e = 0; e < count && result == 0; e++) {
			uint64_t sector = le32(entries + 1 + 12 * e), physical = le32(entries + 5 + 12 * e), sectors = le32(entries + 9 + 12 * e);
			uint64_t bytes = sectors * PANDORA_RMTFS_SECTOR;

			if (physical < pandora_rmtfs_buffer_pa || physical - pandora_rmtfs_buffer_pa + bytes > pandora_rmtfs_buffer_size ||
			    sector * PANDORA_RMTFS_SECTOR + bytes > pandora_rmtfs_files[file].size) {
				printf("mpss: rmtfs: %s %llu sectors from %llu of %s at %#llx: OUTSIDE THE FILE OR THE BUFFER\n", write ? "write" :
				    "read", sectors, sector, pandora_rmtfs_files[file].partition, physical);
				result = PANDORA_QMI_RESULT_FAILURE;
				error = PANDORA_QMI_ERR_MALFORMED;
				pandora_rmtfs_refused++;
				break;
			}
			if (write) {
				for (uint64_t i = 0; i < bytes; i++) {
					pandora_rmtfs_files[file].data[sector * PANDORA_RMTFS_SECTOR + i] =
					    pandora_rmtfs_window[physical - pandora_rmtfs_buffer_pa + i];
				}
				pandora_rmtfs_sectors_written += sectors;
			} else {
				for (uint64_t i = 0; i < bytes; i++) {
					pandora_rmtfs_window[physical - pandora_rmtfs_buffer_pa + i] =
					    pandora_rmtfs_files[file].data[sector * PANDORA_RMTFS_SECTOR + i];
				}
				pandora_rmtfs_sectors_read += sectors;
			}
		}
		pandora_settle();
		if (pandora_option("modem_rmtfs_rw_fake")) {
			/* (an experiment: the buffer is filled as asked, but the modem is told no: does the filling alone end the run?) */
			pandora_tell("mpss: rmtfs: the buffer is filled for the modem's %s of %s, and it is told NO (modem_rmtfs_rw_fake)\n",
			    write ? "write" : "read", pandora_rmtfs_files[file].partition);
			result = PANDORA_QMI_RESULT_FAILURE;
			error = PANDORA_QMI_ERR_INTERNAL;
			break;
		}
		pandora_rmtfs_reads += !write;
		pandora_rmtfs_writes += write;
		if (pandora_rmtfs_reads + pandora_rmtfs_writes <= 12) {
			pandora_tell("mpss: rmtfs: the modem %s %u pieces of %s%s: served\n", write ? "writes" : "reads", count,
			    pandora_rmtfs_files[file].partition, write ? " (kept in memory, not on the storage)" : "");
		}
		break;
	}
	case PANDORA_RMTFS_GET_DEV_ERROR:
		tlv[0] = 0x10;                  /* the device's error status: none */
		tlv[1] = 1;
		tlv[2] = 0;
		tlv[3] = 0;
		extra = 4;
		break;
	default:
		printf("mpss: rmtfs: a request this does not know (%#x, %zu bytes)\n", message, length);
		result = PANDORA_QMI_RESULT_FAILURE;
		error = PANDORA_QMI_ERR_MALFORMED;
		break;
	}
	answer[5] = (uint8_t)(7 + extra);
	answer[6] = (uint8_t)((7 + extra) >> 8);
	answer[7] = 2;                          /* the result TLV */
	answer[8] = 4;
	answer[9] = 0;
	answer[10] = (uint8_t)result;
	answer[11] = (uint8_t)(result >> 8);
	answer[12] = (uint8_t)error;
	answer[13] = (uint8_t)(error >> 8);
	if (pandora_rmtfs_port != NULL) {
		int sent = pandora_mpss_qrtr_send(pandora_rmtfs_port, node, port, answer, 7 + 7 + extra);

		if (sent != 0) {
			printf("mpss: rmtfs: the answer to %#x is NOT SENT (%d)\n", message, sent);
		}
	}
}

/* Our service announced to a node (its control port): a "new server", or the empty one that ends an answer to a lookup. */
void
pandora_qrtr_announce(uint32_t node, unsigned server, bool end)
{
	struct pandora_qrtr_control packet = { .command = PANDORA_QRTR_NEW_SERVER };

	if (!end) {
		packet.words[0] = pandora_our_servers[server].service;
		packet.words[1] = pandora_our_servers[server].instance;
		packet.words[2] = PANDORA_QRTR_US;
		packet.words[3] = pandora_our_servers[server].port;
	}
	pandora_mpss_qrtr_out_packet(PANDORA_QRTR_NEW_SERVER, PANDORA_QRTR_CONTROL, node, PANDORA_QRTR_CONTROL, &packet,
	    sizeof(packet));
}

void
pandora_qrtr_announce_all(uint32_t node)
{
	for (unsigned i = 0; i < sizeof(pandora_our_servers) / sizeof(pandora_our_servers[0]); i++) {
		if (pandora_our_servers[i].port != 0) {
			pandora_qrtr_announce(node, i, false);
		}
	}
}

static void pandora_tftp_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static void pandora_servreg_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static struct pandora_qrtr_port *pandora_tftp_port, *pandora_servreg_port;

/* The port, and the service on it; the partitions are read in step 2, the buffer shared in step 7. */
bool
pandora_rmtfs_start(void)
{
	if (pandora_rmtfs_port == NULL) {
		pandora_rmtfs_port = pandora_qrtr_open(pandora_rmtfs_receive, NULL, NULL);
	}
	if (pandora_rmtfs_port == NULL) {
		return false;
	}
	pandora_our_servers[0].service = PANDORA_RMTFS_SERVICE;
	pandora_our_servers[0].instance = PANDORA_RMTFS_VERSION | PANDORA_RMTFS_INSTANCE << 8;
	pandora_our_servers[0].port = pandora_qrtr_port_number(pandora_rmtfs_port);
	if (!pandora_option("modem_no_tftp")) {
		if (pandora_tftp_port == NULL) {
			pandora_tftp_port = pandora_qrtr_open(pandora_tftp_receive, NULL, NULL);
		}
		if (pandora_tftp_port != NULL) {
			pandora_our_servers[1].service = 4096;          /* TQFTP (below) */
			pandora_our_servers[1].instance = 1;
			pandora_our_servers[1].port = pandora_qrtr_port_number(pandora_tftp_port);
		}
		if (pandora_servreg_port == NULL) {
			pandora_servreg_port = pandora_qrtr_open(pandora_servreg_receive, NULL, NULL);
		}
		if (pandora_servreg_port != NULL) {
			pandora_our_servers[2].service = 64;            /* the service registry's locator (below) */
			pandora_our_servers[2].instance = 257;
			pandora_our_servers[2].port = pandora_qrtr_port_number(pandora_servreg_port);
		}
		if (pandora_ipa_qmi_start()) {
			pandora_our_servers[3].service = 0x31;          /* the IPA's host service (below) */
			pandora_our_servers[3].instance = 0x101;
			pandora_our_servers[3].port = pandora_qrtr_port_number(pandora_ipa_host_port);
		}
	}
	return true;
}

void
pandora_rmtfs_stop(void)
{
	for (unsigned i = 0; i < sizeof(pandora_our_servers) / sizeof(pandora_our_servers[0]); i++) {
		pandora_our_servers[i].port = 0;
	}
	if (pandora_rmtfs_port != NULL) {
		pandora_qrtr_close(pandora_rmtfs_port);
		pandora_rmtfs_port = NULL;
	}
	if (pandora_tftp_port != NULL) {
		pandora_qrtr_close(pandora_tftp_port);
		pandora_tftp_port = NULL;
	}
	if (pandora_servreg_port != NULL) {
		pandora_qrtr_close(pandora_servreg_port);
		pandora_servreg_port = NULL;
	}
	pandora_ipa_qmi_stop();
	for (unsigned f = 0; f < 4; f++) {
		pandora_rmtfs_files[f].open = false;
	}
}

/* ---- TFTP over QRTR: the modem's files of configuration (tqftpserv) --------------------------------- */

/*
 * Besides its file systems, the modem reads files of its firmware partition -- the carrier
 * configurations (mcfg), shared objects -- through TFTP carried in QRTR datagrams, from a
 * service numbered 4096 that Linux's tqftpserv and Android's provide; until it has them it
 * stays offline ("device not ready" to every request to go online). Here the partition's
 * directory image/ is in the system image under /fw/image (userland/build.sh: fw-modem/image,
 * pulled from the phone's /vendor/firmware_mnt/image), and served read-only: a read request
 * names a file as /readonly/firmware/image/..., its options (RFC 2347: blksize, tsize, timeoutms;
 * Qualcomm's wsize, a window of blocks sent without waiting, rsize, how much of the file, and
 * seek, from where) are answered in an OACK, and the blocks go from a port of ours opened for the
 * transfer, as TFTP wants. Writes (/readwrite/...) are refused: nothing of the modem's is kept
 * here between runs.
 */
#define PANDORA_TQFTP_SERVICE           4096
#define PANDORA_TQFTP_INSTANCE          1               /* version 1, instance 0 */
#define PANDORA_TFTP_RRQ                1
#define PANDORA_TFTP_WRQ                2
#define PANDORA_TFTP_DATA               3
#define PANDORA_TFTP_ACK                4
#define PANDORA_TFTP_ERROR              5
#define PANDORA_TFTP_OACK               6
#define PANDORA_TFTP_ENOENT             1
#define PANDORA_TFTP_EACCESS            2
#define PANDORA_TFTP_EBADOP             4
#define PANDORA_TFTP_END_OF_TRANSFER    9
#define PANDORA_TFTP_MAX_BLOCK          8000            /* a datagram of ours holds 8192; the modem's intents 0x4400 */
#define PANDORA_TFTP_MAX_WINDOW         4

struct pandora_tftp_transfer {
	struct pandora_qrtr_port *port;
	uint32_t node, peer;
	const uint8_t *data;                    /* a read: the file, whole, in memory of ours (pandora_root_file(), or pandora_tftp_files) */
	uint64_t size;
	uint32_t blksize, wsize, rsize, seek;
	uint32_t sent;                          /* blocks sent so far */
	bool done, writing, borrowed;           /* borrowed: data is a pandora_tftp_files entry's, not to be freed */
	uint8_t *written;                       /* a write: what has come, up to PANDORA_TFTP_WRITE_MAX */
	uint32_t written_size, expected;
	char name[96];
};
static struct pandora_tftp_transfer pandora_tftp_transfers[4];

/* What the modem writes, kept for the run (it reads some of it back); not on the storage. */
#define PANDORA_TFTP_WRITE_MAX          (1u << 20)
static struct {
	char name[96];
	uint8_t *data;
	uint32_t size;
} pandora_tftp_files[8];

static void
pandora_tftp_error(struct pandora_qrtr_port *from, uint32_t node, uint32_t port, uint16_t code, const char *text)
{
	uint8_t packet[64];
	size_t n = strlen(text) + 1;

	if (n > sizeof(packet) - 4) {
		n = sizeof(packet) - 4;
	}
	packet[0] = 0;
	packet[1] = PANDORA_TFTP_ERROR;
	packet[2] = (uint8_t)(code >> 8);
	packet[3] = (uint8_t)code;
	memcpy(packet + 4, text, n);
	packet[4 + n - 1] = 0;
	pandora_mpss_qrtr_send(from, node, port, packet, 4 + n);
}

static void
pandora_tftp_transfer_end(struct pandora_tftp_transfer *t)
{
	if (t->data != NULL && !t->borrowed) {
		uint8_t *data = __DECONST(uint8_t *, t->data);

		kfree_data(data, t->size);
	}
	t->data = NULL;
	if (t->written != NULL) {
		kfree_data(t->written, PANDORA_TFTP_WRITE_MAX);
		t->written = NULL;
	}
	if (t->port != NULL) {
		pandora_qrtr_close(t->port);
		t->port = NULL;
	}
	t->done = true;
}

/* Blocks `from` + 1 onward, a window of them: TFTP's blocks are numbered from 1. */
static void
pandora_tftp_send_window(struct pandora_tftp_transfer *t, uint32_t from)
{
	uint8_t *packet = kalloc_data(t->blksize + 4, Z_WAITOK);

	if (packet == NULL) {
		return;
	}
	for (uint32_t w = 0; w < t->wsize; w++) {
		uint32_t block = from + 1 + w;
		uint64_t offset = (uint64_t)t->seek + (uint64_t)(block - 1) * t->blksize;
		uint32_t n = offset >= t->size ? 0 : (uint32_t)(t->size - offset < t->blksize ? t->size - offset : t->blksize);

		if (t->rsize != 0 && (uint64_t)(block - 1) * t->blksize >= t->rsize) {
			break;                          /* (as much as was asked for has gone) */
		}
		if (t->rsize != 0 && (uint64_t)block * t->blksize > t->rsize) {
			uint32_t left = (uint32_t)(t->rsize - (uint64_t)(block - 1) * t->blksize);

			n = left < n ? left : n;        /* (as much as was asked for, and no more than the file has) */
		}
		packet[0] = 0;
		packet[1] = PANDORA_TFTP_DATA;
		packet[2] = (uint8_t)(block >> 8);
		packet[3] = (uint8_t)block;
		if (n != 0) {
			memcpy(packet + 4, t->data + offset, n);
		}
		if (pandora_mpss_qrtr_send(t->port, t->node, t->peer, packet, 4 + n) != 0) {
			break;
		}
		t->sent = block;
		if (n < t->blksize) {
			break;                          /* the last block */
		}
	}
	kfree_data(packet, t->blksize + 4);
}

/* What the modem says to a transfer's port: acknowledgements, or an error that ends it. From the link's thread. */
static void
pandora_tftp_transfer_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct pandora_tftp_transfer *t = context;
	const uint8_t *m = data;
	uint16_t opcode, block;

	if (t->done || node != t->node || port != t->peer || length < 4) {
		return;
	}
	opcode = (uint16_t)(m[0] << 8 | m[1]);
	block = (uint16_t)(m[2] << 8 | m[3]);
	if (t->writing && opcode == PANDORA_TFTP_DATA) {
		uint32_t n = (uint32_t)(length - 4);
		uint8_t ack[4] = { 0, PANDORA_TFTP_ACK, (uint8_t)(block >> 8), (uint8_t)block };

		if (block != t->expected) {
			pandora_tftp_error(t->port, node, port, PANDORA_TFTP_EBADOP, "block out of sequence");
			pandora_tftp_transfer_end(t);
			return;
		}
		if (t->written_size + n > PANDORA_TFTP_WRITE_MAX) {
			pandora_tftp_error(t->port, node, port, 3, "too much");
			pandora_tftp_transfer_end(t);
			return;
		}
		memcpy(t->written + t->written_size, m + 4, n);
		t->written_size += n;
		t->expected++;
		if (block % t->wsize == 0 || n < t->blksize) {
			pandora_mpss_qrtr_send(t->port, node, port, ack, sizeof(ack));
		}
		if (n < t->blksize) {
			/* the last block: the file is kept, under its name, for the run */
			unsigned f, free_slot = 8;

			for (f = 0; f < 8; f++) {
				if (pandora_tftp_files[f].data != NULL && strcmp(pandora_tftp_files[f].name, t->name) == 0) {
					break;
				}
				if (pandora_tftp_files[f].data == NULL && free_slot == 8) {
					free_slot = f;
				}
			}
			if (f == 8) {
				f = free_slot;
			}
			if (f < 8) {
				if (pandora_tftp_files[f].data != NULL) {
					kfree_data(pandora_tftp_files[f].data, pandora_tftp_files[f].size);
				}
				pandora_tftp_files[f].data = kalloc_data(t->written_size ? t->written_size : 1, Z_WAITOK);
				if (pandora_tftp_files[f].data != NULL) {
					memcpy(pandora_tftp_files[f].data, t->written, t->written_size);
					pandora_tftp_files[f].size = t->written_size;
					strlcpy(pandora_tftp_files[f].name, t->name, sizeof(pandora_tftp_files[f].name));
				}
			}
			printf("mpss: tftp: the modem has written \"%s\": %u bytes, kept%s\n", t->name, t->written_size, f < 8 ? "" :
			    " NOWHERE (no room)");
			pandora_tftp_served++;
			pandora_tftp_transfer_end(t);
		}
		return;
	}
	if (opcode == PANDORA_TFTP_ERROR) {
		if (block != PANDORA_TFTP_END_OF_TRANSFER) {
			printf("mpss: tftp: %s: the modem ends the transfer with error %u \"%.*s\"\n", t->name, block, (int)(length - 4), m + 4);
		}
		pandora_tftp_transfer_end(t);
		return;
	}
	if (opcode != PANDORA_TFTP_ACK) {
		pandora_tftp_error(t->port, node, port, PANDORA_TFTP_EBADOP, "expected ACK");
		pandora_tftp_transfer_end(t);
		return;
	}
	if ((uint64_t)t->seek + (uint64_t)block * t->blksize >= t->size || (t->rsize != 0 && (uint64_t)block * t->blksize >= t->rsize)) {
		/* the acknowledged block was the last: over */
		pandora_tftp_served++;
		pandora_tftp_transfer_end(t);
		return;
	}
	pandora_tftp_send_window(t, block);
}

static const char *
pandora_tftp_file_of(const char *path)
{
	static const char *const prefixes[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
		"/readonly/vendor/firmware/", "/readonly/firmware/" };

	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t n = strlen(prefixes[i]);

		if (strncmp(path, prefixes[i], n) == 0 && strnstr(path + n, "..", strlen(path + n)) == NULL) {
			return path + n;
		}
	}
	return NULL;
}

/* A request to our TFTP port: a read starts a transfer on a port of its own; anything else is refused. From the link's thread. */
static void
pandora_tftp_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *end = m + length;
	const char *name, *mode, *p;
	struct pandora_tftp_transfer *t = NULL;
	uint32_t blksize = 512, wsize = 1, rsize = 0, seek = 0;
	bool tsize = false, options = false;
	char fwname[160];
	uint64_t size = 0;
	const uint8_t *file;
	uint8_t oack[160];
	unsigned at;

	bool writing;

	if (length < 4) {
		return;
	}
	pandora_tftp_requests++;
	writing = (m[0] << 8 | m[1]) == PANDORA_TFTP_WRQ;
	if ((m[0] << 8 | m[1]) != PANDORA_TFTP_RRQ && !writing) {
		printf("mpss: tftp: the modem's request %u: not a read nor a write, refused\n", m[0] << 8 | m[1]);
		pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_EBADOP, "not a read nor a write");
		pandora_tftp_refused++;
		return;
	}
	name = (const char *)m + 2;
	p = name;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	mode = p + 1;
	p = mode;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	p++;
	/* the options: name, value, name, value..., each ended by a zero */
	while (p < (const char *)end) {
		const char *option = p, *value;

		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		value = ++p;
		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		p++;
		options = true;
		if (strcmp(option, "blksize") == 0) {
			blksize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "wsize") == 0) {
			wsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "rsize") == 0) {
			rsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "seek") == 0) {
			seek = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "tsize") == 0) {
			tsize = true;
		}
	}
	if (blksize < 8) {
		blksize = 8;
	}
	if (blksize > PANDORA_TFTP_MAX_BLOCK) {
		blksize = PANDORA_TFTP_MAX_BLOCK;
	}
	if (wsize < 1) {
		wsize = 1;
	}
	if (wsize > PANDORA_TFTP_MAX_WINDOW) {
		wsize = PANDORA_TFTP_MAX_WINDOW;
	}
	for (unsigned i = 0; i < sizeof(pandora_tftp_transfers) / sizeof(pandora_tftp_transfers[0]) && t == NULL; i++) {
		if (pandora_tftp_transfers[i].port == NULL) {
			t = &pandora_tftp_transfers[i];
		}
	}
	if (t == NULL) {
		printf("mpss: tftp: the modem %s \"%s\": NO FREE TRANSFER\n", writing ? "writes" : "reads", name);
		pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_ENOENT, "busy");
		pandora_tftp_refused++;
		return;
	}
	if (writing) {
		bzero(t, sizeof(*t));
		t->written = kalloc_data(PANDORA_TFTP_WRITE_MAX, Z_WAITOK);
		t->port = t->written == NULL ? NULL : pandora_qrtr_open(pandora_tftp_transfer_receive, NULL, t);
		if (t->port == NULL) {
			pandora_tftp_transfer_end(t);
			pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_ENOENT, "no port");
			return;
		}
		t->node = node;
		t->peer = port;
		t->writing = true;
		t->expected = 1;
		t->blksize = blksize;
		t->wsize = wsize;
		strlcpy(t->name, name, sizeof(t->name));
		printf("mpss: tftp: the modem writes \"%s\": blocks of %u, window %u; taken into memory\n", name, blksize, wsize);
		if (!options) {
			uint8_t ack[4] = { 0, PANDORA_TFTP_ACK, 0, 0 };

			pandora_mpss_qrtr_send(t->port, node, port, ack, sizeof(ack));
			return;
		}
		size = 0;
		goto oack;
	}
	/* a read: what the modem wrote earlier under that name, else the firmware partition's file */
	file = NULL;
	for (unsigned f = 0; f < 8 && file == NULL; f++) {
		if (pandora_tftp_files[f].data != NULL && strcmp(pandora_tftp_files[f].name, name) == 0) {
			file = pandora_tftp_files[f].data;
			size = pandora_tftp_files[f].size;
			t->borrowed = true;
		}
	}
	if (file == NULL && pandora_tftp_file_of(name) == NULL) {
		printf("mpss: tftp: the modem reads \"%s\": NOT A PATH SERVED HERE\n", name);
		pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_ENOENT, "file not found");
		pandora_tftp_refused++;
		return;
	}
	if (file == NULL) {
		snprintf(fwname, sizeof(fwname), "image/%s", pandora_tftp_file_of(name));
		file = pandora_root_file(fwname, &size);
	} else {
		strlcpy(fwname, "(written by the modem)", sizeof(fwname));
	}
	if (file == NULL) {
		printf("mpss: tftp: the modem reads \"%s\" (fw/%s): NOT HERE\n", name, fwname);
		pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_ENOENT, "file not found");
		pandora_tftp_refused++;
		return;
	}
	{
		bool borrowed = t->borrowed;

		bzero(t, sizeof(*t));
		t->borrowed = borrowed;
	}
	t->port = pandora_qrtr_open(pandora_tftp_transfer_receive, NULL, t);
	if (t->port == NULL) {
		if (!t->borrowed) {
			uint8_t *gone = __DECONST(uint8_t *, file);

			kfree_data(gone, size);
		}
		pandora_tftp_error(pandora_tftp_port, node, port, PANDORA_TFTP_ENOENT, "no port");
		return;
	}
	t->node = node;
	t->peer = port;
	t->data = file;
	t->size = size;
	t->blksize = blksize;
	t->wsize = wsize;
	t->rsize = rsize;
	t->seek = seek;
	strlcpy(t->name, name, sizeof(t->name));
	if (pandora_tftp_requests <= 40) {
		printf("mpss: tftp: the modem reads \"%s\": %llu bytes; blocks of %u, window %u, %u asked for, from %u%s\n", name, size, blksize,
		    wsize, rsize, seek, options ? "" : " (no options)");
	}
	if (!options) {
		pandora_tftp_send_window(t, 0);
		return;
	}
oack:
	/* OACK: the options as taken, as tqftpserv answers them */
	oack[0] = 0;
	oack[1] = PANDORA_TFTP_OACK;
	at = 2;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "blksize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", blksize) + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "timeoutms") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "1000") + 1;
	if (tsize && !t->writing) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "tsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%llu", size) + 1;
	}
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "wsize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", wsize) + 1;
	if (rsize != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "rsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", rsize) + 1;
	}
	if (seek != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "seek") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", seek) + 1;
	}
	pandora_mpss_qrtr_send(t->port, node, port, oack, at);
}

/* ---- the service registry's locator (pd-mapper) ---------------------------------------------------- */

/*
 * The modem's protection domains register their services with a registry whose locator (QMI
 * service 64) is the application processor's: asked for a service by name ("tms/servreg",
 * "gps/gps_service"), it answers with the domains that provide it ("msm/modem/root_pd") and their
 * QMI instance. Linux's pd-mapper reads the table from the *.jsn files beside the firmware; here
 * they are read from /fw/image (the phone's own), each one domain with its services.
 */
#define PANDORA_SERVREG_SERVICE         64
#define PANDORA_SERVREG_INSTANCE        257             /* what pd-mapper publishes: version 257 */
#define PANDORA_SERVREG_GET_DOMAIN_LIST 0x21
#define PANDORA_SERVREG_PFR             0x24

static struct {
	char service[48];                       /* provider/service */
	char domain[48];                        /* soc/domain/subdomain */
	uint32_t instance;
} pandora_servreg_map[32];
static unsigned pandora_servreg_maps;

/* The text between the quotes after "key": in a JSON file of the registry's simple shape; NULL if there is none. */
static const char *
pandora_jsn_string(const char *from, const char *end, const char *key, char *out, size_t out_size)
{
	char quoted[48];
	const char *at;

	snprintf(quoted, sizeof(quoted), "\"%s\"", key);
	at = strnstr(from, quoted, (size_t)(end - from));
	if (at == NULL) {
		return NULL;
	}
	at += strlen(quoted);
	while (at < end && (*at == ':' || *at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) {
		at++;
	}
	if (at >= end) {
		return NULL;
	}
	if (*at == '"') {
		const char *close = at + 1;

		while (close < end && *close != '"') {
			close++;
		}
		if (close >= end) {
			return NULL;
		}
		snprintf(out, out_size, "%.*s", (int)(close - at - 1), at + 1);
		return close + 1;
	}
	/* a number */
	{
		const char *close = at;

		while (close < end && ((*close >= '0' && *close <= '9') || *close == '-')) {
			close++;
		}
		snprintf(out, out_size, "%.*s", (int)(close - at), at);
		return close;
	}
}

void
pandora_servreg_load(void)
{
	static const char *const files[] = { "modemr.jsn", "adspr.jsn", "adsps.jsn", "adspua.jsn", "battmgr.jsn", "cdspr.jsn", "wpssr.jsn" };

	pandora_servreg_maps = 0;
	for (unsigned f = 0; f < sizeof(files) / sizeof(files[0]); f++) {
		char name[64], soc[24], domain[24], subdomain[24], instance[16], provider[24], service[24], full[48];
		uint64_t size = 0;
		const uint8_t *data;
		const char *text, *end, *at;

		snprintf(name, sizeof(name), "image/%s", files[f]);
		data = pandora_root_file(name, &size);
		if (data == NULL) {
			continue;
		}
		text = (const char *)data;
		end = text + size;
		if (pandora_jsn_string(text, end, "soc", soc, sizeof(soc)) == NULL || pandora_jsn_string(text, end, "domain", domain, sizeof(domain)) == NULL ||
		    pandora_jsn_string(text, end, "subdomain", subdomain, sizeof(subdomain)) == NULL ||
		    pandora_jsn_string(text, end, "qmi_instance_id", instance, sizeof(instance)) == NULL) {
			uint8_t *gone = __DECONST(uint8_t *, data);

			printf("mpss: servreg: fw/%s: not of the shape this reads\n", name);
			kfree_data(gone, size);
			continue;
		}
		snprintf(full, sizeof(full), "%s/%s/%s", soc, domain, subdomain);
		at = text;
		while (pandora_servreg_maps < sizeof(pandora_servreg_map) / sizeof(pandora_servreg_map[0]) &&
		    (at = pandora_jsn_string(at, end, "provider", provider, sizeof(provider))) != NULL &&
		    pandora_jsn_string(at, end, "service", service, sizeof(service)) != NULL) {
			snprintf(pandora_servreg_map[pandora_servreg_maps].service, sizeof(pandora_servreg_map[0].service), "%s/%s", provider, service);
			strlcpy(pandora_servreg_map[pandora_servreg_maps].domain, full, sizeof(pandora_servreg_map[0].domain));
			pandora_servreg_map[pandora_servreg_maps].instance = (uint32_t)strtoul(instance, NULL, 10);
			pandora_servreg_maps++;
		}
		{
			uint8_t *gone = __DECONST(uint8_t *, data);

			kfree_data(gone, size);
		}
	}
	printf("mpss: %u: the service registry: %u services of %u files\n", pandora_step, pandora_servreg_maps,
	    (unsigned)(sizeof(files) / sizeof(files[0])));
	for (unsigned i = 0; i < pandora_servreg_maps; i++) {
		printf("mpss: %u:   %s at %s, instance %u\n", pandora_step, pandora_servreg_map[i].service, pandora_servreg_map[i].domain,
		    pandora_servreg_map[i].instance);
	}
}

/* A question to the locator, answered. From the link's thread. */
static void
pandora_servreg_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *value;
	uint8_t answer[512];
	uint16_t message, size = 0;
	unsigned at = 7 + 7, found = 0;
	char wanted[64] = "";

	if (length < 7 || m[0] != PANDORA_QMI_REQUEST) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	pandora_servreg_requests++;
	bzero(answer, sizeof(answer));
	answer[0] = PANDORA_QMI_RESPONSE;
	answer[1] = m[1];
	answer[2] = m[2];
	answer[3] = m[3];
	answer[4] = m[4];
	answer[7] = 2;                          /* result: success */
	answer[8] = 4;
	if (message == PANDORA_SERVREG_GET_DOMAIN_LIST) {
		value = pandora_qmi_tlv(m, length, 1, &size);
		if (value != NULL) {
			snprintf(wanted, sizeof(wanted), "%.*s", (int)(size < 63 ? size : 63), (const char *)value);
		}
		for (unsigned i = 0; i < pandora_servreg_maps; i++) {
			found += strcmp(pandora_servreg_map[i].service, wanted) == 0;
		}
		/* TLV 0x10: how many domains in all; 0x11: the table's revision; 0x12: the list, each a string with a
		 * byte of length, the instance (4 bytes), and the service data (a byte of validity, 4 bytes) */
		answer[at++] = 0x10;
		answer[at++] = 2;
		answer[at++] = 0;
		answer[at++] = (uint8_t)found;
		answer[at++] = (uint8_t)(found >> 8);
		answer[at++] = 0x11;
		answer[at++] = 2;
		answer[at++] = 0;
		answer[at++] = 1;
		answer[at++] = 0;
		if (found != 0) {
			unsigned list = at;

			answer[at++] = 0x12;
			at += 2;                        /* the length, filled in below */
			answer[at++] = (uint8_t)found;
			for (unsigned i = 0; i < pandora_servreg_maps && at + 64 < sizeof(answer); i++) {
				if (strcmp(pandora_servreg_map[i].service, wanted) != 0) {
					continue;
				}
				answer[at++] = (uint8_t)strlen(pandora_servreg_map[i].domain);
				memcpy(answer + at, pandora_servreg_map[i].domain, strlen(pandora_servreg_map[i].domain));
				at += (unsigned)strlen(pandora_servreg_map[i].domain);
				for (unsigned b = 0; b < 4; b++) {
					answer[at++] = (uint8_t)(pandora_servreg_map[i].instance >> (8 * b));
				}
				answer[at++] = 0;       /* no service data */
				at += 4;
			}
			answer[list + 1] = (uint8_t)(at - list - 3);
			answer[list + 2] = (uint8_t)((at - list - 3) >> 8);
		}
		printf("mpss: servreg: the modem asks where \"%s\" is: %u domain%s\n", wanted, found, found == 1 ? "" : "s");
	} else if (message == PANDORA_SERVREG_PFR) {
		value = pandora_qmi_tlv(m, length, 1, &size);
		printf("mpss: servreg: the modem reports a failure of \"%.*s\"\n", value ? (int)(size < 63 ? size : 63) : 0,
		    value ? (const char *)value : "");
	} else {
		printf("mpss: servreg: a request this does not know (%#x)\n", message);
		answer[10] = PANDORA_QMI_RESULT_FAILURE;
		answer[12] = PANDORA_QMI_ERR_MALFORMED;
	}
	answer[5] = (uint8_t)(at - 7);
	answer[6] = (uint8_t)((at - 7) >> 8);
	pandora_mpss_qrtr_send(pandora_servreg_port, node, port, answer, at);
}
#endif /* PANDORA */
