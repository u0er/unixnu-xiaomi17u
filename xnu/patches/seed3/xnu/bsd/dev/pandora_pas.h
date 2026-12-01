/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A signed image loaded into a remote processor's memory and started (bsd/dev/pandora_pas.c).
 * The modem needs this twice: the DTB image (pas 38) into q6_mpss_dtb_region, then the main image
 * (pas 4) into mpss_region, in that order. */
#ifndef PANDORA_PAS_H
#define PANDORA_PAS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PAS_FW_NAME 48

/* Loads base (e.g. "modem_dtb") out of the partition whose GPT name begins with prefix, as PAS
 * image pas, into mem_pa+mem_size. Authenticates nothing: call pandora_pas_auth() after. */
int pandora_pas_load(const char *prefix, const char *base, unsigned pas, uint64_t mem_pa, uint64_t mem_size);
/* PAS_AUTH_AND_RESET: lets the processor out of reset. */
int pandora_pas_auth(unsigned pas);
/* PAS_SHUTDOWN: puts it back into reset. */
int pandora_pas_shutdown(unsigned pas);

#ifdef __cplusplus
}
#endif
#endif
