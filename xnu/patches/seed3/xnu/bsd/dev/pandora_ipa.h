/*
 * PANDORA IPA: the Internet Packet Accelerator (IPA 5.5, GSI 2.x) on canoe -- its firmware, its
 * registers, its local memory, the GSI channels of this processor's four endpoints, and the QMI
 * handshake with the modem's own IPA driver.
 *
 * This is HakiOS's bsd/dev/hakios.ipa.c and the IPA half of bsd/dev/hakios.mpss.c, ported from
 * IPA 4.11 (SM7325 "redwood") to IPA 5.5 (SM8850 "canoe", X85). Every number in it comes from
 * work/baseband-port/ipa-v55-spec.md; the places where the spec was not certain, or where this
 * port departs from it, are marked PORTER'S NOTE at the code that depends on them.
 *
 * Who calls what:
 *
 *   pandora_mpss.c   pandora_ipa_bringup()   in step_start(), after IPCC is enabled and before
 *                                            rmtfs_buffer_make() -- the IPA must be up before
 *                                            the modem runs (its local memory, canaries and
 *                                            default route are what the modem reads)
 *                    pandora_ipa_shutdown()  on the modem's quiesce path
 *   pandora_cell.c   pandora_ipa_data_ready(), pandora_ipa_poll(),
 *                    pandora_ipa_transmit(), pandora_ipa_modem_endpoints()
 *   pandora_rmtfs.c  pandora_ipa_qmi_start()/pandora_ipa_qmi_stop() publish and withdraw the
 *                    QRTR service 0x31 instance 1 this file answers
 *   pandora_qrtr.c   pandora_ipa_host_port      the port that service lives on
 *
 * The two symbols that keep the kernel from linking are pandora_ipa_qmi_start() and
 * pandora_ipa_qmi_stop(); everything else has a caller already written against the signatures
 * below.
 */
#ifndef _BSD_DEV_PANDORA_IPA_H_
#define _BSD_DEV_PANDORA_IPA_H_

#if defined(PANDORA)

#include <sys/types.h>

/* ---- the interface (pandora_modem.h declares the first two for pandora_rmtfs.c) ---------- */

/*
 * Bring the IPA up: registers, clock, SMMU, firmware (PAS 15), its local memory, its hardware
 * programming, the GSI channels and endpoints, the filter/route tables, and the QMI handshake.
 * True once the data path is up. Idempotent. Boot-arg pandora_ipa_off=1 skips all of it.
 *
 * Failure is not fatal to the modem: the modem runs without a data path (NAS, SMS), which is how
 * HakiOS treats it too.
 */
bool pandora_ipa_bringup(void);

/*
 * Put it all back: the QMI ports, the GSI channels, the firmware (PAS_SHUTDOWN), the SMMU
 * context and the clock. Safe to call when it never came up.
 */
void pandora_ipa_shutdown(void);

/* The data path's channels are started and the tables are in: pakora_ipa_transmit() and
 * pandora_ipa_poll() do something. */
bool pandora_ipa_data_ready(void);

/*
 * Drain the event rings and hand every QMAP-framed packet from the modem to the cell layer
 * (pandora_cell.c's receive). Called from the link thread; not re-entrant with itself.
 */
void pandora_ipa_poll(void);

/*
 * One IP packet (no Ethernet header) to the modem under QMAP mux `mux`. 0 sent, an errno
 * otherwise (ENXIO when the data path is down, ENOBUFS when the transmit ring is full).
 */
int pandora_ipa_transmit(uint32_t mux, const void *frame, size_t length);

/* The two endpoints the cell layer tells the modem about in its DPM/WDA configuration:
 * to the modem ep 2 (AP_MODEM_TX), from it ep 23 (AP_MODEM_RX). Returns 2. */
unsigned pandora_ipa_modem_endpoints(uint32_t *to_modem, uint32_t *from_modem);

/* The QRTR service 0x31 instance 1 this processor hosts (pandora_rmtfs.c publishes it). */
bool pandora_ipa_qmi_start(void);
void pandora_ipa_qmi_stop(void);

/* The top-level entry: boot-arg gated, spawned on its own thread. Not called by the step
 * machine -- pandora_ipa_bringup() is. */
void pandora_ipa_init(void);

/* What the cell layer receives a packet through: mux id, the packet, its length. pandora_cell.c
 * sets it. NULL until it does, and packets are then counted and dropped. */
extern void (*pandora_ipa_receive)(uint32_t mux, const uint8_t *packet, size_t length);

/* One line of counters, for the log and for a status call. */
void pandora_ipa_status(char *to, size_t size);

#endif /* PANDORA */

#endif /* _BSD_DEV_PANDORA_IPA_H_ */
