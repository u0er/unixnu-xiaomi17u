/*
 * PANDORA QMI: the wire format of a QMI message and the table of transactions waiting for their
 * answers. No transport, no service, no port: the caller supplies a send callback and feeds every
 * datagram it receives back in.
 *
 * Where this came from (work/baseband-port/cell-nas-qmi-spec.md):
 *
 *   3.2   the 7-byte header and the 3-byte TLV header, the type codes, little-endian everywhere
 *   10.3  the function list: header, TLV, walk, result, send, txn_done, txn_free
 *   10.5  the dependency order: this file is step 1 and depends on nothing
 *
 * HakiOS's equivalent is drivers/modem/hakios.qmi.c (hakios_qmi_encode() at :388,
 * hakios_qmi_decode() at :448, TLV_HEADER at :218) plus the transaction half of sys/hakios.qmi.h
 * (qmi_txn_init at :850, qmi_send_request at :885, hakios_qmi_txn_wait_ms at :941).
 *
 * PORTER'S NOTE (the two places this file does not follow HakiOS):
 *
 *   1. HakiOS codes messages with Linux's qmi_helpers: a table of struct qmi_elem_info describes
 *      each message and one generic encoder walks it (hakios.qmi.h:59-67). The port plan says not
 *      to copy that (spec 10.3: "do not copy HakiOS's table-driven qmi_elem_info mechanism ...
 *      twenty-odd messages of our own do not justify it; hand-written TLVs are clearer and easier
 *      to compare against HakiOS's byte arrays"). So there is no table here: the caller writes its
 *      TLVs with pandora_qmi_tlv_*(), which is what makes the byte arrays of spec 4/5/7/8
 *      directly checkable against this code.
 *
 *   2. A transaction does not block (HakiOS's hakios_qmi_txn_wait_ms() sleeps until the answer or
 *      the timeout). Here the answer completes the transaction from whatever thread the QRTR link
 *      delivers it on, and the caller asks pandora_qmi_txn_state() on its own ticks. The reason is
 *      that one thread has to keep pandora_ipa_poll() running while the QMI state machine waits,
 *      and a thread asleep in a QMI wait is a data path that has stopped: the receive endpoints'
 *      aggregation window is 500 us (spec 4.1). The state machine's phases are timers of their
 *      own, so a wait of three seconds is three ticks rather than a sleep.
 *
 * Nothing in here knows a byte order but the wire's: every number in a TLV is little-endian and
 * every helper converts it, so what pandora_qmi_le32() returns is a host-order integer already
 * and must not be passed through ntohl (spec 3.2 -- this is the "silent killer" the spec warns
 * about: WDS's IPv4 address arrives as 10.0.0.1 -> 0x0A000001, and pandora_cell.c's put32(), which
 * is big-endian, is what turns it into a network-order frame field).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/ether_if_module.h>
#include <net/if_ether.h>
#include <net/bpf.h>
#include <net/if_types.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <pexpert/pexpert.h>
#include "pandora_modem.h"
#include "pandora_ipa.h"
#include "pandora_qrtr.h"
#include "pandora_cell.h"

#if defined(PANDORA)

/* ---- the frame ------------------------------------------------------------------------------ */

/*
 * A request or a response: the 7-byte header and the TLVs. The largest TLV list any message here
 * needs is the UIM provisioning session's (spec 7.3: eighteen bytes plus an AID of at most 32),
 * so 1 KB is nine times the biggest frame and small enough for the kernel stack. PORTER'S NOTE:
 * HakiOS keeps these on the stack too (hakios.mpss.c:5636, `uint8_t bind[7 + 11 + 4]`).
 */
#define PANDORA_QMI_FRAME_MAX   1024

static inline uint16_t
put_le16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	return value;
}

uint16_t
pandora_qmi_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

uint32_t
pandora_qmi_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The header's "length of the rest" field. */
static uint16_t
frame_payload_length(const uint8_t *frame)
{
	return pandora_qmi_le16(frame + 5);
}

size_t
pandora_qmi_header(uint8_t *buffer, uint8_t type, uint16_t transaction, uint16_t message,
    size_t tlv_bytes)
{
	if (buffer == NULL || tlv_bytes > 0xffff) {
		return 0;
	}
	buffer[0] = type;
	put_le16(buffer + 1, transaction);
	put_le16(buffer + 3, message);
	put_le16(buffer + 5, (uint16_t)tlv_bytes);
	return PANDORA_QMI_HEADER;
}

size_t
pandora_qmi_tlv(uint8_t *buffer, uint8_t type, const void *value, uint16_t length)
{
	if (buffer == NULL) {
		return 0;
	}
	buffer[0] = type;
	put_le16(buffer + 1, length);
	if (length != 0) {
		if (value == NULL) {
			return 0;
		}
		memcpy(buffer + PANDORA_QMI_TLV_HEADER, value, length);
	}
	return PANDORA_QMI_TLV_HEADER + (size_t)length;
}

size_t
pandora_qmi_tlv_u8(uint8_t *buffer, uint8_t type, uint8_t value)
{
	return pandora_qmi_tlv(buffer, type, &value, 1);
}

size_t
pandora_qmi_tlv_u16(uint8_t *buffer, uint8_t type, uint16_t value)
{
	uint8_t bytes[2];

	put_le16(bytes, value);
	return pandora_qmi_tlv(buffer, type, bytes, sizeof(bytes));
}

size_t
pandora_qmi_tlv_u32(uint8_t *buffer, uint8_t type, uint32_t value)
{
	uint8_t bytes[4];

	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
	bytes[2] = (uint8_t)(value >> 16);
	bytes[3] = (uint8_t)(value >> 24);
	return pandora_qmi_tlv(buffer, type, bytes, sizeof(bytes));
}

size_t
pandora_qmi_tlv_pair(uint8_t *buffer, uint8_t type, uint32_t first, uint32_t second)
{
	uint8_t bytes[8];

	bytes[0] = (uint8_t)first;
	bytes[1] = (uint8_t)(first >> 8);
	bytes[2] = (uint8_t)(first >> 16);
	bytes[3] = (uint8_t)(first >> 24);
	bytes[4] = (uint8_t)second;
	bytes[5] = (uint8_t)(second >> 8);
	bytes[6] = (uint8_t)(second >> 16);
	bytes[7] = (uint8_t)(second >> 24);
	return pandora_qmi_tlv(buffer, type, bytes, sizeof(bytes));
}

/* ---- walking one ---------------------------------------------------------------------------- */

bool
pandora_qmi_walk_message(const uint8_t *frame, size_t length, uint16_t *message,
    uint16_t *transaction, pandora_qmi_tlv_fn fn, void *context)
{
	size_t at = PANDORA_QMI_HEADER;
	uint16_t payload;

	if (frame == NULL || length < PANDORA_QMI_HEADER) {
		return false;
	}
	payload = frame_payload_length(frame);
	/*
	 * Spec 3.2: the header's length is "of the rest", so a message that does not agree with it is
	 * not a message. HakiOS's NAS parser makes the same check (hakios.nas.c:22-23) and refuses
	 * the frame; so does this.
	 */
	if ((size_t)payload != length - PANDORA_QMI_HEADER) {
		return false;
	}
	if (message != NULL) {
		*message = pandora_qmi_le16(frame + 3);
	}
	if (transaction != NULL) {
		*transaction = pandora_qmi_le16(frame + 1);
	}
	while (at < length) {
		uint8_t type;
		uint16_t size;

		if (length - at < PANDORA_QMI_TLV_HEADER) {
			return false;
		}
		type = frame[at];
		size = pandora_qmi_le16(frame + at + 1);
		at += PANDORA_QMI_TLV_HEADER;
		if ((size_t)size > length - at) {
			return false;
		}
		if (fn != NULL && !fn(context, type, frame + at, size)) {
			/* The walker's own stop, not a malformed message. */
			return true;
		}
		at += size;
	}
	return true;
}

bool
pandora_qmi_walk(const uint8_t *frame, size_t length, pandora_qmi_tlv_fn fn, void *context)
{
	return pandora_qmi_walk_message(frame, length, NULL, NULL, fn, context);
}

struct result_search {
	uint16_t result;
	uint16_t error;
	bool found;
};

static bool
result_walk(void *context, uint8_t type, const uint8_t *value, uint16_t length)
{
	struct result_search *search = context;

	/*
	 * TLV 2 is the result: a 16-bit result and a 16-bit error. Both are little-endian on the
	 * wire like every other number here.
	 */
	if (type != 2 || length < 4) {
		return true;
	}
	search->found = true;
	search->result = pandora_qmi_le16(value);
	search->error = pandora_qmi_le16(value + 2);
	return false;
}

int
pandora_qmi_result(const uint8_t *frame, size_t length, uint16_t *result, uint16_t *error)
{
	struct result_search search = { 0, 0, false };

	if (!pandora_qmi_walk(frame, length, result_walk, &search) || !search.found) {
		return -1;
	}
	if (result != NULL) {
		*result = search.result;
	}
	if (error != NULL) {
		*error = search.error;
	}
	return search.result == 0 && search.error == 0 ? 0 : 1;
}

/* ---- the transaction table ------------------------------------------------------------------ */

/*
 * Sixteen transactions. HakiOS's table is the qmi_handle's single `txn` pointer plus Linux's
 * transaction ids; here every service has its own client, and the requests one service can have
 * in flight at once is at most two (a WDS start and the settings that follow it), so sixteen
 * across all six services is generous. PORTER'S NOTE: the table is static, not kalloc'd. The
 * pointers pandora_qmi_send() hands out stay valid forever, which is what makes it safe for the
 * link thread to complete a transaction while the cell thread is looking at it.
 */
#define PANDORA_QMI_TRANSACTIONS        16

struct pandora_qmi_txn {
	uint16_t transaction;                   /* the wire's, nonzero */
	uint16_t message;                       /* what was asked; a response must agree */
	uint16_t result;                        /* TLV 2, once done */
	uint16_t error;                         /* TLV 2's second half */
	bool used;                              /* in the table */
	bool done;                              /* an answer arrived */
	bool expired;                           /* timed out; a late answer no longer matches */
	uint64_t deadline;                      /* absolute ns, 0: no timeout */
};

static LCK_GRP_DECLARE(qmi_lock_group, "pandora-qmi");
static LCK_MTX_DECLARE(qmi_lock, &qmi_lock_group);

static struct pandora_qmi_txn qmi_transactions[PANDORA_QMI_TRANSACTIONS];
static uint16_t qmi_transaction_next;

/* Absolute nanoseconds since boot: what a deadline is compared against. */
static uint64_t
qmi_now_ns(void)
{
	uint64_t uptime, nanoseconds;

	clock_get_uptime(&uptime);
	absolutetime_to_nanoseconds(uptime, &nanoseconds);
	return nanoseconds;
}

void
pandora_qmi_reset(void)
{
	lck_mtx_lock(&qmi_lock);
	bzero(qmi_transactions, sizeof(qmi_transactions));
	qmi_transaction_next = 0;
	lck_mtx_unlock(&qmi_lock);
}

/* An unused transaction, with an id no other live transaction has. Called with the lock held. */
static struct pandora_qmi_txn *
transaction_take_locked(uint16_t message, uint64_t timeout_ms)
{
	struct pandora_qmi_txn *txn = NULL;
	uint16_t id;
	unsigned tries;

	for (unsigned i = 0; i < PANDORA_QMI_TRANSACTIONS; i++) {
		if (!qmi_transactions[i].used) {
			txn = &qmi_transactions[i];
			break;
		}
	}
	if (txn == NULL) {
		return NULL;
	}
	for (tries = 0; tries < 0x10000; tries++) {
		bool taken = false;

		if (++qmi_transaction_next == 0) {
			qmi_transaction_next = 1;
		}
		id = qmi_transaction_next;
		for (unsigned i = 0; i < PANDORA_QMI_TRANSACTIONS; i++) {
			if (qmi_transactions[i].used && qmi_transactions[i].transaction == id) {
				taken = true;
				break;
			}
		}
		if (!taken) {
			break;
		}
	}
	if (tries == 0x10000) {
		return NULL;
	}
	bzero(txn, sizeof(*txn));
	txn->used = true;
	txn->transaction = id;
	txn->message = message;
	txn->deadline = timeout_ms == 0 ? 0 : qmi_now_ns() + timeout_ms * 1000000ull;
	return txn;
}

struct pandora_qmi_txn *
pandora_qmi_send(struct pandora_qmi_client *client, uint16_t message, const uint8_t *tlvs,
    size_t tlv_bytes, uint64_t timeout_ms)
{
	uint8_t frame[PANDORA_QMI_FRAME_MAX];
	struct pandora_qmi_txn *txn;
	size_t length;
	int error;

	if (client == NULL || client->transmit == NULL || !client->connected) {
		return NULL;
	}
	if (tlv_bytes > 0xffff || tlv_bytes + PANDORA_QMI_HEADER > sizeof(frame)) {
		return NULL;
	}
	lck_mtx_lock(&qmi_lock);
	txn = transaction_take_locked(message, timeout_ms);
	lck_mtx_unlock(&qmi_lock);
	if (txn == NULL) {
		return NULL;
	}
	length = pandora_qmi_header(frame, PANDORA_QMI_REQUEST, txn->transaction, message, tlv_bytes);
	if (length == 0) {
		pandora_qmi_txn_free(txn);
		return NULL;
	}
	if (tlv_bytes != 0) {
		memcpy(frame + length, tlvs, tlv_bytes);
	}
	length += tlv_bytes;
	/*
	 * The send is outside the lock: the transport (pandora_mpss_qrtr_send()) takes the QRTR
	 * layer's own lock, and this one must never be held across it.
	 */
	error = client->transmit(client->context, client->node, client->port, frame, length);
	if (error != 0) {
		pandora_qmi_txn_free(txn);
		return NULL;
	}
	return txn;
}

int
pandora_qmi_txn_state(struct pandora_qmi_txn *txn)
{
	int state;

	if (txn == NULL) {
		return PANDORA_QMI_TXN_INVALID;
	}
	lck_mtx_lock(&qmi_lock);
	if (!txn->used) {
		state = PANDORA_QMI_TXN_INVALID;
	} else if (txn->done) {
		state = PANDORA_QMI_TXN_DONE;
	} else if (txn->expired) {
		state = PANDORA_QMI_TXN_EXPIRED;
	} else if (txn->deadline != 0 && qmi_now_ns() >= txn->deadline) {
		/*
		 * Marked here rather than by a timer: from now on a late answer will not match, which
		 * is what lets the caller free the transaction without racing the link thread.
		 */
		txn->expired = true;
		state = PANDORA_QMI_TXN_EXPIRED;
	} else {
		state = PANDORA_QMI_TXN_PENDING;
	}
	lck_mtx_unlock(&qmi_lock);
	return state;
}

bool
pandora_qmi_txn_done(struct pandora_qmi_txn *txn, uint16_t *result)
{
	bool done;

	if (txn == NULL) {
		return false;
	}
	lck_mtx_lock(&qmi_lock);
	done = txn->used && txn->done;
	if (done && result != NULL) {
		*result = txn->result;
	}
	lck_mtx_unlock(&qmi_lock);
	return done;
}

void
pandora_qmi_txn_free(struct pandora_qmi_txn *txn)
{
	if (txn == NULL) {
		return;
	}
	lck_mtx_lock(&qmi_lock);
	txn->used = false;
	txn->done = false;
	txn->expired = false;
	lck_mtx_unlock(&qmi_lock);
}

struct pandora_qmi_txn *
pandora_qmi_input(const uint8_t *frame, size_t length)
{
	struct pandora_qmi_txn *found = NULL;
	struct result_search search = { 0, 0, false };

	if (frame == NULL || length < PANDORA_QMI_HEADER) {
		return NULL;
	}
	/* Only a response completes a transaction; an indication is the caller's to parse. */
	if (frame[0] != PANDORA_QMI_RESPONSE) {
		return NULL;
	}
	if ((size_t)frame_payload_length(frame) != length - PANDORA_QMI_HEADER) {
		return NULL;
	}
	/*
	 * Everything below happens under the one lock, the TLV walk included, so that a transaction
	 * cannot be freed and handed to someone else between the match and the write.
	 */
	lck_mtx_lock(&qmi_lock);
	for (unsigned i = 0; i < PANDORA_QMI_TRANSACTIONS; i++) {
		struct pandora_qmi_txn *txn = &qmi_transactions[i];

		if (txn->used && !txn->done && !txn->expired &&
		    txn->transaction == pandora_qmi_le16(frame + 1) &&
		    txn->message == pandora_qmi_le16(frame + 3)) {
			found = txn;
			break;
		}
	}
	if (found != NULL && pandora_qmi_walk(frame, length, result_walk, &search) && search.found) {
		found->result = search.result;
		found->error = search.error;
		found->done = true;
	}
	lck_mtx_unlock(&qmi_lock);
	return found;
}

void
pandora_qmi_status(char *to, size_t size)
{
	unsigned used = 0, pending = 0;
	char line[96];

	if (to == NULL || size == 0) {
		return;
	}
	lck_mtx_lock(&qmi_lock);
	for (unsigned i = 0; i < PANDORA_QMI_TRANSACTIONS; i++) {
		if (!qmi_transactions[i].used) {
			continue;
		}
		used++;
		if (!qmi_transactions[i].done) {
			pending++;
		}
	}
	lck_mtx_unlock(&qmi_lock);
	snprintf(line, sizeof(line), "QMI %u/%u transactions in flight",
	    pending, used == 0 ? 0 : used);
	strlcpy(to, line, size);
}

#endif /* PANDORA */