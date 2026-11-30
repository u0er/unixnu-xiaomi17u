/*
 * PANDORA modem: the pieces bsd/dev/pandora_mpss.c owns and the rest of the modem stack calls.
 *
 * The port is split across files that used to be one (HakiOS keeps all of it in hakios.mpss.c):
 *
 *   pandora_mpss.c    the step machine, the two PAS stages, SMP2P, GLINK, the QRTR link
 *   pandora_rmtfs.c   RMTFS, TFTP over QRTR and the service registry (pd-mapper)
 *   pandora_qrtr.c    the QRTR port table and its control port
 *   pandora_ipa.c     the IPA's firmware, registers and data path
 *   pandora_cell.c    en1 over the IPA, and the QMI sessions that keep it up
 *
 * So the small helpers that in HakiOS were file statics -- the step counter, option(), say(),
 * tell(), settle(), the SCM call, the firmware read, the raw partition read -- are declared here,
 * defined once in pandora_mpss.c, and used from all of them. Everything else stays behind its own
 * header.
 *
 * This file holds no state and no code.
 */
#ifndef _BSD_DEV_PANDORA_MODEM_H_
#define _BSD_DEV_PANDORA_MODEM_H_

#if defined(PANDORA)

#include <sys/types.h>

/* ---- the step machine's context ------------------------------------------------------- */

/* The step being performed, 1..PANDORA_MODEM_STEPS; what the log lines are numbered by. */
extern uint32_t pandora_step;
extern uint32_t pandora_modem_steps;

/* Boot-arg "name=1" (HakiOS option(), hakios.mpss.c:211). */
extern bool pandora_option(const char *name);

/* The three ways to say a thing (hakios.mpss.c:131-180): say() is the plain log, tell() goes to
 * the loader's log as well, announce() prefixes the step number. All three are printf-shaped. */
extern int pandora_say(const char *format, ...) __printflike(1, 2);
extern int pandora_tell(const char *format, ...) __printflike(1, 2);
extern void pandora_announce(const char *what);

/* Make writes visible before the modem reads them (HakiOS settle(), hakios.mpss.c:1456). */
extern void pandora_settle(void);
extern void pandora_sleep_ms(uint32_t ms);

/* ---- TrustZone ------------------------------------------------------------------------ */

/*
 * An SCM call, one at a time through pandora_adsp.c's scm_smc() -- which is where the SCM_INTERRUPTED
 * and WAITQ_SLEEP handling lives, and the reason no file here does its own "smc #0".
 *
 * "function" is HakiOS's encoding, SCM_CALL(service, command) = service << 8 | command; this lifts
 * it into the SMCCC one. "arguments" is the packed arginfo word (SCM_ARGS(4) | (SCM_RW << 6) ...).
 * Returns the call's result (0 for success, negative on a TrustZone refusal); *answer gets a1.
 */
extern int32_t pandora_scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first,
    uint64_t second, uint64_t third, uint64_t fourth, uint64_t *answer);

#define PANDORA_SCM_CALL(service, command)   ((uint64_t)(service) << 8 | (command))
#define PANDORA_SCM_MP_ASSIGN               PANDORA_SCM_CALL(0xc, 0x16)
/*
 * SCM_MP_ASSIGN's arginfo, 0x1117: seven arguments -- buffer, value, buffer, value, buffer, 2 values
 * -- which is not expressible as SCM_ARGS(n) | SCM_RW << 6, so it is written out as Linux's
 * qcom_scm_assign_mem() packs it.
 */
#define PANDORA_SCM_ASSIGN_ARGUMENTS        0x1117u
#define PANDORA_VMID_HLOS                   3u
#define PANDORA_VMID_MSS_MSA                15u
/* Read+write, as QCOM_SCM_PERM_RW and as the vendor/HakiOS VM_PERM_RW both have it. */
#define PANDORA_VMID_PERM_RW                6u

/* ---- firmware, read in place off the phone's own partitions ---------------------------- */

/*
 * A file of image/ from whichever firmware partition has it, whole, in a buffer the CALLER frees
 * with kfree_data(data, *size). modemfirmware_<slot> is searched first (the modem's own image),
 * then modem_<slot> (Android's /vendor/firmware_mnt, which has the IPA's and the ADSP's).
 *
 * NULL when it is in neither, *size 0 when the file is empty. Never fails silently: the reason is
 * printed. (HakiOS root_file(), hakios.mpss.c:1060, which read the XNU root instead because its
 * firmware did not fit the small image. On this phone neither is staged; see bsd/dev/pandora_fw.c.)
 */
extern const uint8_t *pandora_root_file(const char *name, uint64_t *size);

/*
 * A whole GPT partition by name (HakiOS's loader-side hakios.ufs.c), for the four file systems the
 * modem keeps on the phone's storage. With NULL buffer, only *size is filled in and nothing is read.
 */
extern int pandora_ufs_read_partition(const char *name, uint64_t offset, void *buffer,
    uint64_t length, uint64_t *size);

/* ---- what the rest of the modem stack exports back ------------------------------------ */

/* bsd/dev/pandora_qrtr.c */
struct pandora_qrtr_port;

/* bsd/dev/pandora_ipa.c: the handshake rmtfs_start() publishes RMTFS once it has answered. */
extern bool pandora_ipa_qmi_start(void);
extern void pandora_ipa_qmi_stop(void);
extern struct pandora_qrtr_port *pandora_ipa_host_port;

/*
 * bsd/dev/pandora_rmtfs.c: the four file systems the modem keeps on the phone's storage, the
 * buffer TrustZone hands it for those files, and the three services it answers on QRTR. HakiOS's
 * hakios.mpss.c calls them at :1175 (load, in step 2), :2448 (buffer and share, in step 7),
 * :3987 (start, in step 9) and :4025 (stop, at shutdown).
 */
extern unsigned pandora_rmtfs_load(void);          /* step 2: read modemst1/modemst2/fsc/fsg */
extern void pandora_servreg_load(void);            /* step 2: the servreg registry from *.jsn */
extern bool pandora_rmtfs_buffer_make(void);       /* step 7: the buffer, from boot-arg modem_buffer */
extern bool pandora_rmtfs_share(bool in);          /* step 7: SCM_MP_ASSIGN it to the modem, or take it back */
extern bool pandora_rmtfs_start(void);             /* step 9: the RMTFS/TFTP/servreg ports */
extern void pandora_rmtfs_stop(void);              /* shutdown: the ports, and the services with them */

/*
 * The services our node publishes on QRTR's control port (HakiOS's our_servers[4], hakios.mpss.c:3106).
 * pandora_rmtfs_start() fills it in and pandora_rmtfs_stop() clears it; the control-port handler in
 * pandora_qrtr.c reads it back to answer a lookup.
 */
struct pandora_our_server {
	uint32_t service, instance, port;
};
extern struct pandora_our_server pandora_our_servers[4];

#endif /* PANDORA */

#endif /* _BSD_DEV_PANDORA_MODEM_H_ */
