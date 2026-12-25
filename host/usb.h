/* usb.h : host USB device takeover provider over libusb-1.0.
 *
 * Claims physical USB devices authorized by the guest manifest or CLI
 * (--usb vid:pid), detaches host kernel drivers where supported, and services
 * the guest's jotun_usb MMIO channel. */

#ifndef HOST_USB_H
#define HOST_USB_H

#include <stdint.h>
#include "jotun_usb.h"

struct usb_rule {
    uint16_t vid;
    uint16_t pid;
};

struct usbdev;

/* Open and claim all host USB devices matching rules[0..nrules-1].
 * chan is the shared jotun_usb page in guest RAM; wake(wake_ctx) is called
 * when an interrupt IN packet is queued so the guest receives an event IRQ.
 * Returns NULL if nrules == 0 or libusb cannot be initialized. */
struct usbdev *usb_init(struct jotun_usb *chan,
                        void (*wake)(void *ctx), void *wake_ctx,
                        const struct usb_rule *rules, int nrules);

/* Service one synchronous MMIO doorbell write on the USB channel. */
void usb_handle(struct usbdev *ud, struct jotun_usb *chan);

/* Stop background reader threads, release claimed interfaces, and close. */
void usb_close(struct usbdev *ud);

/* Parse a "vid:pid" hex string (e.g. "046d:c52b" or "0x046d:0xc52b").
 * Returns 0 on success, -1 on invalid syntax. */
int usb_parse_vidpid(const char *s, uint16_t *vid, uint16_t *pid);

#endif /* HOST_USB_H */
