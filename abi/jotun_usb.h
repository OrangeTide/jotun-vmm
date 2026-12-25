/* jotun_usb.h : the USB passthrough channel between the guest USB core and the
 * host libusb provider.
 *
 * Shared verbatim by both sides, so it uses only fixed-width integer types and
 * no libc. Like the 9P and net channels it is one outstanding synchronous
 * request at a time: the guest fills the fields, stores to the USB doorbell
 * (an MMIO exit), and the host writes the result back before the store returns.
 *
 * Asynchronous interrupt IN data (e.g. HID keyboard reports) is polled by a
 * host reader thread into a per-endpoint queue. When a packet arrives the host
 * sets `evt` and raises the guest event interrupt; the guest's event hook
 * clears `evt` and drains packets via USB_OP_INTR_POLL. */

#ifndef JOTUN_USB_H
#define JOTUN_USB_H

#include <stdint.h>

/* Low-memory map: sits above the net channel (0x29000) and well below the
 * guest image at 1 MiB. Doorbell follows JOTUN_EVENT_EOI (0xE0100030). */
#define JOTUN_USB_BASE      0x32000u
#define JOTUN_USB_DOORBELL  0xE0100038ull
#define JOTUN_USB_MSIZE     4096u

#define JOTUN_USB_MAX_DEVS    8u
#define JOTUN_USB_MAX_IFACES  4u
#define JOTUN_USB_MAX_EPS     4u

/* Operations (guest to host). */
enum {
    USB_OP_COUNT      = 1,  /* return number of taken-over devices in status */
    USB_OP_GET_INFO   = 2,  /* fill data[] with struct jotun_usb_devinfo */
    USB_OP_CONTROL    = 3,  /* synchronous control transfer */
    USB_OP_BULK_OUT   = 4,  /* bulk/interrupt OUT transfer */
    USB_OP_BULK_IN    = 5,  /* bulk IN transfer */
    USB_OP_INTR_START = 6,  /* start host background polling on interrupt IN ep */
    USB_OP_INTR_POLL  = 7,  /* pop one queued interrupt IN packet into data[] */
};

/* Negative status codes returned in jotun_usb.status. */
#define USB_EAGAIN  (-11)
#define USB_EIO     (-5)
#define USB_ENODEV  (-19)
#define USB_EINVAL  (-22)

struct jotun_usb_epinfo {
    uint8_t  addr;          /* bEndpointAddress (bit 7 = IN) */
    uint8_t  attr;          /* bmAttributes (bits 0..1 = transfer type) */
    uint16_t max_packet;    /* wMaxPacketSize */
    uint8_t  interval;      /* bInterval */
    uint8_t  _pad[3];
};

struct jotun_usb_ifaceinfo {
    uint8_t  iface_num;     /* bInterfaceNumber */
    uint8_t  iface_class;   /* bInterfaceClass */
    uint8_t  iface_subclass;/* bInterfaceSubClass */
    uint8_t  iface_proto;   /* bInterfaceProtocol */
    uint8_t  neps;          /* number of valid entries in eps[] */
    uint8_t  _pad[3];
    struct jotun_usb_epinfo eps[JOTUN_USB_MAX_EPS];
};

struct jotun_usb_devinfo {
    uint16_t vid;
    uint16_t pid;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_proto;
    uint8_t  nifaces;       /* number of valid entries in ifaces[] */
    struct jotun_usb_ifaceinfo ifaces[JOTUN_USB_MAX_IFACES];
};

struct jotun_usb {
    uint32_t op;
    uint32_t dev_id;
    uint32_t ep;
    uint32_t len;           /* request length in, or max_packet for INTR_START */
    int32_t  status;        /* >= 0 on success (count/bytes), < 0 on error */
    uint32_t evt;           /* host sets 1 when intr data queued; guest clears */
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t _pad;
    uint8_t  data[JOTUN_USB_MSIZE];
};

#endif /* JOTUN_USB_H */
