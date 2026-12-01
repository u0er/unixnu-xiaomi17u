/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Firmware out of the phone's own firmware partitions, in place (bsd/dev/pandora_fw.c).
 *
 * Two partitions on this phone hold different halves and are chosen by GPT name prefix:
 *   pandora_fw_open("modemfirmware", "modem.mdt", ...)  the modem's signed image (200 MiB, sde8)
 *   pandora_fw_open("modem", "ipa_fws.mdt", ...)        Android's /vendor/firmware_mnt (160 MiB, sde7)
 * The active slot comes from the boot-arg pandora_slot=a|b.
 */
#ifndef PANDORA_FW_H
#define PANDORA_FW_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

struct pandora_fw;

int pandora_fw_open(const char *prefix, const char *name, struct pandora_fw **out, uint64_t *size);
int pandora_fw_file_read(struct pandora_fw *file, uint64_t off, void *dst, uint64_t len);
void pandora_fw_close(struct pandora_fw *file);

#ifdef __cplusplus
}
#endif
#endif
