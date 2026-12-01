/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A read-only handle on one of the phone's GPT partitions, found by name on any LUN. The UFS driver
 * (bsd/dev/sweet_ufs.c) implements these; bsd/dev/pandora_adsp.c and bsd/dev/pandora_mpss.c each take
 * their own handle, so the ADSP reading modem_<slot> and the modem reading modemfirmware_<slot> do not
 * move each other's reads onto the wrong partition. */
#ifndef PANDORA_PART_H
#define PANDORA_PART_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct pandora_part;

/* Finds name (e.g. "modem_a", "modemfirmware_a") and returns a handle in *out: 0 or an errno. */
int pandora_part_open(const char *name, struct pandora_part **out);
/* Reads len bytes at byte offset off of the partition into dst: 0 or an errno. */
int pandora_part_read(struct pandora_part *part, uint64_t off, void *dst, uint64_t len);
/* The partition's length in bytes; 0 for no handle. */
uint64_t pandora_part_size(struct pandora_part *part);
/* Gives the handle back. Reads through it fail afterwards. */
void pandora_part_close(struct pandora_part *part);

#ifdef __cplusplus
}
#endif
#endif
