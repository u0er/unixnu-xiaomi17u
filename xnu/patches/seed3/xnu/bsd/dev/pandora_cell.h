/*
 * PANDORA CELL: en1, the fake Ethernet interface the modem's IP packets ride on, and the QMI
 * sessions that keep it up. The counterpart of HakiOS's bsd/dev/hakios.cell.c, hakios.nas.c and
 * the WDS/WDA/DPM/UIM/DMS/NAS parts of hakios.mpss.c.
 *
 * Every number and every message in the two files behind this header comes from
 * work/baseband-port/cell-nas-qmi-spec.md; the section each part came from is named in the file
 * that implements it (pandora_cell.c's and pandora_qmi.c's header comments), and each judgement
 * call is marked PORTER'S NOTE at the place it happens.
 *
 * ---------------------------------------------------------------------------------------------
 * THE ONE RULE THAT MUST NOT BE BROKEN
 *
 * Do NOT add a "baseband" node (or "bbdev") to the device tree, and do NOT publish or match an
 * AppleBaseband / AppleIPAppender service anywhere, ever, for this port.
 *
 * mkadt_pandora.py has no baseband node today (see its comments at :245 and :250) and that has to
 * stay true. A baseband node makes CommCenter take its "this device has a baseband" path, which
 * faults in ApplePDPHelperInterface::callStructMethod on a NULL std::mutex -- SIGSEGV/SIGABRT
 * every five to ten seconds (spec 9.1). The services that path wants do not exist in this tree.
 *
 * The data path here is a plain Ethernet interface (en1) and nothing else: the rest of iOS sees a
 * network card, not a cellular radio. en1 is not pdp_ip0, it is not in the Cellular Data switch,
 * and it carries no signal bars.
 * ---------------------------------------------------------------------------------------------
 *
 * There is no pandora_qmi.h and there is no pandora_nas.h in this tree: HakiOS spread the same
 * code over sys/hakios.qmi.h, sys/hakios.nas.h and the middle of hakios.mpss.c, and the port plan
 * (spec 10.1/10.3) asks for it in two .c files. The QMI layer's interface is therefore declared
 * at the bottom of this header, behind its own comment, and used only by pandora_cell.c.
 * PORTER'S NOTE: three files instead of HakiOS's five, so one of them has to carry two
 * interfaces. Nothing outside bsd/dev/pandora_*.c includes this header.
 */
#ifndef _BSD_DEV_PANDORA_CELL_H_
#define _BSD_DEV_PANDORA_CELL_H_

#if defined(PANDORA)

#include <sys/types.h>

/* ---- the interface (spec 10.2.1 and 10.2.3) ------------------------------------------------ */

/*
 * Bring en1 up, and start the thread that runs the sessions (spec 10.2 #9). Idempotent, and
 * refused outright by boot arg pandora_cell=0. Also refused when the IPA's data path is not up
 * (pandora_ipa_data_ready() == false), which is HakiOS's own gate (hakios.cell.c:346): without the
 * IPA there is nothing to put a frame into.
 *
 * Not called by the step machine. pandora_mpss.c's step_start() brings the IPA up
 * (pandora_ipa_bringup()); the cell layer is started by its own boot argument and its own thread.
 */
int pandora_cell_start(void);

/*
 * 0569: the smallest consumer of the router's service table -- two ports, seven lookups, one line
 * per answer with the node and the service.  Sends nothing and starts no session; idempotent and
 * refused by pandora_cell_probe=0.  Called at pandora_mpss.c's mp_qrtr_state() up edge and from
 * pandora_cell_start().
 */
void pandora_cell_qmi_probe(void);

/*
 * The interface half alone: make en1, attach it, attach BPF, and leave it down until a data
 * session gives it an address. Returns 0 or an errno; EALREADY-and-quiet when en1 already exists.
 * Safe to call from pandora_cell_start() and from a boot that wants the interface before the
 * modem is up (it shows up in ifconfig with no address, which is what a first B0 test wants).
 */
int pandora_cell_attach(void);

/*
 * The data session changed: WDS's Get Current Settings, or its failure. `up` with a nonzero
 * address is a link; anything else takes the link down. `mtu` is the modem's, reported to DHCP's
 * option 26 only (the interface's own MTU stays 1500 -- spec 1.2).
 *
 * The mask and gateway are the modem's, and are kept for the log only: the interface is told a /24
 * around the address with a made-up router (spec 1.2), because a point-to-point cellular link's
 * gateway need not be in any subnet with the address and DHCP cannot express that.
 *
 * Sets kern.pandora.cellular_* (spec 2.2) and sends the link event configd listens for (spec 9.2).
 */
void pandora_cell_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway, uint32_t dns1,
    uint32_t dns2, uint32_t mtu);

/*
 * One line of counters for the log. Same shape and callers as pandora_ipa_status().
 */
void pandora_cell_status(char *to, size_t size);

/*
 * The receive side of pandora_ipa.h's function pointer: one IP packet (no Ethernet header) from
 * the modem under QMAP mux `mux`. pandora_cell_start() points pandora_ipa_receive at it; the
 * declaration is here so that the IPA side can name it too.
 */
void pandora_cell_receive(uint32_t mux, const uint8_t *packet, size_t length);

/* ---- the QMI layer (spec 3.2 and 10.3) ------------------------------------------------------
 *
 * pandora_qmi.c is the wire format and the transaction table, and nothing else: it has no
 * transport, no service, no port. The caller gives it a send callback and feeds every datagram it
 * receives back in through pandora_qmi_input().
 *
 * The 7-byte header (spec 3.2, hakios.qmi.h:32-35) is
 *
 *	type (1) | transaction (2, LE) | message (2, LE) | length of the rest (2, LE)
 *
 * and every TLV is a type (1), a length (2, LE) and the value. Every number inside a TLV is
 * little-endian on the wire; the helpers here do that conversion and nothing else, so a value read
 * with pandora_qmi_le32() is a host-order integer already (10.0.0.1 -> 0x0A000001) and must not be
 * passed through ntohl again (spec 3.2, the byte-order section).
 */

#define PANDORA_QMI_HEADER       7
#define PANDORA_QMI_TLV_HEADER   3

#define PANDORA_QMI_REQUEST      0
#define PANDORA_QMI_RESPONSE     2
#define PANDORA_QMI_INDICATION   4

/* The transaction states pandora_qmi_txn_state() returns. */
#define PANDORA_QMI_TXN_INVALID  0      /* not in the table */
#define PANDORA_QMI_TXN_PENDING  1      /* sent, nothing back yet */
#define PANDORA_QMI_TXN_DONE     2      /* a response arrived; the result is readable */
#define PANDORA_QMI_TXN_EXPIRED  3      /* nothing arrived in time; still in the table */

/* One send callback: one datagram, for a port that is already connected. */
typedef int (*pandora_qmi_transmit_t)(void *context, uint32_t node, uint32_t port, const void *data,
    size_t length);

/* What one QMI service of ours is: the port, the peer, and how to send on it. */
struct pandora_qmi_client {
	pandora_qmi_transmit_t transmit;
	void *context;
	uint32_t node, port;                    /* the modem's, from the QRTR service event */
	bool connected;
};

struct pandora_qmi_txn;

/* Little-endian reads, for TLV values. Host order out; no ntohl/htonl anywhere near them. */
uint16_t pandora_qmi_le16(const uint8_t *p);
uint32_t pandora_qmi_le32(const uint8_t *p);

/* Write the 7-byte header; returns PANDORA_QMI_HEADER, or 0 if tlv_bytes does not fit its field. */
size_t pandora_qmi_header(uint8_t *buffer, uint8_t type, uint16_t transaction, uint16_t message,
    size_t tlv_bytes);

/* Write one TLV (3-byte header plus value); returns PANDORA_QMI_TLV_HEADER + length.
 * PORTER'S NOTE: these four take the caller's word for the buffer's size, exactly as the port
 * plan's signatures do (spec 10.3); pandora_cell.c checks its capacities before calling them.
 * PORTER'S NOTE: bsd/dev/pandora_rmtfs.c:424 has a *static* helper also called pandora_qmi_tlv
 * with a different shape (it searches a received message for a TLV). The two do not collide --
 * that one has internal linkage and pandora_rmtfs.c does not include this header -- but a file
 * that wants both must rename one of them. */
size_t pandora_qmi_tlv(uint8_t *buffer, uint8_t type, const void *value, uint16_t length);
size_t pandora_qmi_tlv_u8(uint8_t *buffer, uint8_t type, uint8_t value);
size_t pandora_qmi_tlv_u16(uint8_t *buffer, uint8_t type, uint16_t value);
size_t pandora_qmi_tlv_u32(uint8_t *buffer, uint8_t type, uint32_t value);
size_t pandora_qmi_tlv_pair(uint8_t *buffer, uint8_t type, uint32_t first, uint32_t second);

/* One TLV as pandora_qmi_walk() sees it. Return false to stop the walk. */
typedef bool (*pandora_qmi_tlv_fn)(void *context, uint8_t type, const uint8_t *value, uint16_t length);

/*
 * Walk a whole message: check the 7-byte header's payload size against the length, then hand every
 * TLV to `fn` in the order it came. False when the message is malformed (short, or a TLV that runs
 * past the end). *message and *transaction are optional.
 */
bool pandora_qmi_walk(const uint8_t *frame, size_t length, pandora_qmi_tlv_fn fn, void *context);
bool pandora_qmi_walk_message(const uint8_t *frame, size_t length, uint16_t *message,
    uint16_t *transaction, pandora_qmi_tlv_fn fn, void *context);

/*
 * TLV 2, the result: 0 on success, -1 when the message has no result TLV, 1 when it has an error.
 * *result and *error are filled in when there is a TLV to fill them from.
 */
int pandora_qmi_result(const uint8_t *frame, size_t length, uint16_t *result, uint16_t *error);

/*
 * Send one request and remember it: allocates a transaction, writes the header and the TLVs the
 * caller built, and sends it on the client's port. NULL when there is no room in the table, the
 * client is not connected, or the transport refused (its errno is lost; the caller's log says
 * which message it was).
 *
 * The response is not waited for here (see the PORTER'S NOTE in pandora_qmi.c); the caller asks
 * pandora_qmi_txn_state() on its own ticks.
 */
struct pandora_qmi_txn *pandora_qmi_send(struct pandora_qmi_client *client, uint16_t message,
    const uint8_t *tlvs, size_t tlv_bytes, uint64_t timeout_ms);

/* The state of a transaction from the table (PANDORA_QMI_TXN_*). */
int pandora_qmi_txn_state(struct pandora_qmi_txn *txn);

/* Done and successful: true, and *result gets TLV 2's result. False while pending or expired. */
bool pandora_qmi_txn_done(struct pandora_qmi_txn *txn, uint16_t *result);

/* Done with it: the transaction's id goes back to the table. NULL is accepted. */
void pandora_qmi_txn_free(struct pandora_qmi_txn *txn);

/*
 * A datagram arrived on one of our ports: if it is a response whose transaction is in the table,
 * complete that transaction and return it; otherwise NULL (an indication, or a response to
 * something that has already timed out). The caller still parses indications itself.
 */
struct pandora_qmi_txn *pandora_qmi_input(const uint8_t *frame, size_t length);

/* Empty the transaction table; called once, from pandora_cell_start(). */
void pandora_qmi_reset(void);

/* What the table holds: used, in flight, completed. For the log. */
void pandora_qmi_status(char *to, size_t size);

#endif /* PANDORA */

#endif /* _BSD_DEV_PANDORA_CELL_H_ */