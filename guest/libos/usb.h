/* usb.h : guest kernel USB core and driver framework.
 *
 * Kernel drivers register via usb_register_driver(). At boot, usb_init()
 * enumerates USB devices taken over by the host, matches each interface
 * against registered drivers, and calls probe(). Asynchronous interrupt IN
 * packets from the host are delivered to the bound driver's on_intr() callback
 * via the scheduler event hook. */

#ifndef LIBOS_USB_H
#define LIBOS_USB_H

#include <stdint.h>
#include "jotun_usb.h"

#define USB_MAX_DRIVERS 16

struct usb_driver;

struct usb_device {
    uint32_t dev_id;
    struct jotun_usb_devinfo info;
    struct usb_driver *drv[JOTUN_USB_MAX_IFACES];
    void *drv_data[JOTUN_USB_MAX_IFACES];
};

struct usb_driver {
    const char *name;
    /* Return non-zero if this driver handles (dev, iface). */
    int  (*match)(struct usb_device *dev,
                  const struct jotun_usb_ifaceinfo *iface);
    /* Bind to iface_idx; return 0 on success, < 0 to decline. */
    int  (*probe)(struct usb_device *dev, int iface_idx,
                  const struct jotun_usb_ifaceinfo *iface);
    /* Called when an interrupt IN packet arrives on a started endpoint. */
    void (*on_intr)(struct usb_device *dev, int iface_idx, uint8_t ep,
                    const uint8_t *data, uint32_t len);
};

/* Register a kernel USB driver. Call before usb_init(). */
int usb_register_driver(struct usb_driver *drv);

/* Enumerate host-claimed USB devices and bind matching kernel drivers. */
void usb_init(void);

/* Transfer primitives for kernel USB drivers. */
int usb_control(struct usb_device *dev, uint8_t bmRequestType, uint8_t bRequest,
                uint16_t wValue, uint16_t wIndex, void *data, uint16_t len);
int usb_bulk_out(struct usb_device *dev, uint8_t ep, const void *data, uint32_t len);
int usb_bulk_in(struct usb_device *dev, uint8_t ep, void *data, uint32_t len);
int usb_intr_start(struct usb_device *dev, int iface_idx,
                   uint8_t ep, uint16_t max_packet);

#endif /* LIBOS_USB_H */
