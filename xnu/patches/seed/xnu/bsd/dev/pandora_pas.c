/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A signed image loaded into a remote processor's memory and started, for the modem
 * (bsd/dev/pandora_mpss.c) and anything else that needs two stages out of the firmware partition.
 *
 * This is the same sequence bsd/dev/pandora_adsp.c uses (which read it off
 * drivers/remoteproc/qcom_q6v5_pas.c), separated out because the modem needs it twice: canoe's
 * devicetree names TWO images, "modem.mdt\0modem_dtb.mdt", and Linux loads them in that order --
 * the DTB image (pas 38) into q6_mpss_dtb_region, then the main image (pas 4) into mpss_region.
 * Each stage is: metadata (ELF header + program headers, then the hash segment) in plain
 * contiguous memory, PAS_INIT_IMAGE, PAS_MEM_SETUP when the image is relocatable, the segments
 * copied into the carveout, and PAS_AUTH_AND_RESET. Loading the main image without the DTB image
 * first is not an option: the modem would run with no RF configuration.
 *
 * No SHM bridge of our own: the SM8850 kernel's qcom_scm_pas_init_image says the hypervisor
 * creates the bridge for PIL metadata itself and that a buffer already in a bridge makes the call
 * fail (it did: -3145738 from init_image).
 */
#include <sys/param.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <machine/machine_routines.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>
#include <arm/caches_internal.h>
#include "pandora_pas.h"
#include "pandora_fw.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void pandora_scm_call(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t *a0,
    uint64_t *a1);
/* The three-argument form (PAS_MEM_SETUP's pas, base, span); the two-argument one above covers the
 * rest. Both serialize on the same lock and both handle a queued call. */
extern void pandora_scm_call3(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4,
    uint64_t *a0);
extern void pandora_scm_call5(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4,
    uint64_t x5, uint64_t *a0, uint64_t *a1);

/* Defined below; the two INIT_IMAGE call sites above the definitions use them too. */
static void pas_enable_shm_bridge(void);
static uint64_t pas_bridge_create(uint64_t pa, uint64_t size);
static void pas_bridge_delete(uint64_t handle, unsigned pas);
extern void pandora_scm_call5_r3(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4,
    uint64_t x5, uint64_t *a0, uint64_t *a1, uint64_t *a2);
static void pas_release_meta(unsigned pas, vm_offset_t md, uint64_t size, uint64_t bridge);

/*
 * The metadata segment has to stay accessible to the secure world from INIT_IMAGE until
 * AUTH_AND_RESET, from SM8450 onwards:
 *   "some new security enhancements ... require keeping the metadata segment accessible by the
 *    secure world from init_image() until auth_and_reset()"
 *   -- the pas_metadata context series, <https://lkml.org/lkml/2023/5/24/560#1>
 * This file used to free the blob as soon as INIT_IMAGE returned, so even a successful INIT_IMAGE
 * would have been followed by a rejected AUTH.  The blob is now held per pas id and released only
 * after the auth call (or on shutdown, so a failed stage cannot leak it for the whole boot).
 */
#define PAS_META_SLOTS 16
struct pas_meta {
	unsigned pas;
	bool used;
	vm_offset_t md;
	uint64_t size;
	uint64_t bridge;                /* SHM bridge handle over md, or 0 */
};
static struct pas_meta pas_meta[PAS_META_SLOTS];

static void
pas_meta_release(unsigned pas);

/*
 * The PIL metadata blob has to be below 4 GiB.
 *
 * INIT_IMAGE answered 0xffcfffbb (-3145797, "invalid parameter") for every candidate id while the
 * blob sat at 0x8d0... (2026-11-21), and the ceiling ladder below has never found a low page on
 * this phone: the low 4 GiB are the platform's carveouts, so every kmem_alloc_contig() ceiling
 * fails and the blob lands at 0x8caf... (about 37 GiB).  The ladder is a set of failing requests,
 * not a strategy.  What works on this hardware is the reservation the loader already makes for the
 * DSP (/chosen pandora-dsp-shm, mapped by pandora_adsp.c's ad_shm_setup()), so the same shape is
 * used here: /chosen pandora-pil-shm = {pa, size}, 4 KiB pages below 4 GiB, in the free DRAM hole
 * the live FDT leaves outside /chosen dram-base (XNU never allocates from it).
 *
 * One slab per pas id.  A reload of the same image reuses its own slab only after TrustZone has
 * been told to forget the old blob (pas_meta_release() in pas_meta_arena_take()), and a slab that
 * another pas still holds is never reused: the ADSP and the modem load different ids, and their
 * INIT_IMAGE metadata must not overwrite each other before each one's AUTH_AND_RESET.
 *
 * ml_io_map_unmappable() entries are permanent (see the trap on ml_io_unmap() below), so the arena
 * is mapped once for the life of the boot and never freed; pas_meta_free() knows the difference.
 */
#define PAS_META_ARENA_SLAB  (16u << 10)
#define PAS_META_ARENA_SIZE  ((uint64_t)PAS_META_SLOTS * PAS_META_ARENA_SLAB)

static vm_offset_t pas_meta_arena_va;
static uint64_t pas_meta_arena_pa;
static bool pas_meta_arena_tried;

static void
pas_meta_arena_setup(void)
{
	DTEntry chosen;
	const uint64_t *r;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "pandora-pil-shm", (void const **)&r, &size) != kSuccess || size != 16) {
		printf("PANDORA PAS: no pandora-pil-shm in the ADT: metadata uses the kernel allocator\n");
		return;
	}
	if (!r[1] || ((r[0] | r[1]) & 0xfff) || r[1] < PAS_META_ARENA_SIZE || r[0] + r[1] > (1ull << 32)) {
		printf("PANDORA PAS: pandora-pil-shm %#llx + %#llx is not %llu bytes of 4 KiB pages below 4 GiB: "
		    "metadata uses the kernel allocator\n", r[0], r[1], (unsigned long long)PAS_META_ARENA_SIZE);
		return;
	}
	vm_offset_t va = ml_io_map_unmappable((vm_offset_t)r[0], (vm_size_t)PAS_META_ARENA_SIZE, VM_WIMG_IO);
	if (!va) {
		printf("PANDORA PAS: pandora-pil-shm %#llx + %#llx not mapped\n", r[0], r[1]);
		return;
	}
	/*
	 * 0576: the arena is device memory (VM_WIMG_IO), and bzero() reached dc zva on it -- the
	 * cache-line store faulted with ESR 0x96000061 (data abort from the same EL, DFSC 0x21
	 * alignment fault) in the mpsslowmem ring of 2026-11-25 22:35.  Four-byte volatile stores
	 * are what this mapping accepts; the arena is 0x40000 bytes (16 slabs of 16 KiB), cleared
	 * once per boot.
	 */
	volatile uint32_t *arena = (volatile uint32_t *)(void *)va;
	for (size_t cleared = 0; cleared < (size_t)PAS_META_ARENA_SIZE; cleared += sizeof(*arena)) {
		*arena++ = 0;
	}
	pas_meta_arena_va = va;
	pas_meta_arena_pa = r[0];
	printf("PANDORA PAS: metadata arena %#llx + %#llx below 4 GiB, %u slabs of %u bytes\n", r[0],
	    (unsigned long long)PAS_META_ARENA_SIZE, (unsigned)PAS_META_SLOTS, (unsigned)PAS_META_ARENA_SLAB);
}

/* The reserved slab for this pas, or 0 when the caller must fall back to the kernel allocator. */
static vm_offset_t
pas_meta_arena_take(unsigned pas, uint64_t size, uint64_t *pa)
{
	if (!pas_meta_arena_va) {
		return 0;
	}
	if (size > PAS_META_ARENA_SLAB) {
		printf("PANDORA PAS: pas %u metadata is %llu bytes, more than a %u-byte slab\n", pas,
		    (unsigned long long)size, (unsigned)PAS_META_ARENA_SLAB);
		return 0;
	}
	unsigned slot = pas % PAS_META_SLOTS;
	for (unsigned i = 0; i < PAS_META_SLOTS; i++) {
		if (!pas_meta[i].used) {
			continue;
		}
		if (pas_meta[i].pas == pas) {
			/* TrustZone must forget the old blob before its memory is handed out again. */
			pas_meta_release(pas);
			break;
		}
		if (pas_meta[i].md == pas_meta_arena_va + (uint64_t)slot * PAS_META_ARENA_SLAB) {
			printf("PANDORA PAS: arena slab %u is live for pas %u: pas %u falls back to the "
			    "kernel allocator\n", slot, pas_meta[i].pas, pas);
			return 0;
		}
	}
	*pa = pas_meta_arena_pa + (uint64_t)slot * PAS_META_ARENA_SLAB;
	return pas_meta_arena_va + (uint64_t)slot * PAS_META_ARENA_SLAB;
}

/* Free only what kmem_alloc_contig() handed out; the arena lives for the whole boot. */
static void
pas_meta_free(vm_offset_t md, uint64_t size)
{
	if (pas_meta_arena_va && md >= pas_meta_arena_va &&
	    md + size <= pas_meta_arena_va + PAS_META_ARENA_SIZE) {
		return;
	}
	kmem_free(kernel_map, md, (vm_size_t)size);
}

/*
 * One slot per pas.
 *
 * This used to take the first free slot without looking for one already held for the same pas, and
 * pas_meta_release() freed only the first match.  Loading the same image twice in one boot -- which
 * the probes do on purpose, and which a retry after a failed auth also does -- therefore took two
 * slots and leaked one, and after sixteen the "no slot" path below released the new metadata
 * immediately, so the next INIT_IMAGE was handed nothing.  A slot for this pas is now reused: the old
 * one is released first, which is also the only safe order, because TrustZone must be told to forget
 * the old blob before the memory behind it is freed.
 */
static void
pas_meta_hold(unsigned pas, vm_offset_t md, uint64_t size, uint64_t bridge)
{
	pas_meta_release(pas);
	for (unsigned i = 0; i < PAS_META_SLOTS; i++) {
		if (!pas_meta[i].used) {
			pas_meta[i].used = true;
			pas_meta[i].pas = pas;
			pas_meta[i].md = md;
			pas_meta[i].size = size;
			pas_meta[i].bridge = bridge;
			return;
		}
	}
	/* No free slot: release here rather than leak silently. */
	printf("PANDORA PAS: no slot for pas %u's metadata; releasing it now\n", pas);
	pas_bridge_delete(bridge, pas);
	pas_meta_free(md, size);
}

/* Frees every metadata slot held for pas -- only after INIT_IMAGE has been told to forget it. */
static void
pas_meta_release(unsigned pas)
{
	for (unsigned i = 0; i < PAS_META_SLOTS; i++) {
		if (pas_meta[i].used && pas_meta[i].pas == pas) {
			pas_bridge_delete(pas_meta[i].bridge, pas);
			pas_meta[i].bridge = 0;
			pas_meta_free(pas_meta[i].md, pas_meta[i].size);
			pas_meta[i].used = false;
		}
	}
}


/*
 * kmem_alloc_contig's fifth argument is a maximum PHYSICAL PAGE NUMBER (ppnum_t, 32-bit), not a
 * byte address: 0x100000 pages = 4 GiB.  The first version of this constraint passed
 * 0x100000000ull and clang said so -- "implicit conversion from 'unsigned long long' to
 * 'ppnum_t' changes value from 4294967296 to 0" -- which is why the blob still landed at
 * 0x8d0575000 above 4 GiB on the 2026-11-21 run.
 */
#define MD_MAX_PNUM 0x100000u

#define PAS_MAX_SEGMENTS 64
#define PAS_MDT_MAX      0x10000

struct elf32_phdr {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};
#define MDT_TYPE_MASK    (7u << 24)
#define MDT_TYPE_HASH    (2u << 24)
#define MDT_RELOCATABLE  (1u << 27)

#define SCM_FN(svc, cmd)  ((1ULL << 30) | (2ULL << 24) | (((uint64_t)(svc) & 0xff) << 8) | ((cmd) & 0xff))
#define SCM_ARGS(n)       ((uint64_t)(n) & 0xf)
#define SCM_RW            2u
#define SCM_PAS_INIT_IMAGE   SCM_FN(2, 1)
#define SCM_PAS_MEM_SETUP    SCM_FN(2, 2)
#define SCM_PAS_AUTH_AND_RESET SCM_FN(2, 5)
#define SCM_PAS_SHUTDOWN     SCM_FN(2, 6)

static int
mdt_loadable(const struct elf32_phdr *p)
{
	return p->p_type == 1 && (p->p_flags & MDT_TYPE_MASK) != MDT_TYPE_HASH && p->p_memsz;
}

/* Read segment i of base.mdt: from base.bNN (split images) or from the .mdt itself. */
static int
mdt_segment(const char *prefix, const char *base, const struct pandora_fw *mdt, const struct elf32_phdr *p,
    unsigned i, void *dst)
{
	char name[PAS_FW_NAME];
	struct pandora_fw *seg = NULL;
	uint64_t size = 0;

	snprintf(name, sizeof(name), "%s.b%02u", base, i);
	if (pandora_fw_open(prefix, name, &seg, &size) == 0) {
		int err = EINVAL;
		if (size != p->p_filesz) {
			printf("PANDORA PAS: %s is %llu bytes, segment wants %u\n", name, size, p->p_filesz);
		} else {
			err = pandora_fw_file_read(seg, 0, dst, p->p_filesz);
		}
		pandora_fw_close(seg);
		return err;
	}
	if ((uint64_t)p->p_offset + p->p_filesz <= PAS_MDT_MAX) {
		return pandora_fw_file_read((struct pandora_fw *)mdt, p->p_offset, dst, p->p_filesz);
	}
	printf("PANDORA PAS: segment %u of %s missing\n", i, base);
	return ENOENT;
}

/*
 * 0578: fill the metadata arena four bytes at a time.
 *
 * The arena is ml_io_map_unmappable(..., VM_WIMG_IO) -- pmap.c picks CACHE_ATTRINDX_POSTED_COMBINED_
 * REORDERED for it -- and device memory of that attribute accepts a store only at the width of its
 * alignment.  0576 removed the bzero() whose dc zva faulted (ESR 0x96000061, 2026-11-25 22:35); the
 * 2026-11-26 02:33 boot then faulted the same way 0.224 s in at _memmove+0x90, because the generic
 * memcpy() finishes a 148-byte copy with an eight-byte stp at the four-byte-aligned md+0x74 (far
 * 0xfffffff93f499074, lr _pandora_pas_load+0x424).
 *
 * One-byte stores are legal at any address and four-byte stores at four-byte addresses, so the head
 * and the tail go byte by byte and the body word by word; nothing is written past n, and no caller
 * depends on p_filesz being a multiple of four.  The kmem_alloc_contig fallback buffer is ordinary
 * memory and would take memcpy(), but one path for both is what keeps this from growing a second
 * copy bug.
 */
static void
pas_meta_store(vm_offset_t md, uint32_t off, const void *src, uint32_t n)
{
	const uint8_t *s = (const uint8_t *)src;
	vm_offset_t at = md + off;
	uint32_t done = 0;

	while (done < n && (at & 3)) {
		*(volatile uint8_t *)(void *)at = s[done];
		at++;
		done++;
	}
	while (n - done >= 4) {
		*(volatile uint32_t *)(void *)at = (uint32_t)s[done] | ((uint32_t)s[done + 1] << 8) |
		    ((uint32_t)s[done + 2] << 16) | ((uint32_t)s[done + 3] << 24);
		at += 4;
		done += 4;
	}
	while (done < n) {
		*(volatile uint8_t *)(void *)at = s[done];
		at++;
		done++;
	}
}

/*
 * The mdt_segment() read path ends in pandora_fw_file_read(), which memcpy()s into whatever buffer
 * it is handed, so it cannot write the arena either: read the segment into a bounce buffer and
 * store it four bytes at a time.  p_filesz is already bounded by PAS_MDT_MAX (64 KiB) here.
 */
static int
pas_meta_segment(const char *prefix, const char *base, const struct pandora_fw *mdt,
    const struct elf32_phdr *p, unsigned i, vm_offset_t md, uint32_t off)
{
	void *bounce;
	int err;

	if (!p->p_filesz) {
		return 0;
	}
	bounce = kalloc_data(p->p_filesz, Z_WAITOK);
	if (!bounce) {
		return ENOMEM;
	}
	err = mdt_segment(prefix, base, mdt, p, i, bounce);
	if (!err) {
		pas_meta_store(md, off, bounce, p->p_filesz);
	}
	kfree_data(bounce, p->p_filesz);
	return err;
}

/*
 * 0584: flush the metadata through the mapping that owns it.
 *
 * flush_dcache64(pa, size, TRUE) turns the physical address into a virtual one with
 * phystokv_range(), and that function panics for any PA outside the kernel's direct map
 * (osfmk/arm64/arm_vm_init.c:406, "illegal PA").  The reserved PIL arena sits at 0xdf100000,
 * below gPhysBase 0x8c0000000, so the 2026-11-26 13:33 boot died 0.226 s in, immediately after
 * the arena's metadata line:
 *   phystokv_range: illegal PA: 0xdf118000; phys base 0x8c0000000, size 0xbff00000
 * (docs/MPSS3_BOOT_2026-11-26.md).  The arena is written through the VA that
 * ml_io_map_unmappable() returned, so it is flushed through that VA: DC CIVAC over the range,
 * then dsb sy.  No PA->VA conversion happens on this path, and kvtophys() is no alternative --
 * it walks the same direct map and would panic on the identical address.
 *
 * The kmem_alloc_contig() fallback is ordinary kernel memory whose PA does map, and keeps the
 * physical flush, which also drives the external caches through cpu_cache_dispatch.
 */
static void
pas_meta_flush(vm_offset_t md, uint64_t md_pa, uint64_t size, bool reserved)
{
	if (reserved) {
		FlushPoC_DcacheRegion(md, (size_t)size);
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	flush_dcache64((addr64_t)md_pa, (unsigned)size, TRUE);
}

/*
 * One image: metadata to TrustZone, init, mem setup when relocatable, segments into the carveout.
 * Returns 0 or an errno; the caller authenticates separately so a two-stage load can be verified
 * stage by stage.
 */
int
pandora_pas_load(const char *prefix, const char *base, unsigned pas, uint64_t mem_pa, uint64_t mem_size)
{
	char name[PAS_FW_NAME];
	struct pandora_fw *mdt = NULL;
	uint64_t mdt_size = 0;
	int err;

	if (strchr(base, '.')) {
		strlcpy(name, base, sizeof(name));      /* a whole image, e.g. gen80200_zap.mbn */
	} else {
		snprintf(name, sizeof(name), "%s.mdt", base);
	}
	err = pandora_fw_open(prefix, name, &mdt, &mdt_size);
	if (err || mdt_size < 52 || mdt_size > PAS_MDT_MAX) {
		printf("PANDORA PAS: %s missing in %s (%d, %llu bytes)\n", name, prefix, err, mdt_size);
		if (!err) {
			pandora_fw_close(mdt);
		}
		return err ? err : ENOENT;
	}
	uint8_t *hdr = (uint8_t *)kalloc_data(PAS_MDT_MAX, Z_WAITOK);
	if (!hdr) {
		pandora_fw_close(mdt);
		return ENOMEM;
	}
	err = pandora_fw_file_read(mdt, 0, hdr, mdt_size);
	if (err) {
		goto out;
	}
	uint32_t phoff;
	uint32_t phnum;
	memcpy(&phoff, hdr + 28, 4);
	phnum = (uint32_t)(hdr[44] | (hdr[45] << 8));
	if (memcmp(hdr, "\177ELF", 4) || hdr[4] != 1 || phnum < 2 || phnum > PAS_MAX_SEGMENTS ||
	    (uint64_t)phoff + (uint64_t)phnum * sizeof(struct elf32_phdr) > mdt_size) {
		printf("PANDORA PAS: %s is not a 32-bit ELF header (phnum %u)\n", name, phnum);
		err = EINVAL;
		goto out;
	}
	const struct elf32_phdr *ph = (const struct elf32_phdr *)(hdr + phoff);
	unsigned hash = 0;
	uint64_t min = ~0ull, max = 0;
	bool reloc = false;
	for (unsigned i = 0; i < phnum; i++) {
		if (!hash && i && (ph[i].p_flags & MDT_TYPE_MASK) == MDT_TYPE_HASH) {
			hash = i;
		}
		if (!mdt_loadable(&ph[i])) {
			continue;
		}
		reloc = reloc || (ph[i].p_flags & MDT_RELOCATABLE) != 0;
		min = MIN(min, (uint64_t)ph[i].p_paddr);
		max = MAX(max, ((uint64_t)ph[i].p_paddr + ph[i].p_memsz + 0xfff) & ~0xfffull);
	}
	if (!hash || ph[0].p_type == 1 || min == ~0ull) {
		printf("PANDORA PAS: %s: no hash segment\n", name);
		err = EINVAL;
		goto out;
	}
	uint32_t ehdr_size = ph[0].p_filesz;
	uint32_t hash_size = ph[hash].p_filesz;
	uint64_t md_size = ((uint64_t)ehdr_size + hash_size + 0xfff) & ~0xfffull;
	/*
	 * Bound both sizes against the file we actually read.
	 *
	 * p_filesz comes straight out of the .mdt and nothing had compared it with mdt_size, so a
	 * truncated or hostile header could ask this code to
	 *   - copy ehdr_size bytes out of a buffer that only holds mdt_size (a read past the
	 *     allocation, whose end is a page boundary), and
	 *   - allocate up to 4 GiB for the metadata (kmem_alloc_contig on a size derived from the
	 *     file), which on a phone with the low 4 GiB full is a good way to hang the boot.
	 * Neither can happen for the phone's own files -- both are 148+3896 and 948+6304 == the file
	 * size exactly -- so this only refuses input that was already wrong.
	 */
	if (ehdr_size == 0 || hash_size == 0 || ehdr_size > mdt_size || hash_size > mdt_size ||
	    md_size > (4u << 20)) {
		printf("PANDORA PAS: %s: metadata sizes out of range (ehdr %u, hash %u, file %llu)\n",
		    name, ehdr_size, hash_size, (unsigned long long)mdt_size);
		err = EINVAL;
		goto out;
	}
	printf("PANDORA PAS: %s: pas %u, %u segments, hash %u (%u bytes), load %#llx-%#llx%s, carveout %#llx+%#llx\n",
	    name, pas, phnum, hash, hash_size, min, max, reloc ? " relocatable" : "", mem_pa, mem_size);
	if (max - min > mem_size) {
		printf("PANDORA PAS: %s does not fit its carveout\n", name);
		err = EINVAL;
		goto out;
	}
	vm_offset_t md = 0;
	/*
	 * NOT KMA_PERMANENT.
	 *
	 * KMA_PERMANENT sets vmf_permanent on the map entry (osfmk/vm/vm_kern.c:900), and for an
	 * entry in the kernel map osfmk/vm/vm_map.c:8181-8188 panics unconditionally when it is
	 * removed -- "Attempting to remove permanent VM map entry" -- whatever flags the removal
	 * passes.  This buffer is freed at every exit below, so it must not be permanent.
	 *
	 * This is the second half of the same trap that killed the 2026-11-21 step-4 boot: the
	 * unmap panic was found first (patch 0507), and the kmem_free one line later would have
	 * been the next boot's failure.
	 */
	/*
	 * Below 4 GiB on purpose.
	 *
	 * The 2026-11-21 probe sent the same metadata blob for nine different PAS ids and TrustZone
	 * answered 0xffcfffbb (-3145797, "invalid parameter") every time -- including for pas 0, an
	 * id that cannot exist -- so the rejection is about the buffer, not the id.  The blob the
	 * first run used sat at 0x8d19a6000, above 4 GiB, while every address this platform hands
	 * TrustZone for PIL (carveout 0x8aa00000, DTB 0x99500000, IPA 0x99590000) is below it.
	 * kmem_alloc_contig's min_addr/max_addr were both 0, i.e. no constraint at all; give it one.
	 */
	/*
	 * Best effort below 4 GiB, then anywhere.
	 *
	 * 0517 constrained the allocation to max_pnum 0x100000 (4 GiB) on the theory that TrustZone
	 * wants the metadata low.  The 2026-11-22 06:30 boot showed what that actually does on this
	 * phone: the low 4 GiB are entirely taken by the platform's carveouts, so the allocation
	 * failed, every probe printed "no call", and the ladder never even reached INIT_IMAGE -- a
	 * whole window spent proving nothing.  So the constraint stays as a preference and the
	 * unconstrained allocation is the fallback; whichever one happens is printed.
	 */
	/*
	 * A ladder of ceilings, not one ceiling and then none.
	 *
	 * 0517 asked for "below 4 GiB" and the 2026-11-22 06:30 boot showed the low 4 GiB are full of
	 * carveouts, so that request simply failed; 0524 then fell straight back to "anywhere", and
	 * every boot since has put the metadata at 0x8caf... (about 37 GiB).  The 2026-11-23 03:1x
	 * ring prints exactly that, and the secure world refuses the call.
	 *
	 * Walking the ceiling down -- 1 GiB, 2, 3, 4, then anywhere -- costs four failing allocations
	 * at worst and gives the platform every chance to hand back a low page, which is the only part
	 * of this call the code cannot verify before making it.
	 */
	uint64_t md_pa = 0;
	if (!pas_meta_arena_tried) {
		pas_meta_arena_tried = true;
		pas_meta_arena_setup();
	}
	md = pas_meta_arena_take(pas, md_size, &md_pa);
	bool reserved = md != 0;
	bool low = reserved;
	if (!reserved) {
		static const ppnum_t ceilings[] = { 0x40000u, 0x80000u, 0xc0000u, MD_MAX_PNUM };
		for (unsigned i = 0; i < sizeof(ceilings) / sizeof(ceilings[0]) && !low; i++) {
			if (kmem_alloc_contig(kernel_map, &md, (vm_size_t)md_size, PAGE_MASK, ceilings[i], 0,
			    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
				low = true;
			}
		}
		if (!low && kmem_alloc_contig(kernel_map, &md, (vm_size_t)md_size, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			printf("PANDORA PAS: %s: no metadata buffer (%u bytes), not even unconstrained\n",
			    name, (unsigned)md_size);
			err = ENOMEM;
			goto out;
		}
		if (!low) {
			printf("PANDORA PAS: %s: metadata does not fit below 4 GiB at any ceiling, allocated "
			    "above\n", name);
		}
		md_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)md));
	}
	printf("PANDORA PAS: %s: metadata %u bytes at %#llx, blob %#llx (%s)\n", name,
	    ehdr_size + hash_size, md, md_pa, reserved ? "reserved below 4 GiB" :
	    low ? "kernel allocator, below 4 GiB" : "kernel allocator, above 4 GiB");
	pas_meta_store(md, 0, hdr, ehdr_size);
	if (ehdr_size + hash_size == mdt_size) {
		pas_meta_store(md, ehdr_size, hdr + ehdr_size, hash_size);
	} else if ((uint64_t)ph[hash].p_offset + hash_size <= mdt_size) {
		pas_meta_store(md, ehdr_size, hdr + ph[hash].p_offset, hash_size);
	} else if ((err = pas_meta_segment(prefix, base, mdt, &ph[hash], hash, md, ehdr_size))) {
		pas_meta_free(md, md_size);
		goto out;
	}
	pas_meta_flush(md, md_pa, md_size, reserved);
	pas_enable_shm_bridge();
	uint64_t bridge = pas_bridge_create(md_pa, md_size);
	uint64_t a0 = 0, a1 = 0;
	/*
	 * arginfo = QCOM_SCM_ARGS(2, QCOM_SCM_VAL, QCOM_SCM_RW), and upstream packs it as
	 *   (((a) & 0x3) << 4) | (((b) & 0x3) << 6) | ... | (num & 0xf)
	 * (drivers/firmware/qcom/qcom_scm.h, QCOM_SCM_ARGS_IMPL) -- two-bit fields, argument 0 at
	 * bit 4, argument 1 at bit 6.  With a = VAL(0) and b = RW(2) that is exactly
	 * `2 | (2 << 6)` = 0x82, which is what this port had and what HakiOS's
	 * SCM_VALUE_AND_BUFFER is.  (An intermediate review mis-read the field stride as six bits
	 * and moved it to bit 12; that is wrong and was reverted before it ever booted.)
	 *
	 * The blob address and the arginfo are printed because the first hardware run of this call
	 * (2026-11-21) came back a0 0xffcfffbb (-3145797), and the next log has to show exactly
	 * what was sent.
	 */
	uint64_t arginfo = SCM_ARGS(2) | (SCM_RW << 6);
	pandora_scm_call(SCM_PAS_INIT_IMAGE, arginfo, pas, md_pa, &a0, &a1);
	printf("PANDORA PAS: pas %u init_image (%u bytes, arginfo %#llx, blob %#llx) -> a0 %#llx (%d) a1 %#llx\n",
	    pas, ehdr_size + hash_size, arginfo, md_pa, a0, (int)(int32_t)a0, a1);
	if (a0 || a1) {
		pas_release_meta(pas, md, md_size, bridge);
		err = EIO;
		goto out;
	}
	if (reloc) {
		/* pas, the carveout's base, and the span the image actually occupies */
		pandora_scm_call3(SCM_PAS_MEM_SETUP, SCM_ARGS(3), pas, mem_pa, max - min, &a0);
		printf("PANDORA PAS: pas %u mem_setup %#llx+%#llx -> a0 %#llx (%d)\n", pas, mem_pa, max - min,
		    a0, (int)(int32_t)a0);
		if (a0) {
			pas_release_meta(pas, md, md_size, bridge);
			err = EIO;
			goto out;
		}
	}
	vm_offset_t mem = ml_io_map_unmappable((vm_offset_t)mem_pa, (vm_size_t)((mem_size + 0xfff) & ~0xfffull),
	    VM_WIMG_WCOMB);
	if (!mem) {
		printf("PANDORA PAS: %s: carveout %#llx+%#llx not mapped\n", name, mem_pa, mem_size);
		pas_release_meta(pas, md, md_size, bridge);
		err = ENOMEM;
		goto out;
	}
	uint64_t reloc_base = reloc ? min : mem_pa, total = 0;
	err = 0;
	for (unsigned i = 0; i < phnum && !err; i++) {
		if (!mdt_loadable(&ph[i])) {
			continue;
		}
		uint64_t off = (uint64_t)ph[i].p_paddr - reloc_base;
		if (off + ph[i].p_memsz > mem_size || ph[i].p_filesz > ph[i].p_memsz) {
			printf("PANDORA PAS: %s segment %u outside the carveout\n", name, i);
			err = EINVAL;
			break;
		}
		if (ph[i].p_filesz && (err = mdt_segment(prefix, base, mdt, &ph[i], i, (void *)(mem + off)))) {
			break;
		}
		if (ph[i].p_memsz > ph[i].p_filesz) {
			bzero((void *)(mem + off + ph[i].p_filesz), ph[i].p_memsz - ph[i].p_filesz);
		}
		total += ph[i].p_filesz;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	/*
	 * Read every segment back, as HakiOS's step_image() does ("read them back ... %llu words or
	 * bytes differ" before it hands the image to TrustZone).  A carveout mapping that silently
	 * refused the writes would otherwise reach MEM_SETUP and AUTH_AND_RESET as a corrupt image:
	 * TrustZone would answer with a rejection that looks like an id or a permission problem,
	 * which is exactly the kind of false lead this stage has already cost days to.
	 *
	 * The comparison needs the segment's bytes a second time, so one buffer of the largest
	 * segment is allocated for the pass; the phone's own largest segment is about 11 MiB.
	 */
	if (!err) {
		uint64_t differ = 0, checked = 0, biggest = 0;
		vm_offset_t tmp = 0;
		for (unsigned i = 0; i < phnum; i++) {
			if (mdt_loadable(&ph[i]) && ph[i].p_filesz > biggest) {
				biggest = ph[i].p_filesz;
			}
		}
		if (biggest && kmem_alloc(kernel_map, &tmp, (vm_size_t)biggest, KMA_DATA | KMA_ZERO,
		    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			for (unsigned i = 0; i < phnum && !err; i++) {
				if (!mdt_loadable(&ph[i]) || ph[i].p_filesz == 0) {
					continue;
				}
				uint64_t off = (uint64_t)ph[i].p_paddr - reloc_base;
				if (mdt_segment(prefix, base, mdt, &ph[i], i, (void *)tmp)) {
					err = EIO;
					break;
				}
				const uint8_t *at = (const uint8_t *)(mem + off);
				const uint8_t *was = (const uint8_t *)tmp;
				/*
				 * Eight bytes at a time: the carveout is mapped write-combining (VM_WIMG_WCOMB,
				 * as HakiOS maps it), and a byte-at-a-time compare of 67 MiB out of WC memory
				 * would eat a noticeable part of the 170 s budget this lane boots under.  The
				 * segments are 4-byte aligned by the ELF header, and the tail below handles
				 * whatever is left.
				 */
				uint32_t k = 0;
				/* An eight-byte read out of write-combining memory must be eight-byte
				 * aligned or it faults.  The carveout base and the segment offsets are page
				 * aligned for every image this phone ships, but that is a property of the
				 * files, not of the code: fall back to bytes when it does not hold. */
				bool words = ((off & 7) == 0) && ((uint64_t)tmp & 7) == 0;
				for (; words && (k + 8) <= ph[i].p_filesz; k += 8) {
					if (*(const uint64_t *)(const void *)(at + k) !=
					    *(const uint64_t *)(const void *)(was + k)) {
						differ++;
					}
				}
				for (; k < ph[i].p_filesz; k++) {
					if (at[k] != was[k]) {
						differ++;
					}
				}
				checked += ph[i].p_filesz;
				/* The padding was zeroed above; if that write did not land, the secure
				 * world gets an image whose interior is not what the segment claims. */
				for (uint32_t k = ph[i].p_filesz; k < ph[i].p_memsz; k++) {
					if (at[k]) {
						differ++;
					}
				}
				checked += ph[i].p_memsz - ph[i].p_filesz;
			}
			kmem_free(kernel_map, tmp, (vm_size_t)biggest);
			printf("PANDORA PAS: %s: read back %llu bytes, %llu differ%s\n", name,
			    checked, differ, differ ? " -- the image is NOT in place" : "");
			if (differ) {
				err = EIO;
			}
		} else {
			printf("PANDORA PAS: %s: no buffer for the read-back, the image is unverified\n", name);
		}
	}
	/*
	 * The carveout mapping stays.
	 *
	 * ml_io_map_unmappable() creates VM_MAP_ENTRY_PERMANENT entries, and ml_io_unmap() on one
	 * panics with "Attempting to remove permanent VM map entry" (osfmk/vm/vm_map.c:7937) --
	 * exactly what happened on 2026-11-21 at step 4, the first PAS load: the DTB loaded fine
	 * and the unmap killed the boot before any TrustZone call was made.
	 *
	 * bsd/dev/pandora_dpu.c:13 and bsd/dev/pandora_gpu.c:1955 record the same trap.  The
	 * carveout is mapped once or twice per boot, so leaving it mapped is bounded and is what
	 * those two files already do.
	 */
	if (!err) {
		printf("PANDORA PAS: %s: %llu bytes loaded at %#llx\n", name, total, mem_pa);
		/*
		 * The blob stays alive: the secure world has to keep reaching it until
		 * AUTH_AND_RESET (see the pas_meta table at the top).  pas_meta_release() frees it
		 * once the auth call has been made, or on shutdown.
		 */
		pas_meta_hold(pas, md, md_size, bridge);
	} else {
		pas_bridge_delete(bridge, pas);
		pas_meta_free(md, md_size);
	}
out:
	kfree_data(hdr, PAS_MDT_MAX);
	pandora_fw_close(mdt);
	return err;
}

/*
 * Metadata + INIT_IMAGE only, for one PAS id, and nothing else.
 *
 * The bring-up path (pandora_pas_load) also maps the carveout and copies the segments in; a probe
 * must not, because since patch 0507 the carveout mapping is deliberately never released, so a
 * probe that went through the full path would pile up one permanent mapping per candidate id.
 * Returns TrustZone's answer in *answer and 0 when the call was made at all.
 */
int
pandora_pas_init_only(const char *prefix, const char *base, unsigned pas, uint64_t *answer);

int
pandora_pas_init_only(const char *prefix, const char *base, unsigned pas, uint64_t *answer)
{
	char name[PAS_FW_NAME];
	struct pandora_fw *mdt = NULL;
	uint64_t mdt_size = 0;
	int err;

	if (answer) {
		*answer = 0;
	}
	if (strchr(base, '.')) {
		strlcpy(name, base, sizeof(name));
	} else {
		snprintf(name, sizeof(name), "%s.mdt", base);
	}
	err = pandora_fw_open(prefix, name, &mdt, &mdt_size);
	if (err || mdt_size < 52 || mdt_size > PAS_MDT_MAX) {
		printf("PANDORA PAS: probe: %s missing in %s (%d)\n", name, prefix, err);
		if (!err) {
			pandora_fw_close(mdt);
		}
		return err ? err : ENOENT;
	}
	uint8_t *hdr = (uint8_t *)kalloc_data(PAS_MDT_MAX, Z_WAITOK);
	if (!hdr) {
		pandora_fw_close(mdt);
		return ENOMEM;
	}
	err = pandora_fw_file_read(mdt, 0, hdr, mdt_size);
	if (err) {
		goto out;
	}
	uint32_t phoff;
	uint32_t phnum;
	memcpy(&phoff, hdr + 28, 4);
	phnum = (uint32_t)(hdr[44] | (hdr[45] << 8));
	if (memcmp(hdr, "\177ELF", 4) || hdr[4] != 1 || phnum < 2 || phnum > PAS_MAX_SEGMENTS ||
	    (uint64_t)phoff + (uint64_t)phnum * sizeof(struct elf32_phdr) > mdt_size) {
		err = EINVAL;
		goto out;
	}
	const struct elf32_phdr *ph = (const struct elf32_phdr *)(hdr + phoff);
	unsigned hash = 0;
	for (unsigned i = 1; i < phnum; i++) {
		if ((ph[i].p_flags & MDT_TYPE_MASK) == MDT_TYPE_HASH) {
			hash = i;
			break;
		}
	}
	if (!hash || ph[0].p_type == 1) {
		err = EINVAL;
		goto out;
	}
	uint32_t ehdr_size = ph[0].p_filesz;
	uint32_t hash_size = ph[hash].p_filesz;
	uint64_t md_size = ((uint64_t)ehdr_size + hash_size + 0xfff) & ~0xfffull;
	/*
	 * The same bound the load path applies, applied here too.
	 *
	 * A second reader caught this: pandora_pas_load() refuses a header whose p_filesz is larger than
	 * the file, but this probe path did not.  hdr is a fixed 64 KiB kalloc_data(), so an image whose
	 * program header 0 claims more than that would be copied past the end of the source -- and, worse
	 * for this file's purpose, whatever `Z_ZERO` did not leave behind would be handed to TrustZone as
	 * the metadata of a probe whose answer is then read as "this id is refused".  A false lead is
	 * more damaging here than a crash.
	 */
	if (ehdr_size == 0 || hash_size == 0 || ehdr_size > mdt_size || hash_size > mdt_size ||
	    md_size > (4u << 20)) {
		printf("PANDORA PAS: probe: %s: metadata sizes out of range (ehdr %u, hash %u, file "
		    "%llu)\n", name, ehdr_size, hash_size, (unsigned long long)mdt_size);
		err = EINVAL;
		goto out;
	}
	vm_offset_t md = 0;
	/*
	 * Below 4 GiB on purpose.
	 *
	 * The 2026-11-21 probe sent the same metadata blob for nine different PAS ids and TrustZone
	 * answered 0xffcfffbb (-3145797, "invalid parameter") every time -- including for pas 0, an
	 * id that cannot exist -- so the rejection is about the buffer, not the id.  The blob the
	 * first run used sat at 0x8d19a6000, above 4 GiB, while every address this platform hands
	 * TrustZone for PIL (carveout 0x8aa00000, DTB 0x99500000, IPA 0x99590000) is below it.
	 * kmem_alloc_contig's min_addr/max_addr were both 0, i.e. no constraint at all; give it one.
	 */
	/*
	 * Best effort below 4 GiB, then anywhere.
	 *
	 * 0517 constrained the allocation to max_pnum 0x100000 (4 GiB) on the theory that TrustZone
	 * wants the metadata low.  The 2026-11-22 06:30 boot showed what that actually does on this
	 * phone: the low 4 GiB are entirely taken by the platform's carveouts, so the allocation
	 * failed, every probe printed "no call", and the ladder never even reached INIT_IMAGE -- a
	 * whole window spent proving nothing.  So the constraint stays as a preference and the
	 * unconstrained allocation is the fallback; whichever one happens is printed.
	 */
	uint64_t md_pa = 0;
	if (!pas_meta_arena_tried) {
		pas_meta_arena_tried = true;
		pas_meta_arena_setup();
	}
	md = pas_meta_arena_take(pas, md_size, &md_pa);
	bool reserved = md != 0;
	bool low = reserved;
	if (!reserved) {
		if (kmem_alloc_contig(kernel_map, &md, (vm_size_t)md_size, PAGE_MASK, MD_MAX_PNUM, 0,
		    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			if (kmem_alloc_contig(kernel_map, &md, (vm_size_t)md_size, PAGE_MASK, 0, 0,
			    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				printf("PANDORA PAS: probe: %s: no metadata buffer (%u bytes), not even unconstrained\n",
				    name, (unsigned)md_size);
				err = ENOMEM;
				goto out;
			}
			printf("PANDORA PAS: probe: %s: metadata does not fit below 4 GiB, allocated above\n", name);
		}
		md_pa = ptoa_64(pmap_find_phys(kernel_pmap, (addr64_t)md));
	}
	printf("PANDORA PAS: probe: %s: metadata %u bytes at %#llx, blob %#llx (%s)\n", name,
	    ehdr_size + hash_size, md, md_pa, reserved ? "reserved below 4 GiB" :
	    low ? "kernel allocator, below 4 GiB" : "kernel allocator, above 4 GiB");
	pas_meta_store(md, 0, hdr, ehdr_size);
	if (ehdr_size + hash_size == mdt_size) {
		pas_meta_store(md, ehdr_size, hdr + ehdr_size, hash_size);
	} else if ((uint64_t)ph[hash].p_offset + hash_size <= mdt_size) {
		pas_meta_store(md, ehdr_size, hdr + ph[hash].p_offset, hash_size);
	} else {
		err = pas_meta_segment(prefix, base, mdt, &ph[hash], hash, md, ehdr_size);
		if (err) {
			pas_meta_free(md, md_size);
			goto out;
		}
	}
	pas_meta_flush(md, md_pa, md_size, reserved);
	pas_enable_shm_bridge();
	uint64_t probe_bridge = pas_bridge_create(md_pa, md_size);
	uint64_t a0 = 0, a1 = 0, arginfo = SCM_ARGS(2) | (SCM_RW << 6);
	pandora_scm_call(SCM_PAS_INIT_IMAGE, arginfo, pas, md_pa, &a0, &a1);
	/*
	 * Only a call that was ACCEPTED has anything to keep alive: if TrustZone refused, nothing will
	 * ever AUTH this id, so holding the blob (and its bridge) would be a pure leak.  The probe makes
	 * thirteen calls with the id sweep plus the cross sweep, which is enough to matter against a
	 * finite bridge table.
	 */
	if (a0 == 0 && a1 == 0) {
		pas_meta_hold(pas, md, md_size, probe_bridge);
	} else {
		pas_release_meta(pas, md, md_size, probe_bridge);
	}
	if (answer) {
		*answer = a0;
	}
	printf("PANDORA PAS: probe pas %u init_image -> a0 %#llx (%d) a1 %#llx\n", pas, a0,
	    (int)(int32_t)a0, a1);
	err = 0;
out:
	kfree_data(hdr, PAS_MDT_MAX);
	pandora_fw_close(mdt);
	return err;
}

/*
 * SHM bridge enable, once per boot, before any INIT_IMAGE.
 *
 * This is the one difference between this path and the ADSP's, which works on this very phone:
 * bsd/dev/pandora_adsp.c calls SCM_FN(0xc, 0x1c) once (its log shows `shm_bridge_enable -> a0 0`)
 * before its `pas 13/36/1 init_image -> a0 0` calls, while the modem's boot arguments run with
 * pandora_adsp=0, so nothing had ever enabled it.  The metadata buffer, its flags, its cache
 * maintenance and the arginfo (0x82) are otherwise identical between the two files.
 *
 * The 2026-11-21 probe sent the same blob for nine PAS ids, including pas 0, and TrustZone
 * answered 0xffcfffbb (-3145797) every time -- an answer about the call, not about the id.
 */
static bool pas_bridge_on;
static bool pas_bridge_ready;

static void
pas_enable_shm_bridge(void)
{
	uint64_t a0 = 0, a1 = 0;

	if (pas_bridge_ready) {
		return;
	}
	pas_bridge_ready = true;
	/*
	 * pandora_pas_no_bridge=1 leaves the bridge OFF.
	 *
	 * Why this switch exists: in the 2026-11-22 05:35 ring (logs/1795273470) the ADSP's own path
	 * accepted INIT_IMAGE at the same moment -- `pas 13 init_image (4244 bytes) -> a0 0`, then
	 * mem_setup a0 0, then auth a0 0 -- and that path never calls SHM_BRIDGE_ENABLE.  This file's
	 * path does call it, and its `pas 38 init_image` was refused with 0xffcfffbb in the very same
	 * boot.  So a plain metadata buffer demonstrably works on this hardware, and the bridge is a
	 * variable to remove rather than add.
	 */
	unsigned no_bridge = 0;
	if (PE_parse_boot_argn("pandora_pas_no_bridge", &no_bridge, sizeof(no_bridge)) && no_bridge) {
		printf("PANDORA PAS: pandora_pas_no_bridge=1, leaving the SHM bridge off\n");
		return;
	}
	pandora_scm_call(SCM_FN(0xc, 0x1c), SCM_ARGS(0), 0, 0, &a0, &a1);
	printf("PANDORA PAS: shm_bridge_enable -> a0 %#llx (%d) a1 %#llx\n", a0, (int)(int32_t)a0, a1);
	pas_bridge_on = (a0 == 0 && a1 == 0);
}

/*
 * Make the metadata blob reachable by the secure world through an SHM bridge.
 *
 * Upstream's qcom_tzmem.c creates one for the PIL metadata when shm_bridge_enable() succeeded:
 *     pfn_and_ns_perm = paddr | PERM_RW;  ipfn_and_s_perm = paddr | PERM_RW;
 *     size_and_flags  = size | (1 << QCOM_SHM_BRIDGE_NUM_VM_SHIFT);   // NUM_VM_SHIFT = 9
 *     qcom_scm_shm_bridge_create(..., QCOM_SCM_VMID_HLOS, &handle)    // svc 0xc, cmd 0x1e
 * and deletes it once AUTH_AND_RESET has been made (svc 0xc, cmd 0x1d).  The handle comes back in
 * a1.  Without the bridge TrustZone answers INIT_IMAGE with 0xffcfffbb on this generation, which is
 * the answer nine different PAS ids gave on 2026-11-21.
 */
#define PAS_PERM_RW          0x6u
#define PAS_VMID_HLOS        3u
#define PAS_NUM_VM_SHIFT     9u
#define PAS_SCM_SHIM_CREATE  SCM_FN(0xc, 0x1e)
#define PAS_SCM_SHIM_DELETE  SCM_FN(0xc, 0x1d)

static uint64_t
pas_bridge_create(uint64_t pa, uint64_t size)
{
	uint64_t a0 = 0, a1 = 0;

	if (!pas_bridge_on) {
		return 0;
	}
	uint64_t a2 = 0;

	/*
	 * The four arguments, taken from the vendor's own qcom-scm.ko rather than from upstream:
	 *
	 *   qcom_tzmem_shm_bridge_create():        mov w2, wzr    -> vmid 0 for a plain create
	 *   qcom_tzmem_shm_bridge_create_with_vmid():
	 *     mov w8, #512                                     -> (1 << SHM_BRIDGE_NUM_VM_SHIFT)
	 *     orr x1, x20, #0x6                                -> paddr | PERM_RW
	 *     orr x2, x8, x21                                  -> (1 << 9) | round_up(size, 4 KiB)
	 *
	 * This file passed PAS_VMID_HLOS (3) where the vendor passes 0, and an unrounded size.
	 * `pandora_pas_bridge_vmid=` overrides the vmid so both can be compared in one boot.
	 */
	unsigned vmid = 0;
	(void)PE_parse_boot_argn("pandora_pas_bridge_vmid", &vmid, sizeof(vmid));
	uint64_t rounded = ((uint64_t)size + 0xfff) & ~0xfffull;
	pandora_scm_call5_r3(PAS_SCM_SHIM_CREATE, SCM_ARGS(4), pa | PAS_PERM_RW, pa | PAS_PERM_RW,
	    rounded | (1ull << PAS_NUM_VM_SHIFT), vmid, &a0, &a1, &a2);
	printf("PANDORA PAS: shm_bridge_create(%#llx+%#llx) -> a0 %#llx (%d) a1 %#llx a2 %#llx\n",
	    pa, size, a0, (int)(int32_t)a0, a1, a2);
	/*
	 * Upstream's qcom_scm_shm_bridge_create() returns res.result[0] as the status and
	 * res.result[1] as the handle; the results arrive in x1/x2/x3, so the handle is a2 here.
	 * a1 is kept as a fallback because a platform may pack it differently.
	 */
	if (a0 != 0) {
		return 0;
	}
	/*
	 * Upstream's qcom_scm_shm_bridge_create() returns res.result[0] as the status and
	 * res.result[1] as the handle.  The SMC results land in x1/x2/x3, so the handle is **a1**;
	 * a2 is only meaningful if the call declares three results, and this one does not.
	 *
	 * An earlier version of this line preferred a2 and fell back to a1.  Measured on this phone
	 * a2 is 0 and a1 carries the handle (`a0 0 a1 0xd a2 0`), so the fallback happened to work
	 * -- but if a2 ever held anything non-zero, pas_bridge_delete() would delete the wrong handle
	 * and leave the real bridge live over a page this file then frees: a TrustZone mapping over
	 * reused memory.
	 */
	return a1 ? a1 : a2;
}

static void
pas_bridge_delete(uint64_t handle, unsigned pas)
{
	uint64_t a0 = 0, a1 = 0;

	if (handle == 0) {
		return;
	}
	pandora_scm_call(PAS_SCM_SHIM_DELETE, SCM_ARGS(1), handle, 0, &a0, &a1);
	printf("PANDORA PAS: shm_bridge_delete(pas %u, *%#llx) -> a0 %#llx a1 %#llx\n", pas, handle, a0, a1);
}

/*
 * Every failure path after the bridge was created must delete it before freeing the blob.
 *
 * The first version of 0518 freed the blob on four error paths (INIT_IMAGE refused, MEM_SETUP
 * refused, carveout mapping failed, a segment copy failed) and left the bridge alive each time.
 * That leaks one TrustZone bridge plus one pinned page per failure -- and while INIT_IMAGE is being
 * refused, failures are the norm: the id probe alone makes nine calls.  If the secure world's
 * bridge table is finite this would poison every later attempt, so the leak is not cosmetic.
 */
static void
pas_release_meta(unsigned pas, vm_offset_t md, uint64_t size, uint64_t bridge)
{
	pas_bridge_delete(bridge, pas);
	pas_meta_free(md, size);
}

/* PAS_AUTH_AND_RESET: lets the processor out of reset. */
int
pandora_pas_auth(unsigned pas)
{
	uint64_t t0 = mach_absolute_time(), ns = 0, a0 = 0, a1 = 0;
	pandora_scm_call(SCM_PAS_AUTH_AND_RESET, SCM_ARGS(1), pas, 0, &a0, &a1);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	printf("PANDORA PAS: pas %u auth_and_reset -> a0 %#llx (%d) a1 %#llx (%llu ms)\n", pas, a0,
	    (int)(int32_t)a0, a1, ns / 1000000);
	/* The secure world is done with the metadata now. */
	pas_meta_release(pas);
	return (a0 || a1) ? EIO : 0;
}

/* PAS_SHUTDOWN: puts it back into reset. */
int
pandora_pas_shutdown(unsigned pas)
{
	uint64_t a0 = 0, a1 = 0;
	pandora_scm_call(SCM_PAS_SHUTDOWN, SCM_ARGS(1), pas, 0, &a0, &a1);
	printf("PANDORA PAS: pas %u shutdown -> a0 %#llx (%d) a1 %#llx\n", pas, a0, (int)(int32_t)a0, a1);
	pas_meta_release(pas);
	return (a0 || a1) ? EIO : 0;
}
