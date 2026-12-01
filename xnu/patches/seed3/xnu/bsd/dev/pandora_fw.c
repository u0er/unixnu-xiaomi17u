/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Firmware out of the phone's own firmware partitions, in place: each partition's FAT16 is mounted
 * read only and the files are read where they lie. There are two of them on this phone and they hold
 * different halves, which is why this takes the partition by name:
 *
 *   modemfirmware_<slot>  200 MiB. image/modem.mdt + modem.b00..b25, b27, image/modem_dtb.mdt
 *                         + modem_dtb.b00..b02, qdsp6_oemsw.mbn, qdsp6m.qdb, the modem_pr MCFG tree.
 *                         The modem's own signed image. NOT Android's /vendor/firmware_mnt.
 *   modem_<slot>          160 MiB. Android's /vendor/firmware_mnt: image/ipa_fws.mdt and its
 *                         segments, the ADSP's adsp.mdt, the Wi-Fi's, the display's.
 *
 * Nothing is written and nothing is staged: the 67 MiB modem image does not fit the 64 MiB firmware
 * pack and does not need to, because the kernel reads it off the partition at boot in a few seconds.
 * The slot comes from the boot-arg pandora_slot=a|b (the Android active slot), never guessed.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include "pandora_fw.h"
#include "pandora_part.h"
#include "qcom/FatVolume.h"

#define FW_MAX_VOLUMES 3          /* the modem's, the firmware_mnt one, and one spare */
#define FW_NAME         48

static struct {
	char part[16];
	struct pandora_part *handle;
	FatVolume vol;
	int state;                        /* 0 not tried, 1 mounted, -1 not usable */
} fw_vol[FW_MAX_VOLUMES];
static unsigned fw_nvol;

LCK_GRP_DECLARE(fw_grp, "pandora_firmware");
LCK_MTX_DECLARE(fw_lock, &fw_grp);

struct pandora_fw {
	FatFile file;
	uint64_t size;
	unsigned vol;                     /* which volume it was opened on */
};

/* The slot the Android system is running from: pandora_slot=a or b, as the board's boot-args say. */
static int
fw_slot(char *out, size_t out_size)
{
	char slot[4] = "";
	if (!PE_parse_boot_arg_str("pandora_slot", slot, sizeof(slot)) || (slot[0] != 'a' && slot[0] != 'b') ||
	    slot[1]) {
		printf("PANDORA FW: no boot-arg pandora_slot=a|b: the firmware partitions are not read\n");
		return ENOENT;
	}
	snprintf(out, out_size, "%c", slot[0]);
	return 0;
}

static int
fw_part_read(void *context, uint64_t off, void *to, size_t len)
{
	return pandora_part_read((struct pandora_part *)context, off, to, len);
}

/* The index of the mounted volume whose GPT name begins with prefix, or -1. Caller holds fw_lock. */
static int
fw_vol_find(const char *prefix)
{
	for (unsigned i = 0; i < fw_nvol; i++) {
		if (!strncmp(fw_vol[i].part, prefix, strlen(prefix))) {
			return fw_vol[i].state > 0 ? (int)i : -1;
		}
	}
	return -1;
}

/* Mounts prefix_<slot>'s FAT once. Caller holds fw_lock. Returns the volume index or -1. */
static int
fw_vol_mount(const char *prefix)
{
	int v = fw_vol_find(prefix);
	if (v >= 0 || fw_nvol == FW_MAX_VOLUMES) {
		return v;
	}
	char slot[2];
	if (fw_slot(slot, sizeof(slot))) {
		return -1;
	}
	v = (int)fw_nvol;
	strlcpy(fw_vol[v].part, prefix, sizeof(fw_vol[v].part));
	strlcat(fw_vol[v].part, "_", sizeof(fw_vol[v].part));
	snprintf(fw_vol[v].part + strlen(fw_vol[v].part),
	    sizeof(fw_vol[v].part) - strlen(fw_vol[v].part), "%c", slot[0]);
	fw_vol[v].state = -1;
	struct pandora_part *handle = NULL;
	int err = pandora_part_open(fw_vol[v].part, &handle);
	if (err) {
		printf("PANDORA FW: partition %s not found: %d\n", fw_vol[v].part, err);
		return -1;
	}
	/* fat_mount() reads the boot sector and stops at the cluster count it declares. */
	err = fat_mount(&fw_vol[v].vol, pandora_part_size(handle), fw_part_read, handle);
	if (err != FatOk) {
		printf("PANDORA FW: %s: not a FAT volume (%d)\n", fw_vol[v].part, err);
		pandora_part_close(handle);
		return -1;
	}
	fw_vol[v].handle = handle;
	fw_vol[v].state = 1;
	fw_nvol++;
	printf("PANDORA FW: %s mounted: FAT%s, %u-byte sectors, %u-byte clusters, %u clusters (%llu MiB)\n",
	    fw_vol[v].part, fw_vol[v].vol.fat32 ? "32" : "16", fw_vol[v].vol.sector_bytes,
	    fw_vol[v].vol.cluster_bytes, fw_vol[v].vol.clusters,
	    ((uint64_t)fw_vol[v].vol.clusters * fw_vol[v].vol.cluster_bytes) >> 20);
	return v;
}

/*
 * Opens image/<name> in the partition whose GPT name begins with prefix ("modemfirmware" for the
 * modem's own image, "modem" for Android's /vendor/firmware_mnt). Returns a handle to be given back
 * with pandora_fw_close(); *size is the file's length.
 */
int
pandora_fw_open(const char *prefix, const char *name, struct pandora_fw **out, uint64_t *size)
{
	if (!prefix || !name || !out || !name[0] || name[0] == '/' || strnlen(name, FW_NAME) >= FW_NAME ||
	    strnstr(name, "..", FW_NAME)) {
		return EINVAL;
	}
	*out = NULL;
	struct pandora_fw *f = kalloc_data(sizeof(*f), Z_WAITOK | Z_ZERO);
	if (!f) {
		return ENOMEM;
	}
	char path[FW_NAME + 8];
	snprintf(path, sizeof(path), "image/%s", name);
	lck_mtx_lock(&fw_lock);
	int v = fw_vol_mount(prefix);
	int err = ENOENT;
	if (v >= 0) {
		int rc = fat_open(&fw_vol[v].vol, path, &f->file);
		if (rc == FatOk && f->file.directory) {
			rc = FatIsDirectory;
		}
		if (rc == FatOk) {
			f->size = f->file.size;
			f->vol = (unsigned)v;
			err = 0;
		} else if (rc != FatNotFound && rc != FatIsDirectory) {
			err = EIO;
		}
		if (rc != FatOk) {
			printf("PANDORA FW: %s: %s -> %d\n", fw_vol[v].part, path, rc);
		}
	}
	lck_mtx_unlock(&fw_lock);
	if (err) {
		kfree_data(f, sizeof(*f));
		return err;
	}
	if (size) {
		*size = f->size;
	}
	*out = f;
	return 0;
}

/* Reads len bytes at offset off of the file. */
int
pandora_fw_file_read(struct pandora_fw *f, uint64_t off, void *dst, uint64_t len)
{
	if (!f || (len && !dst) || off + len < off || off + len > f->size) {
		return EINVAL;
	}
	if (!len) {
		return 0;
	}
	lck_mtx_lock(&fw_lock);
	int rc = fat_read(&fw_vol[f->vol].vol, &f->file, off, dst, (size_t)len);
	lck_mtx_unlock(&fw_lock);
	return rc == FatOk ? 0 : EIO;
}

void
pandora_fw_close(struct pandora_fw *f)
{
	if (f) {
		kfree_data(f, sizeof(*f));
	}
}
