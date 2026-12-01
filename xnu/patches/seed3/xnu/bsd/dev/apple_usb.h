/*
 * apple_usb.h -- Apple USB device communication stack for UniXNU.
 *
 * Layer boundaries (see docs/usb/APPLE_USB_ARCHITECTURE.md):
 *
 *   transport (sweet_usb.c)  <->  mux (apple_usbmux.c)  <->  services
 *
 * The transport knows only bytes.  It hands complete bulk-OUT packets to
 * apple_usbmux_input() and pulls bytes for bulk-IN from apple_usbmux_next_tx().
 * The mux layer knows frames and connections but not plist or AFC payloads.
 * Services (lockdown, AFC) know only their own protocol.
 */
#ifndef _BSD_DEV_APPLE_USB_H_
#define _BSD_DEV_APPLE_USB_H_

#include <sys/types.h>

/* ---- transport -> mux ---- */
void     apple_usbmux_input(const uint8_t *buf, uint32_t len);
uint32_t apple_usbmux_next_tx(uint8_t *buf, uint32_t maxlen);
void     apple_usbmux_link_up(void);
void     apple_usbmux_link_down(void);
int      apple_usbmux_active(void);

/* ---- services -> mux ---- */
int  apple_mux_send(void *conn, const void *buf, uint32_t len);
uint32_t apple_mux_space(void *conn);
void apple_mux_close(void *conn);

/*
 * A service is bound to a device-side TCP port.  open() returns a private
 * context for the connection (or NULL to refuse it); close() must release it.
 */
struct apple_service {
	const char *name;
	uint16_t    port;
	void      (*open)(void *conn, void **ctx);
	void      (*input)(void *conn, void *ctx, const uint8_t *buf, uint32_t len);
	void      (*close)(void *conn, void *ctx);
};

extern struct apple_service apple_lockdown_service;
extern struct apple_service apple_afc_service;

/* Set by the lockdown service once it hands out the AFC port. */
#define APPLE_AFC_PORT  0x0F00

/* Shared helpers (apple_services.c) */
uint32_t apple_be32(const uint8_t *p);
uint64_t apple_be64(const uint8_t *p);
uint64_t apple_le64(const uint8_t *p);
void     apple_put_be32(uint8_t *p, uint32_t v);
void     apple_put_be16(uint8_t *p, uint16_t v);
void     apple_put_le64(uint8_t *p, uint64_t v);

#endif /* _BSD_DEV_APPLE_USB_H_ */
