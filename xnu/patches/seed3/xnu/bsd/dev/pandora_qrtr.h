/*
 * PANDORA QRTR: the port a caller holds, the two callbacks it is given, and the calls the QRTR block
 * of bsd/dev/pandora_qrtr.c answers.
 *
 * The interface half is HakiOS's sys/hakios.qrtr.h one for one and in its order, with hakios_qrtr_*
 * renamed pandora_qrtr_*: the receive and server callback types, struct pandora_qrtr_ops with its four
 * commented members, and the four calls it describes. struct pandora_qrtr_port comes with them rather
 * than beside them -- in HakiOS it is defined in the middle of hakios.mpss.c (:3082), but a caller on
 * this side has to see its first field. No field was added, dropped or reordered.
 *
 * pandora_qrtr.c is the QRTR port itself: pandora_mpss.c feeds it the link's messages and pumps it,
 * pandora_rmtfs.c and pandora_ipa.c open ports on it.
 */
#ifndef _BSD_DEV_PANDORA_QRTR_H_
#define _BSD_DEV_PANDORA_QRTR_H_

#if defined(PANDORA)

#include <sys/types.h>
#include <kern/thread.h>

/* ---- the interface (HakiOS sys/hakios.qrtr.h, renamed) ---------------------------------------------- */

struct pandora_qrtr_port;

/*
 * A datagram arrived at one of our ports: from (node, port), length bytes at data, which is only
 * valid for the duration of the call.
 */
typedef void (*pandora_qrtr_receive_t)(void *context, uint32_t node, uint32_t port, const void *data,
    size_t length);

/*
 * A service we looked up came (arrived) or went: service, and the version and instance as the wire
 * has them, at (node, port).
 */
typedef void (*pandora_qrtr_server_t)(void *context, bool arrived, uint32_t service, uint32_t version,
    uint32_t instance, uint32_t node, uint32_t port);

/*
 * The QRTR port, as HakiOS defines it at hakios.mpss.c:3082 with no field changed: number is 0 when the
 * port is free, the table is sixteen of these (pq_ports), and the number is what a service is
 * published under. Opaque to everything but pandora_qrtr.c, but for the number.
 */
struct pandora_qrtr_port {
	uint32_t number;                        /* 0: free */
	pandora_qrtr_receive_t receive;         /* a datagram arrived at this port */
	pandora_qrtr_server_t server;           /* a lookup of ours got an answer */
	void *context;
	struct {
		uint32_t service, instance;     /* the instance as on the wire: version | instance << 8; 0: any */
		bool asked;
		bool fresh;                     /* not yet told of the services that were there before it */
	} lookups[4];
};

struct pandora_qrtr_ops {
	/* A port of our node, with these callbacks; NULL when the table is full. */
	struct pandora_qrtr_port * (*open)(pandora_qrtr_receive_t receive, pandora_qrtr_server_t server,
	    void *context);
	/* One datagram to (node, port) on this port; 0, or an errno. */
	int (*send)(struct pandora_qrtr_port *port, uint32_t node, uint32_t to_port, const void *data,
	    size_t length);
	/* Have this port told of a service, from now on and of those already there; 0, or an errno. */
	int (*lookup)(struct pandora_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance);
	/* Give the port up: no callback comes after this returns. */
	void (*close)(struct pandora_qrtr_port *port);
};

/*
 * The same four calls for callers that hold the port rather than the table. pandora_qrtr.c defines
 * them all; pandora_mpss_qrtr() is the table, NULL until the link's IPCRTR channel is open.
 */
struct pandora_qrtr_port *pandora_qrtr_open(pandora_qrtr_receive_t receive, pandora_qrtr_server_t server,
    void *context);
int pandora_mpss_qrtr_send(struct pandora_qrtr_port *port, uint32_t node, uint32_t to, const void *data,
    size_t length);
int pandora_qrtr_lookup(struct pandora_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance);
void pandora_qrtr_close(struct pandora_qrtr_port *port);

/* A port's number: its first field, for callers that publish a service on it (:3083). */
uint32_t pandora_qrtr_port_number(const struct pandora_qrtr_port *port);

/* One datagram of any type, the control port's included (:3114). */
int pandora_mpss_qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length);

/* The link's side: one message in (:3256), and the lookups made since the last look (:3326). */
void pandora_qrtr_input(const uint8_t *data, uint32_t length);
void pandora_qrtr_fresh(void);

/* The table, or NULL until the channel is open (:3429). */
const struct pandora_qrtr_ops *pandora_mpss_qrtr(void);

/*
 * The link thread's thread_t, which the caller's link thread sets (HakiOS hakios.mpss.c:5078) so that
 * pandora_qrtr_close() can tell a call from inside a callback (:3407) from one outside it.
 */
extern thread_t pandora_qrtr_link_thread;

/* ---- what this file takes from the rest of the modem stack ------------------------------------------ */

/*
 * Our services announced to a node on the control port: one of pandora_our_servers[] (pandora_modem.h,
 * stored in pandora_rmtfs.c), or, with end, the empty "new server" that ends an answer to a lookup.
 * HakiOS's qrtr_announce() and qrtr_announce_all() (:3955, :3967), which bsd/dev/pandora_rmtfs.c
 * defines here because it owns the services they announce.
 */
void pandora_qrtr_announce(uint32_t node, unsigned server, bool end);
void pandora_qrtr_announce_all(uint32_t node);

#endif /* PANDORA */

#endif /* _BSD_DEV_PANDORA_QRTR_H_ */
