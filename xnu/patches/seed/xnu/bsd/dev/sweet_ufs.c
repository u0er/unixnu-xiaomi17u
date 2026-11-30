/*
 * SWEET internal UFS root device.
 *
 * The Qualcomm UFS host (UFSHCI 2.1) is left enabled with the link up by the
 * bootloader, which loaded our boot image from it. This driver reuses that
 * state: it points the transfer request list at its own memory (verifying the
 * host took it before ringing any doorbell) and issues polled SCSI commands,
 * one at a time, to LUN 0. It finds one GPT partition by name (boot-arg
 * ufsroot=, default "userdata") and exposes it as the BSD disk ufsroot0
 * (rufsroot0), with 512-byte logical sectors over the device's 4 KiB blocks.
 * Root on it with rd=ufsroot0.
 *
 * All DMA goes through one physically contiguous allocation (descriptors and
 * a 1 MiB bounce buffer); the host is not cache coherent, so caches are
 * cleaned/invalidated around each command.
 *
 * Writes are refused unless boot-arg ufsrw=1 is set. Every write is checked
 * against the partition bounds again right before it is issued, so nothing
 * outside the named partition can be written.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>
#if defined(PANDORA) || defined(FUXI) || defined(SWEET)
#include "pandora_part.h"
#endif

extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* osfmk/arm/cpu_data.h, not exported to the BSD layer */
extern int get_preemption_level(void);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int hz;
static void sweet_log_start(void);
#if defined(PANDORA)
static void pandora_log_start(void);
static void pf_load_extents(void);
#endif
extern void sweet_sample_start(void);
extern void sweet_keys_init(void);
extern void sweet_touch_init(void);
extern void fuxi_touch_init(void);
extern void fuxi_keys_init(void);
#if defined(PANDORA)
extern void pandora_touch_init(void);
extern void pandora_amp_init(void);
extern void pandora_amp_tas_init(void);
extern void pandora_selftest_init(void);
extern void pandora_adsp_init(void);
extern void pandora_files_init(void);
extern void pandora_gpu_init(void);
extern void pandora_cpu_init(void);
extern void pandora_therm_init(void);
extern void pandora_usb_init(void);
extern void pandora_bt_init(void);
extern void pandora_camera_init(void);
extern void pandora_mpss_init(void);
#endif
extern void fuxi_wlan_init(void);
extern void sweet_usb_probe(void);

#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_IE          0x24
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)
#define CAP_64AS        (1u << 24)              /* 64-bit DMA addressing */

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (1u << 20)
#define PRDT_CHUNK      (256u << 10)            /* PRDT byte count field: 18 bits */
#define PRDT_MAX        (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS  (5ull * NSEC_PER_SEC)
#define CMD_SPIN_NS     (50ull * NSEC_PER_USEC)
#define CMD_SLEEP_NS    (200ull * NSEC_PER_USEC)

struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
};

/* Layout of the contiguous DMA allocation. */
#define DMA_UTRL        0x0000                  /* 1 KiB aligned */
#define DMA_UCD         0x1000                  /* 128 byte aligned */
#define DMA_BOUNCE      0x4000
#define DMA_SIZE        (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	vm_offset_t dma;                        /* kernel VA of the DMA allocation */
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t tag;
	uint64_t first_block, nblocks;          /* partition, in 4 KiB device blocks */
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	bool writable;                          /* boot-arg ufsrw=1 */
	bool cache;                             /* boot-arg ufscache=1 */
	bool wait;                              /* boot-arg ufswait=1 */
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
} su;

#if defined(FUXI)
/*
 * Fuxi root lives in one pinned, preallocated file inside Android's f2fs
 * userdata (the user allowed only that file's blocks). ADT /chosen
 * "fuxi-root-extents" lists it as u64 triples {file block, partition block,
 * blocks} (4 KiB units, partition-relative) and "fuxi-root-blocks" is the
 * root size. ufsroot0 is the file's contents; no I/O leaves its extents.
 */
#if defined(PANDORA)
/* 17 Pro: a 16 GiB pinned file on a phone in use spans ~4500 f2fs sections (2 MiB
 * each, not adjacent). fx_ext is in file order (the loader requires it); fx_by_part
 * indexes it in partition order, so both lookups are binary searches. */
#define FX_MAX_EXTENTS 16384
#else
#define FX_MAX_EXTENTS 512
#endif
static struct { uint64_t file, part, count; } fx_ext[FX_MAX_EXTENTS];
#if defined(PANDORA)
static uint16_t fx_by_part[FX_MAX_EXTENTS];
#endif
static unsigned fx_next;
static bool fx_root;                    /* extent table loaded and validated */
static uint64_t fx_part_first, fx_part_blocks;
#if defined(PANDORA)
#define PL_MAX_EXTENTS 64
static struct { uint64_t file, part, count; } pl_ext[PL_MAX_EXTENTS];
static unsigned pl_next;
static uint64_t pl_blocks;
static bool pl_inside(uint64_t lba, uint64_t count);
static bool pl_map(uint64_t blk, uint64_t *lba, uint64_t *run);
#endif

/* Device LBA of root block lblk; *run = blocks left in that extent. */
static bool
fx_map(uint64_t lblk, uint64_t *lba, uint64_t *run)
{
#if defined(PANDORA)
	unsigned lo = 0, hi = fx_next;
	while (lo < hi) {
		unsigned mid = lo + (hi - lo) / 2;
		if (lblk < fx_ext[mid].file) {
			hi = mid;
		} else if (lblk - fx_ext[mid].file >= fx_ext[mid].count) {
			lo = mid + 1;
		} else {
			uint64_t off = lblk - fx_ext[mid].file;
			*lba = fx_part_first + fx_ext[mid].part + off;
			*run = fx_ext[mid].count - off;
			return true;
		}
	}
	return false;
#endif
	for (unsigned i = 0; i < fx_next; i++) {
		if (lblk >= fx_ext[i].file && lblk - fx_ext[i].file < fx_ext[i].count) {
			uint64_t off = lblk - fx_ext[i].file;
			*lba = fx_part_first + fx_ext[i].part + off;
			*run = fx_ext[i].count - off;
			return true;
		}
	}
	return false;
}

/* True only if device blocks [lba, lba+count) lie inside a single extent. */
static bool
fx_write_allowed(uint64_t lba, uint64_t count)
{
	if (!fx_root || count == 0) {
		return false;
	}
#if defined(PANDORA)
	if (pl_inside(lba, count)) {
		return true;
	}
#endif
#if defined(PANDORA)
	if (lba < fx_part_first) {
		return false;
	}
	uint64_t rel = lba - fx_part_first;
	unsigned lo = 0, hi = fx_next;          /* first entry whose part is > rel */
	while (lo < hi) {
		unsigned mid = lo + (hi - lo) / 2;
		if (fx_ext[fx_by_part[mid]].part <= rel) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (lo == 0) {
		return false;
	}
	uint64_t first = fx_ext[fx_by_part[lo - 1]].part, n = fx_ext[fx_by_part[lo - 1]].count;
	return rel - first < n && count <= n - (rel - first);
#endif
	for (unsigned i = 0; i < fx_next; i++) {
		uint64_t first = fx_part_first + fx_ext[i].part;
		if (lba >= first && lba - first < fx_ext[i].count &&
		    count <= fx_ext[i].count - (lba - first)) {
			return true;
		}
	}
	return false;
}

/* Load and validate the extent table against the userdata partition bounds. */
static int
fx_load_extents(void)
{
	DTEntry chosen;
	uint64_t const *ext = NULL, *blocks = NULL;
	unsigned int size = 0, bsize = 0;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "fuxi-root-extents", (void const **)&ext, &size) != kSuccess ||
	    SecureDTGetProperty(chosen, "fuxi-root-blocks", (void const **)&blocks, &bsize) != kSuccess ||
	    bsize != sizeof(uint64_t) || size == 0 || size % (3 * sizeof(uint64_t)) ||
	    size / (3 * sizeof(uint64_t)) > FX_MAX_EXTENTS) {
		printf("FUXI UFS: no valid fuxi-root-extents in /chosen\n");
		return ENXIO;
	}
	unsigned n = size / (3 * sizeof(uint64_t));
	uint64_t want = *blocks, pos = 0;
	for (unsigned i = 0; i < n && pos < want; i++) {
		uint64_t file = ext[3 * i], part = ext[3 * i + 1], count = ext[3 * i + 2];
		if (file != pos || count == 0 || part >= fx_part_blocks ||
		    count > fx_part_blocks - part) {
			printf("FUXI UFS: bad extent %u\n", i);
			return EINVAL;
		}
		count = MIN(count, want - pos);
#if !defined(PANDORA)
		for (unsigned j = 0; j < fx_next; j++) {
			if (part < fx_ext[j].part + fx_ext[j].count && fx_ext[j].part < part + count) {
				printf("FUXI UFS: overlapping extents %u/%u\n", j, i);
				return EINVAL;
			}
		}
#endif
		fx_ext[fx_next].file = file;
		fx_ext[fx_next].part = part;
		fx_ext[fx_next].count = count;
		fx_next++;
		pos += count;
	}
	if (pos != want) {
		printf("FUXI UFS: extents cover 0x%llx of 0x%llx blocks\n", pos, want);
		fx_next = 0;
		return EINVAL;
	}
#if defined(PANDORA)
	/* Partition-order index (Shell sort), then no two neighbours may overlap. */
	for (unsigned i = 0; i < fx_next; i++) {
		fx_by_part[i] = (uint16_t)i;
	}
	for (unsigned gap = fx_next / 2; gap > 0; gap /= 2) {
		for (unsigned i = gap; i < fx_next; i++) {
			uint16_t v = fx_by_part[i];
			unsigned j = i;
			while (j >= gap && fx_ext[fx_by_part[j - gap]].part > fx_ext[v].part) {
				fx_by_part[j] = fx_by_part[j - gap];
				j -= gap;
			}
			fx_by_part[j] = v;
		}
	}
	for (unsigned i = 1; i < fx_next; i++) {
		unsigned a = fx_by_part[i - 1], b = fx_by_part[i];
		if (fx_ext[a].part + fx_ext[a].count > fx_ext[b].part) {
			printf("FUXI UFS: overlapping extents %u/%u\n", a, b);
			fx_next = 0;
			return EINVAL;
		}
	}
#endif
	fx_root = true;
	return 0;
}
#if defined(PANDORA)
/* Log file extents (see pandora_log_start): same {file, part, count} layout as fx_ext. */
static bool
pl_map(uint64_t blk, uint64_t *lba, uint64_t *run)
{
	for (unsigned i = 0; i < pl_next; i++) {
		if (blk >= pl_ext[i].file && blk - pl_ext[i].file < pl_ext[i].count) {
			uint64_t off = blk - pl_ext[i].file;
			*lba = fx_part_first + pl_ext[i].part + off;
			*run = pl_ext[i].count - off;
			return true;
		}
	}
	return false;
}

static bool
pl_inside(uint64_t lba, uint64_t count)
{
	for (unsigned i = 0; i < pl_next; i++) {
		uint64_t first = fx_part_first + pl_ext[i].part;
		if (lba >= first && lba - first < pl_ext[i].count &&
		    count <= pl_ext[i].count - (lba - first)) {
			return true;
		}
	}
	return false;
}

/* After fx_load_extents: the log file must lie in userdata and not touch the root file. */
static void
pl_load_extents(void)
{
	DTEntry chosen;
	uint64_t const *ext = NULL, *blocks = NULL;
	unsigned int size = 0, bsize = 0;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "pandora-log-extents", (void const **)&ext, &size) != kSuccess ||
	    SecureDTGetProperty(chosen, "pandora-log-blocks", (void const **)&blocks, &bsize) != kSuccess ||
	    bsize != sizeof(uint64_t) || size == 0 || size % (3 * sizeof(uint64_t)) ||
	    size / (3 * sizeof(uint64_t)) > PL_MAX_EXTENTS) {
		printf("PANDORA LOG: no pandora-log-extents in /chosen\n");
		return;
	}
	unsigned n = size / (3 * sizeof(uint64_t));
	uint64_t want = *blocks, pos = 0;
	if (want < 1 + (4u << 20) / UFS_BLOCK) {      /* header + 4 MiB ring (SWEET_LOG_SIZE) */
		printf("PANDORA LOG: log file too small (%llu blocks)\n", want);
		return;
	}
	for (unsigned i = 0; i < n && pos < want; i++) {
		uint64_t file = ext[3 * i], part = ext[3 * i + 1], count = ext[3 * i + 2];
		if (file != pos || count == 0 || part >= fx_part_blocks || count > fx_part_blocks - part) {
			printf("PANDORA LOG: bad extent %u\n", i);
			pl_next = 0;
			return;
		}
		count = MIN(count, want - pos);
		for (unsigned j = 0; j < fx_next; j++) {
			if (part < fx_ext[j].part + fx_ext[j].count && fx_ext[j].part < part + count) {
				printf("PANDORA LOG: extent %u overlaps the root file\n", i);
				pl_next = 0;
				return;
			}
		}
		pl_ext[pl_next].file = file;
		pl_ext[pl_next].part = part;
		pl_ext[pl_next].count = count;
		pl_next++;
		pos += count;
	}
	if (pos != want) {
		pl_next = 0;
		printf("PANDORA LOG: extents cover 0x%llx of 0x%llx blocks\n", pos, want);
		return;
	}
	pl_blocks = want;
	printf("PANDORA LOG: log file in userdata: %u extents, %llu blocks\n", pl_next, pl_blocks);
}
#endif /* PANDORA */
#endif

#if defined(PANDORA)
/* Disk statistics (pandora_iostats); absolute-time units, updated under sweet_ufs_lock. */
static struct pandora_io {
	uint64_t rd_cmds, rd_bytes, wr_cmds, wr_bytes, other_cmds;
	uint64_t dev_time, scsi_time, lock_wait, max_dev, bufs;
} pio;
#endif

static LCK_GRP_DECLARE(sweet_ufs_grp, "sweet_ufs");
static LCK_MTX_DECLARE(sweet_ufs_lock, &sweet_ufs_grp);

static inline uint32_t
ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(su.regs + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(su.regs + off) = v;
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

static void
dma_clean(uint32_t off, uint32_t len)
{
	clean_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

/*
 * One SCSI command in slot 0, data (if any) to/from the bounce buffer
 * (to the device when write is set). Returns 0 or an errno.
 */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
#if defined(FUXI)
    /* Also permit only the exact device-WLUN ACTIVE power command used by Linux. */
    bool active_power=!write && len==0 && cdb_len==6 && su.lun==0xd0 &&
        cdb[0]==0x1b && cdb[1]==0 && cdb[2]==0 && cdb[3]==0 && cdb[4]==0x10 && cdb[5]==0;
    bool root_write=write && su.writable && su.lun==0 && cdb_len==10 && cdb[0]==0x2a &&
        fx_write_allowed((uint64_t)cdb[2]<<24|cdb[3]<<16|cdb[4]<<8|cdb[5],
            (uint64_t)cdb[7]<<8|cdb[8]) && len==((uint32_t)cdb[7]<<8|cdb[8])*UFS_BLOCK;
    bool root_sync=!write && len==0 && su.writable && fx_root && su.lun==0 &&
        cdb_len==10 && cdb[0]==0x35;
    if (!root_write && !root_sync &&
        (write || !cdb_len || (cdb[0]!=0x00 && cdb[0]!=0x28 && !active_power))) return EROFS;
#endif

	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE;

	assert(len <= BOUNCE_SIZE);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? (write ? 0x20 : 0x40) : 0x00;      /* W: data out, R: data in */
	ucd->cmd[2] = su.lun;
	ucd->cmd[3] = ++su.tag;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	/* DD: 1 = memory to device, 2 = device to memory. */
	utrd->dw0 = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uint32_t n = 0;
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt = (1024u / 4) << 16 | n;
	}

	if (su.cache) {
		dma_clean(DMA_UTRL, sizeof(*utrd));
		dma_clean(DMA_UCD, 16 + cdb_len);
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
		if (len) {
			dma_clean(DMA_UCD + offsetof(struct ucd, prdt),
			    (utrd->prdt & 0xffff) * sizeof(ucd->prdt[0]));
		}
	} else {
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len) {
		if (su.cache && write) {
			dma_clean(DMA_BOUNCE, len);
		} else {
			dma_sync(DMA_BOUNCE, len);
		}
	}
	__builtin_arm_dsb(0xf);

#if defined(PANDORA)
	uint64_t pio_t0 = mach_absolute_time();
#endif
	ufs_wr(REG_UTRLDBR, 1);
	uint64_t deadline;
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	bool sleepable = su.wait && su.ready && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t spin_until = 0, sleep_interval = 0;
	if (sleepable) {
		nanoseconds_to_absolutetime(CMD_SPIN_NS, &spin_until);
		spin_until += mach_absolute_time();
		nanoseconds_to_absolutetime(CMD_SLEEP_NS, &sleep_interval);
	}
	while (ufs_rd(REG_UTRLDBR) & 1) {
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			ufs_wr(REG_UTRLCLR, ~1u);
			printf("SWEET UFS: command 0x%02x timed out\n", cdb[0]);
			return ETIMEDOUT;
		}
		if (sleepable && now >= spin_until) {
			uint64_t wake = now + MIN(sleep_interval, deadline - now);
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&su.wait, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			delay(1);
		}
	}
	__builtin_arm_dsb(0xf);
#if defined(PANDORA)
	uint64_t pio_dev = mach_absolute_time() - pio_t0;
	pio.dev_time += pio_dev;
	if (pio_dev > pio.max_dev) {
		pio.max_dev = pio_dev;
	}
	if (len && write) {
		pio.wr_cmds++;
		pio.wr_bytes += len;
	} else if (len) {
		pio.rd_cmds++;
		pio.rd_bytes += len;
	} else {
		pio.other_cmds++;
	}
#endif
	ufs_wr(REG_IS, ufs_rd(REG_IS));         /* acknowledge completion status */

	dma_sync(DMA_UTRL, sizeof(*utrd));
	if (su.cache) {
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len && !(su.cache && write)) {
		dma_sync(DMA_BOUNCE, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		printf("SWEET UFS: command 0x%02x failed: ocs 0x%x upiu 0x%x response 0x%x status 0x%x\n",
		    cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7]);
#if defined(FUXI)
        const uint32_t *r=(const uint32_t *)ucd->resp;
        printf("FUXI UFS response 00: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            r[0],r[1],r[2],r[3],r[4],r[5],r[6],r[7]);
        printf("FUXI UFS response 20: %08x %08x %08x %08x %08x %08x %08x %08x\n",
            r[8],r[9],r[10],r[11],r[12],r[13],r[14],r[15]);
#endif
		return EIO;
	}
	return 0;
}

/* READ(10) of count device blocks at lba into the bounce buffer. */
static int
ufs_read_blocks(uint64_t lba, uint32_t count)
{
	if (lba > UINT32_MAX || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, false);
}

/*
 * WRITE(10) of count device blocks from the bounce buffer to lba. The range
 * must lie inside the partition: this is the only place data goes out.
 */
static int
ufs_write_blocks(uint64_t lba, uint32_t count)
{
#if defined(FUXI)
	if (!su.writable || !fx_write_allowed(lba, count) || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba + count - 1 > UINT32_MAX) {
#else
	if (!su.writable || !su.nblocks || count == 0 || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba < su.first_block || lba - su.first_block >= su.nblocks ||
	    count > su.nblocks - (lba - su.first_block) || lba + count - 1 > UINT32_MAX) {
#endif
		printf("SWEET UFS: refusing write of %u blocks at 0x%llx\n", count, lba);
		return EPERM;
	}
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, true);
}

static int
ufs_sync_cache(void)
{
	static const uint8_t cdb[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10), whole LUN */
	return ufs_scsi(cdb, sizeof(cdb), 0, false);
}

/* The GPT partition named want on the LUN su.lun, in device blocks (0229: pandora_part_find too). */
static int
ufs_gpt_lookup(const char *want, uint64_t *first_out, uint64_t *nblocks_out)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	int error = ufs_read_blocks(1, 1);
	if (error) {
		return error;
	}
	if (memcmp(b, "EFI PART", 8) != 0) {
		printf("SWEET UFS: LUN %u has no GPT\n", su.lun);
		return ENXIO;
	}
	uint64_t entry_lba;
	uint32_t nent, esz;
	memcpy(&entry_lba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	if (esz != 128 || nent == 0 || nent * esz > BOUNCE_SIZE) {
		printf("SWEET UFS: unsupported GPT entries %u x %u\n", nent, esz);
		return ENXIO;
	}
	error = ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK);
	if (error) {
		return error;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) {
			return ENXIO;
		}
		*first_out = first;
		*nblocks_out = last - first + 1;
		return 0;
	}
	return ENOENT;
}

static int
ufs_find_partition(const char *want)
{
	int error = ufs_gpt_lookup(want, &su.first_block, &su.nblocks);
	if (error == ENOENT) {
		printf("SWEET UFS: no GPT partition named \"%s\"\n", want);
	}
	return error;
}

static int
ufs_take_over_host(void)
{
	uint32_t hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("SWEET UFS: host not ready (hce 0x%x hcs 0x%x)\n", hce, hcs);
		return ENXIO;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("SWEET UFS: requests outstanding from the bootloader\n");
		return EBUSY;
	}
	/* With RAM above 4 GiB (mkadt.py --highmem) the DMA memory can be there too. */
	if (((su.dma_pa + DMA_SIZE - 1) >> 32) && !(ufs_rd(REG_CAP) & CAP_64AS)) {
		printf("SWEET UFS: DMA memory at 0x%llx but the host has no 64-bit addressing\n",
		    su.dma_pa);
		return ENXIO;
	}
	ufs_wr(REG_IE, 0);                      /* polled operation */
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	ufs_wr(REG_UTRLRSR, 0);
	uint64_t list = su.dma_pa + DMA_UTRL;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host uses our list. */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("SWEET UFS: host did not take our request list\n");
		return EIO;
	}
	return 0;
}

static int
sweet_ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!su.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !su.writable) ? EROFS : 0;
}

static int
sweet_ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
sweet_ufs_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp) * su.secsize;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = su.nblocks * UFS_BLOCK;

	bool rd = buf_flags(bp) & B_READ;

	buf_setresid(bp, count);
	if (!rd && !su.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if (buf_map(bp, &vaddr)) {
		error = EIO;
		goto done;
	}

#if defined(PANDORA)
	uint64_t pio_w = mach_absolute_time();
#endif
	lck_mtx_lock(&sweet_ufs_lock);
#if defined(PANDORA)
	uint64_t pio_in = mach_absolute_time();
	pio.lock_wait += pio_in - pio_w;
	pio.bufs++;
#endif
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint64_t lba = pos / UFS_BLOCK;
		uint32_t skip = (uint32_t)(pos % UFS_BLOCK);
		uint32_t want = MIN(count - done, BOUNCE_SIZE - skip);
		uint32_t blocks = (skip + want + UFS_BLOCK - 1) / UFS_BLOCK;
		void *bounce = (void *)(su.dma + DMA_BOUNCE);
		uint64_t dev_lba = su.first_block + lba;
#if defined(FUXI)
		if (fx_root) {
			uint64_t run;
			if (!fx_map(lba, &dev_lba, &run)) {
				error = EIO;
				break;
			}
			if (blocks > run) {
				blocks = (uint32_t)run;
				want = blocks * UFS_BLOCK - skip;
			}
		}
#endif
		if (rd) {
			error = ufs_read_blocks(dev_lba, blocks);
			if (!error) {
				memcpy(vaddr + done, (const char *)bounce + skip, want);
			}
		} else {
			/* Partial device blocks at either end: read, merge, write back. */
			if (skip || (want % UFS_BLOCK)) {
				error = ufs_read_blocks(dev_lba, blocks);
			}
			if (!error) {
				memcpy((char *)bounce + skip, vaddr + done, want);
				error = ufs_write_blocks(dev_lba, blocks);
			}
		}
		if (error) {
			break;
		}
		done += want;
		buf_setresid(bp, count - done);
	}
#if defined(PANDORA)
	pio.scsi_time += mach_absolute_time() - pio_in;
#endif
	lck_mtx_unlock(&sweet_ufs_lock);
	buf_unmap(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
sweet_ufs_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = su.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > UFS_BLOCK || (*f & (*f - 1))) {
			return EINVAL;
		}
		su.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = UFS_BLOCK;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = su.nblocks * UFS_BLOCK / su.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = su.writable;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		if (!su.writable) {
			return 0;
		}
		lck_mtx_lock(&sweet_ufs_lock);
		int error = ufs_sync_cache();
		lck_mtx_unlock(&sweet_ufs_lock);
		return error;
	}
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = BOUNCE_SIZE / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = su.writable ? BOUNCE_SIZE / su.secsize : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
sweet_ufs_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sweet_ufs_ioctl(dev, cmd, data, flag, p, 0);
}

static int
sweet_ufs_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sweet_ufs_ioctl(dev, cmd, data, flag, p, 1);
}

static int
sweet_ufs_psize(__unused dev_t dev)
{
	return su.ready ? (int)MIN(su.nblocks * UFS_BLOCK / su.secsize, INT_MAX) : -1;
}

static int
sweet_ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(sweet_ufs_strategy, NULL, dev, B_READ, minphys, uio, (int)su.secsize);
}

static int
sweet_ufs_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (!su.writable) {
		return EROFS;
	}
	return physio(sweet_ufs_strategy, NULL, dev, B_WRITE, minphys, uio, (int)su.secsize);
}

static const struct bdevsw sweet_ufs_bdevsw = {
	.d_open     = sweet_ufs_open,
	.d_close    = sweet_ufs_close,
	.d_strategy = sweet_ufs_strategy,
	.d_ioctl    = sweet_ufs_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = sweet_ufs_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw sweet_ufs_cdevsw = {
	.d_open       = sweet_ufs_open,
	.d_close      = sweet_ufs_close,
	.d_read       = sweet_ufs_read,
	.d_write      = sweet_ufs_write,
	.d_ioctl      = sweet_ufs_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

#if defined(PANDORA)
/*
 * pandora_ufs_probe=1: read-only look at what the 17 Pro (SM8850) bootloader leaves
 * for UFS, before any driver work: the apps SMMU (stream 0x60 = ufshc@1d84000) and
 * the UFS host's standard registers. Loads only: no UFS command, no SMMU/GCC write.
 * The UFS host is read last because its clocks may be off. The boot then stops so
 * the screen can be photographed.
 */
#define PU_SMMU_PA      0x15000000u
#define PU_SMMU_SIZE    0x100000u               /* apps-smmu reg in the live DT */
#define PU_UFS_PA       0x01d84000u
#define PU_UFS_SIZE     0x3000u                 /* ufs_mem */
#define PU_UFS_SID      0x60u

static inline uint32_t
pu_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void
pandora_ufs_probe(void)
{
	vm_offset_t smmu = ml_io_map(PU_SMMU_PA, PU_SMMU_SIZE);
	uint32_t scr0 = pu_rd(smmu, 0x00), idr0 = pu_rd(smmu, 0x20), idr1 = pu_rd(smmu, 0x24);
	uint32_t idr2 = pu_rd(smmu, 0x28), idr7 = pu_rd(smmu, 0x3c), gfsr = pu_rd(smmu, 0x48);
	printf("PANDORA SMMU: sCR0=%08x IDR0=%08x IDR1=%08x\n", scr0, idr0, idr1);
	printf("PANDORA SMMU: IDR2=%08x IDR7=%08x sGFSR=%08x\n", idr2, idr7, gfsr);

	unsigned nsmr = idr0 & 0xff, ncb = idr1 & 0xff;
	if (idr0 == 0 || idr0 == 0xffffffffu) {
		printf("PANDORA SMMU: IDR0 reads %08x: registers not readable, scan skipped\n", idr0);
		nsmr = 0;
	}
	uint32_t pgsize = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t cb_base = (1u << (((idr1 >> 28) & 7) + 1)) * pgsize;
	unsigned valid = 0, shown = 0, ufs = 0;
	for (unsigned i = 0; i < nsmr; i++) {
		uint32_t smr = pu_rd(smmu, 0x800 + 4 * i);
		if (!(smr & 0x80000000u)) {
			continue;
		}
		valid++;
		uint32_t s2cr = pu_rd(smmu, 0xc00 + 4 * i);
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		bool is_ufs = ((id ^ PU_UFS_SID) & ~mask) == 0;
		if (is_ufs) {
			ufs++;
		}
		if (is_ufs ? ufs > 4 : shown >= 6) {
			continue;
		}
		if (!is_ufs) {
			shown++;
		}
		printf("PANDORA SMMU: SMR%u id=%04x mask=%04x S2CR=%08x%s\n",
		    i, id, mask, s2cr, is_ufs ? " <- UFS" : "");
		if (!is_ufs) {
			continue;
		}
		unsigned type = (s2cr >> 16) & 3, cb = s2cr & 0xff;
		if (type == 0 && cb < ncb && cb_base + (cb + 1) * pgsize <= PU_SMMU_SIZE) {
			vm_offset_t c = smmu + cb_base + cb * pgsize;
			printf("PANDORA SMMU: CB%u CBAR=%08x CBA2R=%08x SCTLR=%08x TCR=%08x\n", cb,
			    pu_rd(smmu, pgsize + 4 * cb), pu_rd(smmu, pgsize + 0x800 + 4 * cb),
			    pu_rd(c, 0x00), pu_rd(c, 0x30));
			printf("PANDORA SMMU: CB%u TTBR0=%08x%08x FSR=%08x\n", cb,
			    pu_rd(c, 0x24), pu_rd(c, 0x20), pu_rd(c, 0x58));
		}
	}
	printf("PANDORA SMMU: %u stream groups, %u valid, %u match UFS 0x60; %u context banks\n",
	    nsmr, valid, ufs, ncb);

	printf("PANDORA UFS: reading host registers (a hang here = UFS clocks off)\n");
	vm_offset_t hc = ml_io_map(PU_UFS_PA, PU_UFS_SIZE);
	printf("PANDORA UFS: CAP=%08x MCQCAP=%08x VER=%08x HCS=%08x HCE=%08x\n",
	    pu_rd(hc, 0x00), pu_rd(hc, 0x04), pu_rd(hc, 0x08), pu_rd(hc, 0x30), pu_rd(hc, 0x34));
	printf("PANDORA UFS: IS=%08x IE=%08x UTRLBA=%08x%08x DBR=%08x RSR=%08x\n",
	    pu_rd(hc, 0x20), pu_rd(hc, 0x24), pu_rd(hc, 0x54), pu_rd(hc, 0x50),
	    pu_rd(hc, 0x58), pu_rd(hc, 0x60));
	printf("PANDORA UFS: MEM_CFG=%08x MCQ_CFG=%08x\n", pu_rd(hc, 0x300), pu_rd(hc, 0x380));
	printf("PANDORA UFS: probe done, nothing written. Hold power to reboot.\n");
	for (;;) {
		delay(1000000);
	}
}

/*
 * pandora_ufs_probe=2: first UFS data read on SM8850. The bootloader leaves the host
 * enabled in legacy doorbell mode (MEM_CFG=0) with stream 0x60 on an SMMU bypass
 * context (VA64, 36-bit OAS), see device/DT_FINDINGS.md, so no clock or SMMU write.
 * Takes over the request list, then sends only TEST UNIT READY and READ(10) of LUN 0's
 * GPT (ufs_scsi's FUXI filter refuses anything else; su.writable stays false), prints
 * the partition table and stops.
 */
static int
pandora_print_gpt(void)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	uint64_t entry_lba, last_lba;
	uint32_t nent, esz;
	char pend[48] = "";
	unsigned used = 0;
	int error;

	error = ufs_read_blocks(1, 1);
	if (error) {
		printf("PANDORA UFS: READ of block 1 failed: %d\n", error);
		return error;
	}
	if (memcmp(b, "EFI PART", 8) != 0) {
		printf("PANDORA UFS: block 1 is not a GPT header: %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
		return ENXIO;
	}
	memcpy(&last_lba, b + 48, 8);
	memcpy(&entry_lba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	printf("PANDORA UFS: LUN 0 GPT: %u entries x %u bytes at block %llu, last usable 0x%llx\n",
	    nent, esz, entry_lba, last_lba);
	if (esz != 128 || nent == 0 || nent * esz > BOUNCE_SIZE) {
		return ENXIO;
	}
	error = ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK);
	if (error) {
		printf("PANDORA UFS: READ of the GPT entries failed: %d\n", error);
		return error;
	}
	printf("PANDORA UFS: nr name           first     blocks   (4 KiB blocks, hex)\n");
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		bool empty = true;
		for (int k = 0; k < 16; k++) {
			if (e[k]) {
				empty = false;
			}
		}
		if (empty) {
			continue;
		}
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		char cur[48];
		snprintf(cur, sizeof(cur), "%2u %-14.14s %8llx %8llx", i + 1, name, first,
		    last >= first ? last - first + 1 : 0);
		if (pend[0]) {
			printf("%s  %s\n", pend, cur);
			pend[0] = 0;
		} else {
			strlcpy(pend, cur, sizeof(pend));
		}
		used++;
	}
	if (pend[0]) {
		printf("%s\n", pend);
	}
	printf("PANDORA UFS: %u partitions on LUN 0\n", used);
	return 0;
}

/*
 * Read-only UFS diagnostics for the 17 Pro. GCC offsets: upstream Linux
 * drivers/clk/qcom/gcc-kaanapali.c (Kaanapali = SM8850; the phone DT says
 * "qcom,canoe-gcc" with the same 0x1f4200 register window). Branch CBCR: bit 31
 * CLK_OFF, bit 1 HW_CTL (hardware gating), bit 0 enable. GDSCR bit 31 PWR_ON.
 * UFSHCI 0x38-0x48 (UECPA/UECDL/UECN/UECT/UECDME) are read-to-clear error logs.
 */
#define PU_GCC_PA       0x00100000u

static void
pandora_ufs_clocks(void)
{
	vm_offset_t g = ml_io_map(PU_GCC_PA + 0x77000, 0x1000);
	vm_offset_t m = ml_io_map(PU_GCC_PA + 0x9e000, 0x1000);
	printf("PANDORA GCC: gdsc=%08x memphy_gdsc=%08x aggre_axi=%08x ahb=%08x axi=%08x\n",
	    pu_rd(g, 0x004), pu_rd(m, 0x000), pu_rd(g, 0x0f0), pu_rd(g, 0x028), pu_rd(g, 0x018));
	printf("PANDORA GCC: ice=%08x aux=%08x rx0=%08x rx1=%08x tx0=%08x unipro=%08x\n",
	    pu_rd(g, 0x07c), pu_rd(g, 0x0bc), pu_rd(g, 0x030), pu_rd(g, 0x0d8), pu_rd(g, 0x02c),
	    pu_rd(g, 0x06c));
}

static void
pandora_ufs_state(const char *when)
{
	printf("PANDORA UFS %s: IS=%08x HCS=%08x HCE=%08x DBR=%08x RSR=%08x CNR=%08x\n", when,
	    ufs_rd(REG_IS), ufs_rd(REG_HCS), ufs_rd(REG_HCE), ufs_rd(REG_UTRLDBR),
	    ufs_rd(REG_UTRLRSR), ufs_rd(0x64));
	printf("PANDORA UFS %s: UTRLBA=%08x%08x UEC PA=%08x DL=%08x N=%08x T=%08x DME=%08x\n", when,
	    ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLBA), ufs_rd(0x38), ufs_rd(0x3c), ufs_rd(0x40),
	    ufs_rd(0x44), ufs_rd(0x48));
}

/* One TEST UNIT READY with the host's view of it afterwards. */
static int __unused
pandora_ufs_tur(void)
{
	static const uint8_t tur[6] = { 0x00 };
	int error = ufs_scsi(tur, sizeof(tur), 0, false);
	printf("PANDORA UFS: TEST UNIT READY: %d\n", error);
	if (error) {
		const struct utrd *utrd = (const struct utrd *)(su.dma + DMA_UTRL);
		const struct ucd *ucd = (const struct ucd *)(su.dma + DMA_UCD);
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, sizeof(*ucd));
		/* OCS still 0x0f: the host never fetched or completed the descriptor. */
		printf("PANDORA UFS: UTRD dw0=%08x dw2=%08x (OCS %02x) resp %02x %02x %02x %02x\n",
		    utrd->dw0, utrd->dw2, utrd->dw2 & 0xff, ucd->resp[0], ucd->resp[1],
		    ucd->resp[6], ucd->resp[7]);
		pandora_ufs_state("after");
	}
	return error;
}

/*
 * UIC DME_GET (UFSHCI 5.6.x): a query of one UniPro/M-PHY attribute, no state change.
 * ARG1 = attribute << 16 | selector, result code in ARG2[7:0] (0 = success), value in
 * ARG3. Completion is IS.UCCS (bit 10). Attribute numbers as in Linux include/ufs/unipro.h.
 */
#define PU_REG_UICCMD   0x90
#define PU_IS_UCCS      (1u << 10)
#define PU_HCS_UCRDY    (1u << 3)

static int
pandora_dme_get(uint16_t attr, uint16_t sel, uint32_t *val)
{
	if (!(ufs_rd(REG_HCS) & PU_HCS_UCRDY)) {
		return EBUSY;
	}
	ufs_wr(REG_IS, PU_IS_UCCS);
	ufs_wr(PU_REG_UICCMD + 4, (uint32_t)attr << 16 | sel);
	ufs_wr(PU_REG_UICCMD + 8, 0);
	ufs_wr(PU_REG_UICCMD + 12, 0);
	ufs_wr(PU_REG_UICCMD, 0x01);                    /* DME_GET */
	for (int i = 0; i < 100000 && !(ufs_rd(REG_IS) & PU_IS_UCCS); i++) {
		delay(1);
	}
	if (!(ufs_rd(REG_IS) & PU_IS_UCCS)) {
		return ETIMEDOUT;
	}
	ufs_wr(REG_IS, PU_IS_UCCS);
	uint32_t rc = ufs_rd(PU_REG_UICCMD + 8) & 0xff;
	*val = ufs_rd(PU_REG_UICCMD + 12);
	return rc ? (int)(0x100 | rc) : 0;
}

/* Link state: M-PHY TX/RX FSM per lane (1 = HIBERN8, 2 = SLEEP, 4 = LS burst,
 * 5 = HS burst), PA_PWRMODE, connected/active TX lanes, TX gear. */
static void
pandora_ufs_link(const char *when)
{
	static const struct { const char *name; uint16_t attr, sel; } q[] = {
		{ "txfsm0", 0x0041, 0 }, { "txfsm1", 0x0041, 1 },
		{ "rxfsm0", 0x00c1, 4 }, { "rxfsm1", 0x00c1, 5 },
		{ "pwrmode", 0x1571, 0 }, { "conntx", 0x1561, 0 },
		{ "acttx", 0x1560, 0 }, { "txgear", 0x1568, 0 },
	};
	char line[160];
	size_t n = (size_t)snprintf(line, sizeof(line), "PANDORA LINK %s:", when);
	for (unsigned i = 0; i < sizeof(q) / sizeof(q[0]) && n < sizeof(line); i++) {
		uint32_t v = 0;
		int e = pandora_dme_get(q[i].attr, q[i].sel, &v);
		n += (size_t)(e ? snprintf(line + n, sizeof(line) - n, " %s=E%x", q[i].name, e) :
		    snprintf(line + n, sizeof(line) - n, " %s=%x", q[i].name, v));
	}
	printf("%s\n", line);
	printf("PANDORA UFS %s: AHIT=%08x UTRIACR=%08x EXTCAP=%08x PID=%08x MID=%08x\n", when,
	    ufs_rd(0x18), ufs_rd(0x4c), ufs_rd(0x0c), ufs_rd(0x10), ufs_rd(0x14));
}

/*
 * One TEST UNIT READY to LUN 0 in slot 0, built like ufs_scsi() (hard-coded opcode 0x00,
 * no data), then DBR/CNR/IS sampled at 1 ms, 10 ms, 100 ms, 1 s and 5 s. No UTRLCLR:
 * the slot is left as the host has it, so CNR shows what the host itself did.
 */
static int __unused
pandora_ufs_tur_sampled(void)
{
	static const uint32_t at_us[] = { 1000, 10000, 100000, 1000000, 5000000 };
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD;
	uint32_t dbr[5], cnr[5], is[5], waited = 0;

	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));
	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU, no data, LUN 0 */
	ucd->cmd[3] = ++su.tag;
	/* cmd[16..]: CDB = TEST UNIT READY, all zero */
	utrd->dw0 = (1u << 28) | (1u << 24);    /* UFS storage command, interrupt */
	utrd->dw2 = 0x0f;                       /* OCS invalid until the host updates it */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, sizeof(*ucd));
	__builtin_arm_dsb(0xf);

	printf("PANDORA UFS: ring slot 0 (CNR before %08x)\n", ufs_rd(0x64));
	ufs_wr(REG_UTRLDBR, 1);
	for (int i = 0; i < 5; i++) {
		delay(at_us[i] - waited);
		waited = at_us[i];
		dbr[i] = ufs_rd(REG_UTRLDBR);
		cnr[i] = ufs_rd(0x64);
		is[i] = ufs_rd(REG_IS);
	}
	printf("PANDORA UFS: DBR %x %x %x %x %x  CNR %x %x %x %x %x\n", dbr[0], dbr[1], dbr[2],
	    dbr[3], dbr[4], cnr[0], cnr[1], cnr[2], cnr[3], cnr[4]);
	printf("PANDORA UFS: IS %x %x %x %x %x (at 1ms 10ms 100ms 1s 5s)\n", is[0], is[1], is[2],
	    is[3], is[4]);
	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, sizeof(*ucd));
	printf("PANDORA UFS: UTRD dw2=%08x (OCS %02x) resp %02x %02x %02x %02x\n",
	    utrd->dw2, utrd->dw2 & 0xff, ucd->resp[0], ucd->resp[1], ucd->resp[6], ucd->resp[7]);
	bool done = !(dbr[4] & 1) && (utrd->dw2 & 0xff) == 0 && ucd->resp[0] == 0x21;
	return done ? 0 : ETIMEDOUT;
}

/*
 * The 17 Pro bootloader hands over with the UniPro link in HIBERN8 (all M-PHY TX/RX FSMs
 * = 1) and auto-hibernate off (AHIT = 0), so a request never leaves the host: probe of
 * 2026-10-22, device/DT_FINDINGS.md. Wake it the way Linux does
 * (ufshcd_uic_hibern8_exit -> ufshcd_uic_pwr_ctrl): DME_HIBERNATE_EXIT, wait for the UIC
 * command completion (IS.UCCS, result in ARG2) and then for IS.UHXS, and require
 * HCS.UPMCRS = PWR_LOCAL. Link layer only: no UFS command, no data.
 */
#define PU_IS_UHXS      (1u << 5)

static int
pandora_h8_exit(void)
{
	if (!(ufs_rd(REG_HCS) & PU_HCS_UCRDY)) {
		return EBUSY;
	}
	ufs_wr(REG_IS, PU_IS_UCCS | PU_IS_UHXS);
	ufs_wr(PU_REG_UICCMD + 4, 0);
	ufs_wr(PU_REG_UICCMD + 8, 0);
	ufs_wr(PU_REG_UICCMD + 12, 0);
	ufs_wr(PU_REG_UICCMD, 0x18);                    /* DME_HIBERNATE_EXIT */
	for (int i = 0; i < 100000 && !(ufs_rd(REG_IS) & PU_IS_UCCS); i++) {
		delay(1);
	}
	if (!(ufs_rd(REG_IS) & PU_IS_UCCS)) {
		return ETIMEDOUT;
	}
	uint32_t rc = ufs_rd(PU_REG_UICCMD + 8) & 0xff;
	ufs_wr(REG_IS, PU_IS_UCCS);
	if (rc) {
		return (int)(0x100 | rc);
	}
	for (int i = 0; i < 500000 && !(ufs_rd(REG_IS) & PU_IS_UHXS); i++) {
		delay(1);
	}
	if (!(ufs_rd(REG_IS) & PU_IS_UHXS)) {
		return (int)(0x300 | ETIMEDOUT);
	}
	ufs_wr(REG_IS, PU_IS_UHXS);
	uint32_t upmcrs = (ufs_rd(REG_HCS) >> 8) & 7;
	return upmcrs == 1 ? 0 : (int)(0x200 | upmcrs);
}

static void
pandora_ufs_gpt(void)
{
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	ppnum_t pn = 0;
	int error = ENXIO;

	if (SecureDTLookupEntry(NULL, "/sweet-ufs", &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t) || reg[0] != PU_UFS_PA) {
		printf("PANDORA UFS: no /sweet-ufs node at 0x%x\n", PU_UFS_PA);
		goto stop;
	}
	su.regs = ml_io_map(reg[0], reg[1]);
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("PANDORA UFS: no contiguous DMA memory\n");
		goto stop;
	}
	pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	su.dma_pa = ptoa_64(pn);
	if (!pn || ((su.dma_pa + DMA_SIZE - 1) >> 36)) {
		printf("PANDORA UFS: DMA at 0x%llx is outside the SMMU's 36-bit range\n", su.dma_pa);
		goto stop;
	}
	su.lun = 0;
	su.secsize = DEV_BSIZE;

	pandora_ufs_clocks();
	lck_mtx_lock(&sweet_ufs_lock);
	pandora_ufs_state("before");
	pandora_ufs_link("before");
	error = ufs_take_over_host();
	printf("PANDORA UFS: take over host: %d (DMA at 0x%llx)\n", error, su.dma_pa);
	if (!error) {
		error = pandora_h8_exit();
		printf("PANDORA UFS: hibernate exit: %x (HCS=%08x IS=%08x)\n", error,
		    ufs_rd(REG_HCS), ufs_rd(REG_IS));
		pandora_ufs_link("awake");
	}
	if (!error) {
		/*
		 * With the link awake LUN 0 answers TEST UNIT READY with CHECK CONDITION,
		 * sense NOT READY 04/02 ("initializing command required"): the bootloader also
		 * left the device in a low-power mode. START STOP UNIT, power condition ACTIVE,
		 * to the UFS device well-known LUN 0xD0, exactly as Linux on resume
		 * (ufshcd_set_dev_pwr_mode) and Fuxi's init; the only power command ufs_scsi's
		 * filter lets through. No data.
		 */
		static const uint8_t active[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
		su.lun = 0xd0;
		for (int i = 0; i < 3 && (error = ufs_scsi(active, sizeof(active), 0, false)); i++) {
			printf("PANDORA UFS: START STOP UNIT (ACTIVE) try %d: %d\n", i + 1, error);
		}
		su.lun = 0;
		printf("PANDORA UFS: START STOP UNIT (ACTIVE): %d\n", error);
	}
	if (!error) {
		static const uint8_t tur[6] = { 0x00 };
		/* The first command after the bootloader may report a unit attention. */
		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
			printf("PANDORA UFS: TEST UNIT READY try %d: %d\n", i + 1, error);
		}
		printf("PANDORA UFS: TEST UNIT READY: %d\n", error);
		if (error) {
			pandora_ufs_state("after");
		}
	}
	if (!error) {
		error = pandora_print_gpt();
	}
	lck_mtx_unlock(&sweet_ufs_lock);
stop:
	printf("PANDORA UFS: GPT read %s (%d), nothing written. Hold power to reboot.\n",
	    error ? "FAILED" : "done", error);
	for (;;) {
		delay(1000000);
	}
}

#endif /* PANDORA */

static int
sweet_ufs_init(void)
{
#if defined(FUXI) && !defined(PANDORA)
    uint32_t requested=0;
    if (!PE_parse_boot_argn("fuxi_ufs_probe", &requested, sizeof(requested)) || requested!=1)
        return ENXIO;
    vm_offset_t gcc=ml_io_map(0x177000,0x1000);
    if (!gcc) return ENOMEM;
    volatile uint32_t *ahb=(volatile uint32_t *)(gcc+0x24);
    uint32_t old=*ahb;
    if (!(old&1) || !(*(volatile uint32_t *)(gcc+4)&0x80000000) ||
        ((*(volatile uint32_t *)(gcc+0x18)|*(volatile uint32_t *)(gcc+0x68))&0x80000000)) {
        printf("FUXI UFS: power/AXI/UniPro not ready\n"); return ENXIO;
    }
    *ahb=old&~2u; /* Disable only automatic AHB gating, verified by native probe-09. */
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t deadline;
    clock_interval_to_deadline(1,NSEC_PER_MSEC,&deadline);
    while ((*ahb&0x80000000) && mach_absolute_time()<deadline) __asm__ volatile("yield");
    if (*ahb&0x80000000) { *ahb=old; return ETIMEDOUT; }
#endif
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	char want[64] = "userdata";
	int error;


#if defined(FUXI) && !defined(PANDORA)
    const char *ufs_node="/fuxi-ufs";
#else
    const char *ufs_node="/sweet-ufs";
#endif
    if (SecureDTLookupEntry(NULL, ufs_node, &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("SWEET UFS: no /sweet-ufs node in the device tree\n");
		return ENXIO;
	}
	PE_parse_boot_argn("ufsroot", want, sizeof(want));
	uint32_t rw = 0;
	PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
#if defined(FUXI)
    /* Writes need the extent-mapped root on userdata (checked after the GPT read). */
    if (strcmp(want, "userdata") != 0) rw=0;
#endif
	uint32_t cache = 0, wait = 0;
	PE_parse_boot_argn("ufscache", &cache, sizeof(cache));
	PE_parse_boot_argn("ufswait", &wait, sizeof(wait));
	su.cache = (cache == 1);
	su.wait = (wait == 1);

	su.regs = ml_io_map(reg[0], reg[1]);
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("SWEET UFS: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	if (!pn) {
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
#if defined(PANDORA)
	if ((su.dma_pa + DMA_SIZE - 1) >> 36) {
		printf("PANDORA UFS: DMA at 0x%llx is outside the SMMU's 36-bit range\n", su.dma_pa);
		return ENXIO;
	}
#endif
	su.lun = 0;
	su.secsize = DEV_BSIZE;

	lck_mtx_lock(&sweet_ufs_lock);
#if defined(FUXI)
	printf("FUXI UFS diagnostic: CAP=0x%x HCS=0x%x HCE=0x%x DMA=0x%llx\n",
        ufs_rd(REG_CAP),ufs_rd(REG_HCS),ufs_rd(REG_HCE),su.dma_pa);
#endif
    error = ufs_take_over_host();
#if defined(PANDORA)
    if (!error) {
        error = pandora_h8_exit();
        printf("PANDORA UFS: hibernate exit: %x\n", error);
    }
#endif
#if defined(FUXI)
    if (!error) {
        static const uint8_t active[6]={0x1b,0,0,0,0x10,0};
        su.lun=0xd0; /* UFS device well-known LUN, not a block-data LUN. */
        for (int i=0;i<3 && (error=ufs_scsi(active,sizeof(active),0,false));i++) { }
        su.lun=0;
        printf("FUXI UFS device ACTIVE power command result=%d\n",error);
    }
#endif
	if (!error) {
		static const uint8_t tur[6] = { 0x00 };
		/* The first command after the bootloader may report a unit attention. */
		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
	}
	if (!error) {
		error = ufs_find_partition(want);
	}
#if defined(FUXI)
	if (!error && strcmp(want, "userdata") == 0) {
		fx_part_first = su.first_block;
		fx_part_blocks = su.nblocks;
		error = fx_load_extents();
#if defined(PANDORA)
		if (!error) {
			pl_load_extents();
			pf_load_extents();
		}
#endif
		if (!error) {
			/* ufsroot0 is now the pinned file only. */
			su.nblocks = fx_ext[fx_next - 1].file + fx_ext[fx_next - 1].count;
			printf("FUXI UFS: root file in userdata: %u extents, %llu blocks\n",
			    fx_next, su.nblocks);
		}
	}
	if (!fx_root) rw=0;
#endif
	lck_mtx_unlock(&sweet_ufs_lock);
	if (error) {
		return error;
	}

	su.bmajor = bdevsw_add(-1, &sweet_ufs_bdevsw);
	if (su.bmajor < 0) {
		return ENXIO;
	}
	su.cmajor = cdevsw_add_with_bdev(-1, &sweet_ufs_cdevsw, su.bmajor);
	if (su.cmajor < 0) {
		return ENXIO;
	}
	su.bdev = makedev(su.bmajor, 0);
	devfs_make_node(su.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
	devfs_make_node(makedev(su.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");
	/* Only now, with the partition bounds known, can writes be allowed. */
	su.writable = (rw != 0);
	su.ready = true;
	printf("SWEET UFS: \"%s\" on LUN %u: first block 0x%llx, %llu MiB, %s, DMA at 0x%llx\n",
	    want, su.lun, su.first_block, su.nblocks * UFS_BLOCK >> 20,
	    su.writable ? "read-write" : "read-only", su.dma_pa);

#if defined(FUXI)
	/*
	 * Stack sampler only, and only on request. sweet_log_start() stays off: it
	 * would write the tail of ufsroot0, which here is the HFS image itself.
	 */
	char smp[8];
	if (PE_parse_boot_argn("sweetsample", smp, sizeof(smp)) && smp[0] != '-') {
		sweet_sample_start();
	}
#if defined(PANDORA)
	pandora_log_start();
#endif
	/* Touch (bsd/dev/fuxi_touch.c; rails voted by the loader). */
	fuxi_touch_init();
#if defined(PANDORA)
	/* Main screen touch, Synaptics TouchComm (bsd/dev/pandora_touch.c). */
	pandora_touch_init();
	/* Speaker amplifiers, I2C probe only (bsd/dev/pandora_amp.c). */
	pandora_amp_init();
	/* Nezha TAS25xx amplifiers, I2C probe (bsd/dev/pandora_amp_tas.c). */
	pandora_amp_tas_init();
	/* Input self-test, boot-arg pandora_selftest (bsd/dev/pandora_selftest.c). */
	pandora_selftest_init();
	/* Audio DSP bring-up, boot-arg pandora_adsp (bsd/dev/pandora_adsp.c). */
	pandora_adsp_init();
	/* Files from the pinned pack into the root file system (bsd/dev/pandora_files.c). */
	pandora_files_init();
	/* Adreno 840 bring-up, boot-arg pandora_gpu (bsd/dev/pandora_gpu.c). */
	pandora_gpu_init();
	/* CPU performance probe, boot-arg pandora_cpu (bsd/dev/pandora_cpu.c). */
	pandora_cpu_init();
	/* Board thermistors, read only, boot-arg pandora_therm (bsd/dev/pandora_therm.c). */
	pandora_therm_init();
	/* USB controller handover state, read only, boot-arg pandora_usb (bsd/dev/pandora_usb.c). */
	pandora_usb_init();
	/* Bluetooth UART probe / HCI Reset, boot-arg pandora_bt (bsd/dev/pandora_bt.c). */
	pandora_bt_init();
	/* Camera Stage C-1 read-only CCI diag, boot-arg pandora_camera (bsd/dev/pandora_camera.c). */
	pandora_camera_init();
	/* The modem (MSS), boot-arg pandora_mpss (bsd/dev/pandora_mpss.c). Last of the DSPs: it
	 * needs the firmware partitions, which pandora_fw.c mounts through the UFS queue this file
	 * has just proved working. */
	pandora_mpss_init();
	/* USB gadget probe / start, boot-arg sweetusb (bsd/dev/sweet_usb.c).
	 * Previously only called on non-FUXI boards; Nezha needs it too for device-mode USB. */
	sweet_usb_probe();
#endif
	/* Power / volume keys (bsd/dev/fuxi_keys.c, SPMI arbiter v7). */
	fuxi_keys_init();
	/* WCN7850 PCIe0/MHI probe, boot-arg fuxiwlan (bsd/dev/fuxi_wlan.c). */
	fuxi_wlan_init();
#else
	sweet_log_start();
	sweet_sample_start();
	/* Input drivers (HID services in iokit/Kernel/arm/hid/SweetHID.cpp). */
	sweet_keys_init();
	sweet_touch_init();
	sweet_usb_probe();
#endif
	return 0;
}

#if defined(PANDORA)
/*
 * pandora_ufs_probe=3: the real driver init (partition from boot-arg ufsroot, read-only
 * unless ufsrw=1), then one READ of the partition's block 1. For ufsroot=super that block
 * holds the Android logical-partition geometry, magic "gDla" = 67 44 6c 61. Stops for the
 * photo.
 */
static void
pandora_ufs_driver_test(void)
{
	int error = sweet_ufs_init();
	printf("PANDORA UFS: driver init: %d\n", error);
	if (!error) {
		const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
		lck_mtx_lock(&sweet_ufs_lock);
		error = ufs_read_blocks(su.first_block + 1, 1);
		printf("PANDORA UFS: partition block 1 (device block 0x%llx) read: %d\n",
		    su.first_block + 1, error);
		if (!error) {
			printf("PANDORA UFS: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
			    b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
		}
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	printf("PANDORA UFS: driver test %s (%d), %s. Hold power to reboot.\n",
	    error ? "FAILED" : "done", error, su.writable ? "WRITABLE" : "read-only");
	for (;;) {
		delay(1000000);
	}
}
#endif

#if defined(PANDORA)
/*
 * tools/pinfile pattern(): the 4 KiB test block at file offset `logical` whose raw position
 * is `physical` bytes into userdata. Must stay byte-identical to pinfile.c.
 */
static void
pandora_pattern(uint8_t *b, uint64_t logical, uint64_t physical)
{
	memset(b, 0, UFS_BLOCK);
	int n = snprintf((char *)b, 64, "IOSPANDORA RAWTEST v1 L=%016llx P=%016llx\n",
	    (unsigned long long)logical, (unsigned long long)physical);
	uint64_t x = logical * 6364136223846793005ull + 1442695040888963407ull;
	for (unsigned k = (unsigned)n; k < UFS_BLOCK; k++) {
		x = x * 6364136223846793005ull + 1442695040888963407ull;
		b[k] = (uint8_t)(x >> 56);
	}
}

/*
 * pandora_ufs_probe=4: the pinned test file in userdata (ADT fuxi-root-extents from
 * pinfile's extent JSON) through the real driver: init with ufsroot=userdata (read-only),
 * read every file block through the extent map (fx_map) and compare it with the pattern
 * pinfile wrote raw from Android. Stops for the photo.
 */
static void
pandora_ufs_extent_test(void)
{
	static uint8_t want[UFS_BLOCK];
	uint64_t good = 0, bad = 0, firstbad = UINT64_MAX;
	int error = sweet_ufs_init();
	printf("PANDORA UFS: driver init (userdata extent file): %d, %u extents, %llu blocks\n",
	    error, fx_next, su.nblocks);
	if (!error && !fx_root) {
		error = ENXIO;
	}
	if (!error) {
		const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
		lck_mtx_lock(&sweet_ufs_lock);
		for (uint64_t blk = 0; blk < su.nblocks && !error;) {
			uint64_t lba, run;
			if (!fx_map(blk, &lba, &run)) {
				error = EINVAL;
				break;
			}
			uint64_t left = su.nblocks - blk;
			uint32_t n = (uint32_t)MIN(MIN(run, left), (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
			error = ufs_read_blocks(lba, n);
			if (!error && blk == 0) {
				printf("PANDORA UFS: block 0 says: %.59s\n", (const char *)b);
			}
			for (uint32_t i = 0; !error && i < n; i++) {
				pandora_pattern(want, (blk + i) * UFS_BLOCK, (lba + i - fx_part_first) * UFS_BLOCK);
				if (memcmp(b + (size_t)i * UFS_BLOCK, want, UFS_BLOCK) == 0) {
					good++;
				} else if (bad++ == 0) {
					firstbad = blk + i;
				}
			}
			blk += n;
		}
		lck_mtx_unlock(&sweet_ufs_lock);
		printf("PANDORA UFS: blocks matching pinfile's pattern: %llu, not matching: %llu (first bad %lld)\n",
		    good, bad, firstbad == UINT64_MAX ? -1LL : (long long)firstbad);
		if (!error && bad) {
			error = EIO;
		}
	}
	printf("PANDORA UFS: extent test %s (%d), %s. Hold power to reboot.\n",
	    error ? "FAILED" : "done", error, su.writable ? "WRITABLE" : "read-only");
	for (;;) {
		delay(1000000);
	}
}
#endif

#if defined(FUXI)
void fuxi_storage_probe(void);
void fuxi_storage_probe(void)
{
#if defined(PANDORA)
 uint32_t probe=0;
 if (PE_parse_boot_argn("pandora_ufs_probe",&probe,sizeof(probe))) {
  if (probe==1) pandora_ufs_probe();
  if (probe==2) pandora_ufs_gpt();
  if (probe==3) pandora_ufs_driver_test();
  if (probe==4) pandora_ufs_extent_test();
 }
#endif
 uint32_t requested=0;
 if (!PE_parse_boot_argn("fuxi_ufs_probe",&requested,sizeof(requested)) || requested!=1) return;
 int error=sweet_ufs_init();
 printf("FUXI UFS read-only probe result=%d\n",error);
 if (!error) printf("FUXI UFS GPT bounds: first=0x%llx count=0x%llx (4K blocks)\n",su.first_block,su.nblocks);
}
#endif

/*
 * Persistent console log ("sweetlog"). Filming the phone screen is the only
 * other way to see the console, so every character that reaches the
 * console (kernel printf and /dev/console writes of daemons, both through
 * _cnputs) is also kept in a 4 MiB ring, and once the partition is known
 * and writable a thread copies new ring blocks to the LAST 4 MiB + 4 KiB of
 * the partition every ufslogsecs seconds (default 10), far behind the HFS
 * image at its start. Device block 0 of that area is a header:
 *   "SWEETLOG" | u32 version 1 | u32 ring size | u64 total bytes written
 *   | u64 flush sequence
 * ring offset of byte n = n % ring size. Read it from a recovery with
 * tools/sweet-log-pull.sh. Disabled with boot-arg sweetlog=0.
 */
#define SWEET_LOG_SIZE          (4u << 20)
#define SWEET_LOG_BLOCKS        (1 + SWEET_LOG_SIZE / UFS_BLOCK)
#define SWEET_LOG_SECS          10u

static char sweet_log_ring[SWEET_LOG_SIZE];
static uint64_t _Atomic sweet_log_total;
static uint64_t _Atomic sweet_log_done;     /* 0258: bytes whose writer has stored them (sweet_log_copy) */
static int sweet_log_chan;
static uint32_t sweet_log_secs = SWEET_LOG_SECS;

/* Called for all console output, any context: never blocks. */
void sweet_log_append(const char *c, int size);

static void
sweet_log_put(const char *c, int size)
{
	if (size <= 0) {
		return;
	}
	uint64_t at = os_atomic_add_orig(&sweet_log_total, (uint64_t)size, relaxed);
	for (int i = 0; i < size; i++) {
        uint64_t slot=(at+(uint64_t)i)%SWEET_LOG_SIZE;
        sweet_log_ring[slot]=c[i];
#if defined(FUXI)
        /* Publish to the isolated native USB monitor, which cannot snoop XNU's cache. */
        if (((uintptr_t)&sweet_log_ring[slot] & 63)==63 || slot==SWEET_LOG_SIZE-1 || i==size-1)
            __asm__ volatile("dc cvac, %0" :: "r"(&sweet_log_ring[slot]) : "memory");
#endif
    }
#if defined(FUXI)
    __asm__ volatile("dc cvac, %0" :: "r"(&sweet_log_total) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
	os_atomic_add(&sweet_log_done, (uint64_t)size, release);
}

/* 0208: each line starts with "[ssssss.mmm] ", the time since the first log byte. */
static uint64_t sweet_log_t0;
static bool sweet_log_bol = true;

static void
sweet_log_stamp(void)
{
	uint64_t cnt, frq;
	__asm__ volatile ("isb" ::: "memory");   /* 0209: one per asm, ';' is a comment here */
	__asm__ volatile ("mrs %0, cntvct_el0" : "=r"(cnt));
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(frq));
	if (sweet_log_t0 == 0) {
		sweet_log_t0 = cnt;
	}
	if (frq == 0) {
		return;
	}
	uint64_t ms = (cnt - sweet_log_t0) / (frq / 1000 ? frq / 1000 : 1);
	char p[14] = "[      .   ] ";
	uint64_t s = ms / 1000;
	for (int i = 3, v = (int)(ms % 1000); i >= 1; i--, v /= 10) {
		p[8 + i - 1] = (char)('0' + v % 10);
	}
	for (int i = 6; i >= 1; i--) {
		p[i] = (char)('0' + s % 10);
		s /= 10;
		if (s == 0) {
			break;
		}
	}
	sweet_log_put(p, 13);
}

void
sweet_log_append(const char *c, int size)
{
	int i = 0;
	while (i < size) {
		if (sweet_log_bol) {
			sweet_log_bol = false;
			sweet_log_stamp();
		}
		int j = i;
		while (j < size && c[j] != '\n') {
			j++;
		}
		if (j < size) {
			j++;
			sweet_log_bol = true;
		}
		sweet_log_put(c + i, j - i);
		i = j;
	}
}

/*
 * Copy console bytes [*pos, end) (at most max) for live log streaming
 * (sweet_usb.c, pandora_usb.c). A reader that fell more than the ring behind skips ahead.
 * Returns the byte count; *pos advances.
 * 0258: end is the last moment seen when every byte taken had been stored (sweet_log_done
 * == sweet_log_total): sweet_log_put takes its place before it stores the bytes, and usb9's
 * serial log got 13 NULs where a timestamp was still to come. sweet_log_copy_any goes up to
 * every byte taken, for the last copy before a reset.
 */
static uint64_t sweet_log_safe;

static uint32_t
sweet_log_copy_to(uint64_t *pos, char *out, uint32_t max, uint64_t total)
{
	if (total < *pos) {
		return 0;
	}
	if (total - *pos > SWEET_LOG_SIZE) {
		*pos = total - SWEET_LOG_SIZE;
	}
	uint32_t n = (uint32_t)MIN((uint64_t)max, total - *pos);
	for (uint32_t i = 0; i < n; i++) {
		out[i] = sweet_log_ring[(*pos + i) % SWEET_LOG_SIZE];
	}
	*pos += n;
	return n;
}

uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);

uint32_t
sweet_log_copy(uint64_t *pos, char *out, uint32_t max)
{
	const uint64_t done = os_atomic_load(&sweet_log_done, acquire);
	const uint64_t total = os_atomic_load(&sweet_log_total, relaxed);
	uint64_t safe = __atomic_load_n(&sweet_log_safe, __ATOMIC_RELAXED);
	while (done == total && safe < total &&
	    !__atomic_compare_exchange_n(&sweet_log_safe, &safe, total, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	return sweet_log_copy_to(pos, out, max, __atomic_load_n(&sweet_log_safe, __ATOMIC_RELAXED));
}

uint32_t sweet_log_copy_any(uint64_t *pos, char *out, uint32_t max);

uint32_t
sweet_log_copy_any(uint64_t *pos, char *out, uint32_t max)
{
	return sweet_log_copy_to(pos, out, max, os_atomic_load(&sweet_log_total, relaxed));
}

uint64_t sweet_log_position(void);

uint64_t
sweet_log_position(void)
{
	return os_atomic_load(&sweet_log_total, relaxed);
}

struct sweet_log_header {
	char magic[8];
	uint32_t version, size;
	uint64_t total, seq;
};

static void
sweet_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t base = su.first_block + su.nblocks - SWEET_LOG_BLOCKS;
	uint64_t flushed = 0, seq = 0;
	void *bounce = (void *)(su.dma + DMA_BOUNCE);

	printf("SWEET LOG: console log to the last %u KiB of the partition (block 0x%llx)\n",
	    SWEET_LOG_BLOCKS * UFS_BLOCK >> 10, base);
	for (;;) {
		(void)tsleep(&sweet_log_chan, PZERO, "sweetlog", hz * (int)sweet_log_secs);
		uint64_t total = os_atomic_load(&sweet_log_total, relaxed);
		if (total == flushed) {
			continue;
		}
		uint64_t pos = total - flushed >= SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : flushed;
		int error = 0;

		lck_mtx_lock(&sweet_ufs_lock);
		while (pos < total && !error) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t blk = off / UFS_BLOCK;
			uint64_t need = ((uint64_t)off % UFS_BLOCK + (total - pos) + UFS_BLOCK - 1) / UFS_BLOCK;
			uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(SWEET_LOG_SIZE / UFS_BLOCK - blk)),
			    (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
			memcpy(bounce, sweet_log_ring + (uint64_t)blk * UFS_BLOCK, n * UFS_BLOCK);
			error = ufs_write_blocks(base + 1 + blk, n);
			pos += (uint64_t)(blk + n) * UFS_BLOCK - off;
		}
		if (!error) {
			struct sweet_log_header h = {
				.magic = { 'S', 'W', 'E', 'E', 'T', 'L', 'O', 'G' },
				.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++seq,
			};
			bzero(bounce, UFS_BLOCK);
			memcpy(bounce, &h, sizeof(h));
			error = ufs_write_blocks(base, 1);
		}
		if (!error) {
			error = ufs_sync_cache();
		}
		lck_mtx_unlock(&sweet_ufs_lock);
		if (error) {
			printf("SWEET LOG: write failed (%d), stopping\n", error);
			return;
		}
		flushed = total;
	}
}

static void
sweet_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	PE_parse_boot_argn("sweetlog", &on, sizeof(on));
	if (!on || !su.writable || su.nblocks < 2 * SWEET_LOG_BLOCKS) {
		return;
	}
	PE_parse_boot_argn("ufslogsecs", &sweet_log_secs, sizeof(sweet_log_secs));
	if (sweet_log_secs == 0 || sweet_log_secs > 60) {
		sweet_log_secs = SWEET_LOG_SECS;
	}
	if (kernel_thread_start(sweet_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#if defined(PANDORA)
/*
 * Unattended runs on the 17 Pro (nobody to film the screen or to hold the power key):
 *
 * 1. Persistent console log in its own pinned file in userdata (ADT /chosen
 *    "pandora-log-extents" {file, partition, count} 4 KiB blocks + "pandora-log-blocks",
 *    made by tools/mkadt_pandora.py --log-extents from tools/pinfile's JSON). File block 0
 *    is a header, blocks 1..1024 hold sweet_log_ring (4 MiB):
 *      "PANDORLG" | u32 version 1 | u32 ring size | u64 total bytes | u64 flush seq
 *    ring offset of byte n = n % ring size (tools/pandora_log.py decodes it). Written
 *    every pandora_logsecs seconds (default 3) and once more from the restart hook, so a
 *    panic's text is kept. Needs ufsrw=1; fx_write_allowed accepts exactly these blocks.
 * 2. PE_halt_restart = PSCI SYSTEM_RESET: a panic (with debug= not containing DB_NMI 0x4),
 *    an iOS reboot, or boot-arg pandora_reboot_after=N seconds reset the phone, which
 *    then boots Android again.
 */
extern int (*PE_halt_restart)(unsigned int type);
#define PL_RING_BLOCKS  (SWEET_LOG_SIZE / UFS_BLOCK)

static bool pl_ready;
static uint64_t pl_flushed, pl_seq;
static int pl_chan;

#if defined(PANDORA)
extern void pandora_usb_final(void);
extern void pandora_amp_final(const char *why);   /* bsd/dev/pandora_amp.c, 0298 */
extern void sweet_bl_final(void);       /* SweetFramebuffer.cpp, 0263 */
extern void pandora_mpss_quiesce(void); /* bsd/dev/pandora_mpss.c */
#endif

static void
pl_psci_reset(void)
{
#if defined(PANDORA)
	/* the panel back at its level from before iOS (0263), then the USB serial log's last bytes
	 * (bsd/dev/pandora_usb.c; nothing without pandora_usb=2) */
	sweet_bl_final();
	pandora_usb_final();
#endif
	register uint64_t x0 __asm__("x0") = 0x84000009ULL;     /* PSCI SYSTEM_RESET */
	__asm__ volatile("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
	for (;;) {
		__builtin_arm_wfe();
	}
}

/* Write ring bytes not yet on disk, then the header. Caller owns the UFS host. */
static int
pl_flush(void)
{
	uint64_t total = os_atomic_load(&sweet_log_total, relaxed);
	if (total == pl_flushed) {
		return 0;
	}
	void *bounce = (void *)(su.dma + DMA_BOUNCE);
	uint64_t pos = total - pl_flushed >= SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : pl_flushed;
	int error = 0;
	while (pos < total && !error) {
		uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
		uint32_t blk = off / UFS_BLOCK;
		uint64_t need = ((uint64_t)off % UFS_BLOCK + (total - pos) + UFS_BLOCK - 1) / UFS_BLOCK;
		uint64_t lba, run;
		if (!pl_map(1 + blk, &lba, &run)) {
			return EINVAL;
		}
		uint32_t n = (uint32_t)MIN(MIN(MIN(need, (uint64_t)(PL_RING_BLOCKS - blk)), run),
		    (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
		memcpy(bounce, sweet_log_ring + (uint64_t)blk * UFS_BLOCK, (size_t)n * UFS_BLOCK);
		error = ufs_write_blocks(lba, n);
		pos += (uint64_t)(blk + n) * UFS_BLOCK - off;
	}
	if (!error) {
		struct sweet_log_header h = {
			.magic = { 'P', 'A', 'N', 'D', 'O', 'R', 'L', 'G' },
			.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++pl_seq,
		};
		uint64_t lba, run;
		if (!pl_map(0, &lba, &run)) {
			return EINVAL;
		}
		bzero(bounce, UFS_BLOCK);
		memcpy(bounce, &h, sizeof(h));
		error = ufs_write_blocks(lba, 1);
	}
	if (!error) {
		error = ufs_sync_cache();
	}
	if (!error) {
		pl_flushed = total;
	}
	return error;
}

/*
 * Frame dumps (pandora_fbdump, iokit/Kernel/arm/SweetFramebuffer.cpp) go to the log file
 * after its header and 4 MiB ring. State: 0 free, 1 being filled by AppleCLCD::present,
 * 2 waiting for the log thread to write it.
 */
#define PFD_FIRST_BLOCK (1 + SWEET_LOG_SIZE / UFS_BLOCK)
#define PFD_SIZE        (SWEET_LOG_SIZE - UFS_BLOCK)
static uint8_t pfd_buf[PFD_SIZE];
static _Atomic uint32_t pfd_state;
static uint32_t pfd_len;

uint8_t *pandora_fbdump_begin(uint32_t *cap);
void pandora_fbdump_commit(uint32_t len);

uint8_t *
pandora_fbdump_begin(uint32_t *cap)
{
	uint32_t expected = 0;
	if (!pl_ready || pl_blocks < PFD_FIRST_BLOCK + PFD_SIZE / UFS_BLOCK ||
	    !os_atomic_cmpxchg(&pfd_state, expected, 1, acquire)) {
		return NULL;
	}
	*cap = PFD_SIZE;
	return pfd_buf;
}

void
pandora_fbdump_commit(uint32_t len)
{
	pfd_len = MIN(len, (uint32_t)PFD_SIZE);
	os_atomic_store(&pfd_state, len ? 2 : 0, release);
}

/* Write a finished dump. Caller owns the UFS host. */
static int
pfd_write(void)
{
	void *bounce = (void *)(su.dma + DMA_BOUNCE);
	uint32_t blocks = (pfd_len + UFS_BLOCK - 1) / UFS_BLOCK, done = 0;
	int error = 0;
	while (done < blocks && !error) {
		uint64_t lba, run;
		if (!pl_map(PFD_FIRST_BLOCK + done, &lba, &run)) {
			return EINVAL;
		}
		uint32_t n = (uint32_t)MIN(MIN((uint64_t)(blocks - done), run),
		    (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
		bzero(bounce, (size_t)n * UFS_BLOCK);
		memcpy(bounce, pfd_buf + (size_t)done * UFS_BLOCK,
		    MIN((size_t)n * UFS_BLOCK, (size_t)pfd_len - (size_t)done * UFS_BLOCK));
		error = ufs_write_blocks(lba, n);
		done += n;
	}
	return error ? error : ufs_sync_cache();
}

static int
pandora_halt_restart(unsigned int type)
{
	/* kPEHaltCPU 0, kPERestartCPU 1, kPEPanicRestartCPU 4, kPEPanicRestartCPUNoCallouts 9 */
	if (type != 0 && type != 1 && type != 4 && type != 9) {
		return 0;
	}
	/*
	 * The modem first, and before the final log flush: PAS_SHUTDOWN is a TrustZone call that can
	 * take a while, and if it is skipped the modem is still running when PSCI drops the phone — the
	 * next boot then finds stale SMP2P words and pandora_mpss.c refuses to start it without
	 * pandora_mpss_again. Its own printed lines land in the flush below.
	 */
	pandora_mpss_quiesce();
	if (pl_ready) {
		/* Everything else is stopped (panic) or going down: no lock. Let a command
		 * still in slot 0 finish first. */
		for (int i = 0; i < 100000 && (ufs_rd(REG_UTRLDBR) & 1); i++) {
			delay(1);
		}
		printf("PANDORA: restart type %u, final log flush %d\n", type, pl_flush());
		(void)pl_flush();
	}
	pl_psci_reset();
	return 0;
}

static uint64_t
pio_ms(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / NSEC_PER_MSEC;
}

/* One line per interval: the driver's work since the last line (sweet_ufs_lock held). */
static void
pio_print(uint64_t interval)
{
	static struct pandora_io last;
	struct pandora_io d = {
		.rd_cmds = pio.rd_cmds - last.rd_cmds, .rd_bytes = pio.rd_bytes - last.rd_bytes,
		.wr_cmds = pio.wr_cmds - last.wr_cmds, .wr_bytes = pio.wr_bytes - last.wr_bytes,
		.other_cmds = pio.other_cmds - last.other_cmds, .bufs = pio.bufs - last.bufs,
		.dev_time = pio.dev_time - last.dev_time, .scsi_time = pio.scsi_time - last.scsi_time,
		.lock_wait = pio.lock_wait - last.lock_wait,
	};
	last = pio;
	uint64_t ms = pio_ms(interval), dev = pio_ms(d.dev_time);
	printf("PANDORA IO: %llu ms: bufs %llu, read %llu cmds %llu KiB, write %llu cmds %llu KiB, "
	    "other %llu; device %llu ms (%llu%%), max %llu us; driver %llu ms; lock wait %llu ms\n",
	    ms, d.bufs, d.rd_cmds, d.rd_bytes >> 10, d.wr_cmds, d.wr_bytes >> 10, d.other_cmds,
	    dev, ms ? dev * 100 / ms : 0, pio_ms(pio.max_dev * 1000), pio_ms(d.scsi_time),
	    pio_ms(d.lock_wait));
	pio.max_dev = 0;
}

static void
pl_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t secs = 3, reboot_after = 0, iostats = 30;
	PE_parse_boot_argn("pandora_logsecs", &secs, sizeof(secs));
	PE_parse_boot_argn("pandora_iostats", &iostats, sizeof(iostats));
	PE_parse_boot_argn("pandora_reboot_after", &reboot_after, sizeof(reboot_after));
	if (secs == 0) {
		secs = 3;
	}
	uint64_t start = mach_absolute_time(), limit = 0;
	if (reboot_after) {
		nanoseconds_to_absolutetime((uint64_t)reboot_after * NSEC_PER_SEC, &limit);
	}
	printf("PANDORA LOG: console log to the pinned log file every %u s%s%u\n", secs,
	    reboot_after ? ", reset after s " : "", reboot_after);
	uint64_t io_every = 0, io_last = start;
	if (pl_blocks > PFD_FIRST_BLOCK) {
		/* No dump from an earlier boot may be taken for this one's. */
		uint64_t lba, run;
		lck_mtx_lock(&sweet_ufs_lock);
		if (pl_map(PFD_FIRST_BLOCK, &lba, &run)) {
			bzero((void *)(su.dma + DMA_BOUNCE), UFS_BLOCK);
			(void)ufs_write_blocks(lba, 1);
		}
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	/*
	 * 0599 (lane10 C0): take the first log slot here, not at the first 3 s tick, and print how
	 * long the lock took.  A full-MPSS boot resets at ~34 s with the previous ring byte-identical;
	 * this separates "the log thread never got the lock" from "the log path itself is dead".
	 * It does not change the boot thread: this is the log thread's own first write attempt.
	 */
	uint64_t slot0 = mach_absolute_time();
	lck_mtx_lock(&sweet_ufs_lock);
	int first = pl_flush();
	lck_mtx_unlock(&sweet_ufs_lock);
	uint64_t slot_total = os_atomic_load(&sweet_log_total, relaxed);
	printf("PANDORA LOG: MARK first slot %d wait %llu ms total %llu\n", first,
	    pio_ms(mach_absolute_time() - slot0), slot_total);
	nanoseconds_to_absolutetime((uint64_t)iostats * NSEC_PER_SEC, &io_every);
	for (;;) {
		(void)tsleep(&pl_chan, PZERO, "pandoralog", hz * (int)secs);
		/*
		 * 0504: the bounded reset must not be hostage to the log file.
		 *
		 * The deadline used to be checked at the bottom of this loop, after pl_flush(), and
		 * one failed write returned from this thread entirely.  pl_flush() ->
		 * ufs_write_blocks() -> ufs_scsi() is a blocking disk write that can return
		 * ETIMEDOUT, so a single transient failure silently cancelled pandora_reboot_after
		 * for the rest of the boot: the phone stayed in iOS with USB enumerated until
		 * somebody reset it by hand (2026-11-21, eight hours, every other lane blocked).
		 *
		 * So the deadline is checked first, before anything touches the disk, and a write
		 * failure only stops the logging -- never the reset.
		 */
		if (limit && mach_absolute_time() - start >= limit) {
			printf("PANDORA: pandora_reboot_after=%u reached, shutting down cleanly\n", reboot_after);
			/* A bounded trial is a normal shutdown, not a panic. Non-journaled HFS
			 * bitmap buffers use delayed writes: resetting here can persist catalog
			 * extents without their allocation bits and let the next boot reuse live data.
			 * Use the existing process-stop/sync/unmount/buffer-drain path without the
			 * UFS lock held. Its final PE_halt_restart still drains the console and resets.
			 * Never fall back to an unsynced reset if another shutdown owns the system. */
			int shutdown_error = reboot_kernel(RB_AUTOBOOT, NULL);
			printf("PANDORA: orderly timed shutdown returned %d; no forced reset\n", shutdown_error);
			limit = 0; /* do not repeat a shutdown request; retain console evidence */
		}
		/*
		 * Logging has stopped (a write failed once): keep waking up so the deadline above
		 * keeps firing, but stay off the disk entirely from here on.
		 */
		if (!pl_ready) {
			continue;
		}
		lck_mtx_lock(&sweet_ufs_lock);
		uint64_t now = mach_absolute_time();
		if (io_every && now - io_last >= io_every) {
			pio_print(now - io_last);
			io_last = now;
		}
		int error = pl_flush();
		if (!error && os_atomic_load(&pfd_state, acquire) == 2) {
			int e = pfd_write();
			printf("PANDORA FBDUMP: %u bytes -> log file block %u: %d\n", pfd_len,
			    PFD_FIRST_BLOCK, e);
			os_atomic_store(&pfd_state, 0, release);
		}
		lck_mtx_unlock(&sweet_ufs_lock);
		if (error) {
			printf("PANDORA LOG: write failed (%d), log stopped\n", error);
			pl_ready = false;
		}
	}
}

/* 0217: write the ring to the log file now (thread context; false when there is no log file). */
bool pandora_log_sync(void);
bool
pandora_log_sync(void)
{
	if (!pl_ready) {
		return false;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int error = pl_flush();
	lck_mtx_unlock(&sweet_ufs_lock);
	return error == 0;
}

static void
pandora_log_start(void)
{
	thread_t thread;
	PE_halt_restart = pandora_halt_restart;
	if (pl_next == 0 || !su.writable) {
		printf("PANDORA LOG: no log file (%u extents, writable %d); restart hook only\n",
		    pl_next, su.writable);
		return;
	}
	pl_ready = true;
	if (kernel_thread_start(pl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif /* PANDORA */


/* Root device for rd=ufsroot0 (IOFindBSDRoot). */
int sweet_ufs_rootdev(dev_t *dev);

int
sweet_ufs_rootdev(dev_t *dev)
{
	if (!su.ready) {
		int error = sweet_ufs_init();
		if (error) {
			return error;
		}
	}
	*dev = su.bdev;
	return 0;
}
#if defined(PANDORA)
/*
 * Firmware pack (tools/mkfwpack.py) in a third pinned userdata file (patch 0144): extents
 * from /chosen pandora-fw-extents / pandora-fw-blocks, same {file, part, count} triples.
 * Read only: pandora_fw_read() for bsd/dev/pandora_adsp.c.
 */
#define PF_MAX_EXTENTS 256
static struct { uint64_t file, part, count; } pf_ext[PF_MAX_EXTENTS];
static unsigned pf_next;
static uint64_t pf_blocks;

static void
pf_load_extents(void)
{
	DTEntry chosen;
	uint64_t const *ext = NULL, *blocks = NULL;
	unsigned int size = 0, bsize = 0;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "pandora-fw-extents", (void const **)&ext, &size) != kSuccess ||
	    SecureDTGetProperty(chosen, "pandora-fw-blocks", (void const **)&blocks, &bsize) != kSuccess ||
	    bsize != sizeof(uint64_t) || size == 0 || size % (3 * sizeof(uint64_t)) ||
	    size / (3 * sizeof(uint64_t)) > PF_MAX_EXTENTS) {
		return;
	}
	unsigned n = size / (3 * sizeof(uint64_t));
	uint64_t want = *blocks, pos = 0;
	for (unsigned i = 0; i < n && pos < want; i++) {
		uint64_t file = ext[3 * i], part = ext[3 * i + 1], count = ext[3 * i + 2];
		if (file != pos || count == 0 || part >= fx_part_blocks || count > fx_part_blocks - part) {
			printf("PANDORA FW: bad extent %u\n", i);
			pf_next = 0;
			return;
		}
		count = MIN(count, want - pos);
		pf_ext[pf_next].file = file;
		pf_ext[pf_next].part = part;
		pf_ext[pf_next].count = count;
		pf_next++;
		pos += count;
	}
	if (pos != want) {
		pf_next = 0;
		printf("PANDORA FW: extents cover 0x%llx of 0x%llx blocks\n", pos, want);
		return;
	}
	pf_blocks = want;
	printf("PANDORA FW: firmware pack in userdata: %u extents, %llu blocks\n", pf_next, pf_blocks);
}

static bool
pf_map(uint64_t blk, uint64_t *lba, uint64_t *run)
{
	for (unsigned i = 0; i < pf_next; i++) {
		if (blk >= pf_ext[i].file && blk - pf_ext[i].file < pf_ext[i].count) {
			uint64_t off = blk - pf_ext[i].file;
			*lba = fx_part_first + pf_ext[i].part + off;
			*run = pf_ext[i].count - off;
			return true;
		}
	}
	return false;
}

/* Copy len bytes at byte offset off of the firmware pack into dst. */
int pandora_fw_read(uint64_t off, void *dst, uint64_t len);
int
pandora_fw_read(uint64_t off, void *dst, uint64_t len)
{
	if (!pf_next || off + len < off || off + len > pf_blocks * UFS_BLOCK) {
		return EINVAL;
	}
	uint8_t *out = dst;
	int error = 0;
	lck_mtx_lock(&sweet_ufs_lock);
	while (len && !error) {
		uint64_t blk = off / UFS_BLOCK, lba, run;
		uint32_t in = (uint32_t)(off % UFS_BLOCK);
		if (!pf_map(blk, &lba, &run)) {
			error = EINVAL;
			break;
		}
		uint64_t need = (in + len + UFS_BLOCK - 1) / UFS_BLOCK;
		uint32_t n = (uint32_t)MIN(MIN(need, run), (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
		error = ufs_read_blocks(lba, n);
		if (error) {
			break;
		}
		uint64_t got = MIN((uint64_t)n * UFS_BLOCK - in, len);
		memcpy(out, (const uint8_t *)(su.dma + DMA_BOUNCE) + in, (size_t)got);
		out += got;
		off += got;
		len -= got;
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

/*
 * 0229: one more GPT partition, read only, on any LUN, for bsd/dev/pandora_adsp.c: the firmware
 * partition modem_<slot> (LUN 4; Android's /vendor/firmware_mnt), as UniXNU-sheng's
 * native_ufs_part_find and native_ufs_part_read. Each call switches su.lun for its commands under
 * sweet_ufs_lock and sets it back to 0; ufs_scsi's filter passes only TEST UNIT READY and READ(10)
 * there, and pandora_part_pread stays inside the partition found. LUN 4 is asked first, so on
 * pandora no other LUN is touched.
 */
/*
 * 0230: several firmware partitions read at the same time. The 0229 calls below kept ONE partition
 * in a single static, which is enough for one reader but not for two: bsd/dev/pandora_mpss.c reads
 * the modem's firmware out of modemfirmware_<slot> while bsd/dev/pandora_adsp.c reads the ADSP's and
 * the IPA's out of modem_<slot>, and either side's find would move the other side's reads onto its
 * own partition -- silently, and into the wrong image. Each reader now has a handle of its own; the
 * two 0229 calls keep working exactly as before, on slot 0.
 */
struct pandora_part {
	uint8_t lun;
	uint64_t first, blocks;
};
#define PANDORA_PART_SLOTS 4
static struct pandora_part pp_slots[PANDORA_PART_SLOTS];
static struct pandora_part *pp = &pp_slots[0];

/* Looks name up on every LUN in turn and fills p; 0 or an errno, leaving p empty on failure. */
static int
part_find_into(const char *name, struct pandora_part *p)
{
	static const uint8_t tur[6] = { 0x00 };
	static const uint8_t order[8] = { 4, 0, 1, 2, 3, 5, 6, 7 };
	int error = ENOENT;
	if (!su.ready) {
		return ENXIO;
	}
	p->blocks = 0;
	lck_mtx_lock(&sweet_ufs_lock);
	for (unsigned i = 0; i < 8 && error; i++) {
		int e = 0;
		uint64_t f = 0, n = 0;
		su.lun = order[i];
		/* The first command to a LUN may report a unit attention. */
		for (int t = 0; t < 3 && (e = ufs_scsi(tur, sizeof(tur), 0, false)); t++) {
		}
		if (!e && !ufs_gpt_lookup(name, &f, &n)) {
			p->lun = order[i];
			p->first = f;
			p->blocks = n;
			error = 0;
		}
	}
	su.lun = 0;
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

/* Copy len bytes at byte offset off of p into dst. */
static int
part_read(struct pandora_part *p, uint64_t off, void *dst, uint64_t len)
{
	if (!p->blocks || off + len < off || off + len > p->blocks * UFS_BLOCK) {
		return EINVAL;
	}
	uint8_t *out = dst;
	int error = 0;
	uint64_t since_yield = 0;
	lck_mtx_lock(&sweet_ufs_lock);
	su.lun = p->lun;
	while (len && !error) {
		uint64_t blk = off / UFS_BLOCK;
		uint32_t in = (uint32_t)(off % UFS_BLOCK);
		uint64_t need = (in + len + UFS_BLOCK - 1) / UFS_BLOCK;
		uint32_t n = (uint32_t)MIN(need, (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
		error = ufs_read_blocks(p->first + blk, n);
		if (error) {
			break;
		}
		uint64_t got = MIN((uint64_t)n * UFS_BLOCK - in, len);
		memcpy(out, (const uint8_t *)(su.dma + DMA_BOUNCE) + in, (size_t)got);
		out += got;
		off += got;
		len -= got;
		/*
		 * 0601 (lane10): a 43 MB segment is read in one part_read() call, and the whole
		 * call holds sweet_ufs_lock.  pl_thread's first flush waits on that lock, so the
		 * ring stays empty until the reset.  Since since_yield is per call, a 1 MiB
		 * threshold never fires when a fragmented FAT returns 16 KiB runs; yield from
		 * the first 16 KiB cluster instead.  The waiter hands off, the log thread runs,
		 * and the read resumes.  67 MiB costs at most 4.1 s of 1 ms delays.
		 */
		since_yield += got;
		if (since_yield >= 16 * 1024) {
			su.lun = 0;
			lck_mtx_unlock(&sweet_ufs_lock);
			delay(1000);
			lck_mtx_lock(&sweet_ufs_lock);
			su.lun = p->lun;
			since_yield = 0;
		}
	}
	su.lun = 0;
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

/* One reader's own partition: finds it, returns a handle to be freed with pandora_part_close(). */
int pandora_part_open(const char *name, struct pandora_part **out);
int
pandora_part_open(const char *name, struct pandora_part **out)
{
	if (!out) {
		return EINVAL;
	}
	*out = NULL;
	for (unsigned i = 0; i < PANDORA_PART_SLOTS; i++) {
		if (!pp_slots[i].blocks) {
			int err = part_find_into(name, &pp_slots[i]);
			if (err) {
				return err;
			}
			*out = &pp_slots[i];
			return 0;
		}
	}
	return EBUSY;   /* four partitions open at once: nobody needs that */
}

int pandora_part_read(struct pandora_part *p, uint64_t off, void *dst, uint64_t len);
int
pandora_part_read(struct pandora_part *p, uint64_t off, void *dst, uint64_t len)
{
	return p ? part_read(p, off, dst, len) : EINVAL;
}

/* The partition's length in bytes (0 for no handle). */
uint64_t pandora_part_size(struct pandora_part *p);
uint64_t
pandora_part_size(struct pandora_part *p)
{
	return p ? p->blocks * UFS_BLOCK : 0;
}

void pandora_part_close(struct pandora_part *p);
void
pandora_part_close(struct pandora_part *p)
{
	if (p && p != pp) {
		p->blocks = 0;
	}
}

int pandora_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int
pandora_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
	int error = part_find_into(name, pp);
	if (!error) {
		*lun = pp->lun;
		*first = pp->first;
		*blocks = pp->blocks;
	}
	return error;
}

/* Copy len bytes at byte offset off of that partition into dst. */
int pandora_part_pread(uint64_t off, void *dst, uint64_t len);
int
pandora_part_pread(uint64_t off, void *dst, uint64_t len)
{
	return part_read(pp, off, dst, len);
}
#endif /* PANDORA */
#endif /* ARM64_BOARD_CONFIG_SWEET */
