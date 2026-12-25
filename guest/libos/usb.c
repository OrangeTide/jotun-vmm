/* usb.c : guest kernel USB core and driver framework. */

#include "usb.h"
#include "usb_hid.h"

#include <stdint.h>

#include "arch.h"
#include "print.h"
#include "string.h"
#include "task.h"

#define USB_MAX_INTR_EPS 16

struct usb_intr_binding {
    int active;
    int dev_idx;
    int iface_idx;
    uint8_t ep;
};

static volatile int usb_lock;
static struct usb_driver *drivers[USB_MAX_DRIVERS];
static int ndrivers;

static struct usb_device devices[JOTUN_USB_MAX_DEVS];
static int ndevices;

static struct usb_intr_binding intr_eps[USB_MAX_INTR_EPS];
static int nintr_eps;

static struct jotun_usb *
chan(void)
{
    return (struct jotun_usb *)(uintptr_t)JOTUN_USB_BASE;
}

static unsigned long
lock_chan(void)
{
    unsigned long f = arch_irq_save();
    while (__atomic_exchange_n(&usb_lock, 1, __ATOMIC_ACQUIRE))
        arch_cpu_relax();
    return f;
}

static void
unlock_chan(unsigned long f)
{
    __atomic_store_n(&usb_lock, 0, __ATOMIC_RELEASE);
    arch_irq_restore(f);
}

static void
doorbell(void)
{
    *(volatile uint32_t *)(uintptr_t)JOTUN_USB_DOORBELL = 1;
}

int
usb_register_driver(struct usb_driver *drv)
{
    if (!drv || ndrivers >= USB_MAX_DRIVERS)
        return -1;
    drivers[ndrivers++] = drv;
    return 0;
}

int
usb_control(struct usb_device *dev, uint8_t bmRequestType, uint8_t bRequest,
            uint16_t wValue, uint16_t wIndex, void *data, uint16_t len)
{
    if (!dev || len > JOTUN_USB_MSIZE)
        return USB_EINVAL;

    unsigned long f = lock_chan();
    struct jotun_usb *c = chan();
    c->op = USB_OP_CONTROL;
    c->dev_id = dev->dev_id;
    c->bmRequestType = bmRequestType;
    c->bRequest = bRequest;
    c->wValue = wValue;
    c->wIndex = wIndex;
    c->len = len;
    if (data && len > 0 && !(bmRequestType & 0x80u))
        memcpy(c->data, data, len);
    doorbell();
    int rc = c->status;
    if (rc > 0 && data && (bmRequestType & 0x80u)) {
        uint32_t n = (uint32_t)rc;
        if (n > len)
            n = len;
        memcpy(data, c->data, n);
    }
    unlock_chan(f);
    return rc;
}

int
usb_bulk_out(struct usb_device *dev, uint8_t ep, const void *data, uint32_t len)
{
    if (!dev || len > JOTUN_USB_MSIZE)
        return USB_EINVAL;

    unsigned long f = lock_chan();
    struct jotun_usb *c = chan();
    c->op = USB_OP_BULK_OUT;
    c->dev_id = dev->dev_id;
    c->ep = ep;
    c->len = len;
    if (data && len > 0)
        memcpy(c->data, data, len);
    doorbell();
    int rc = c->status;
    unlock_chan(f);
    return rc;
}

int
usb_bulk_in(struct usb_device *dev, uint8_t ep, void *data, uint32_t len)
{
    if (!dev || len > JOTUN_USB_MSIZE)
        return USB_EINVAL;

    unsigned long f = lock_chan();
    struct jotun_usb *c = chan();
    c->op = USB_OP_BULK_IN;
    c->dev_id = dev->dev_id;
    c->ep = ep;
    c->len = len;
    doorbell();
    int rc = c->status;
    if (rc > 0 && data) {
        uint32_t n = (uint32_t)rc;
        if (n > len)
            n = len;
        memcpy(data, c->data, n);
    }
    unlock_chan(f);
    return rc;
}

int
usb_intr_start(struct usb_device *dev, int iface_idx,
               uint8_t ep, uint16_t max_packet)
{
    if (!dev || nintr_eps >= USB_MAX_INTR_EPS)
        return USB_EINVAL;

    unsigned long f = lock_chan();
    struct jotun_usb *c = chan();
    c->op = USB_OP_INTR_START;
    c->dev_id = dev->dev_id;
    c->ep = ep;
    c->len = max_packet;
    doorbell();
    int rc = c->status;
    unlock_chan(f);

    if (rc == 0) {
        struct usb_intr_binding *b = &intr_eps[nintr_eps++];
        b->active = 1;
        b->dev_idx = (int)dev->dev_id;
        b->iface_idx = iface_idx;
        b->ep = ep;
    }
    return rc;
}

/* Scheduler event hook: when the host flags usb->evt, drain all queued
 * interrupt IN packets and dispatch them to their bound kernel drivers. */
static void
usb_event_hook(void)
{
    if (!__atomic_exchange_n(&chan()->evt, 0, __ATOMIC_SEQ_CST))
        return;

    uint8_t pkt[64];
    for (int i = 0; i < nintr_eps; i++) {
        struct usb_intr_binding *b = &intr_eps[i];
        if (!b->active)
            continue;
        struct usb_device *dev = &devices[b->dev_idx];
        struct usb_driver *drv = dev->drv[b->iface_idx];
        if (!drv || !drv->on_intr)
            continue;

        for (;;) {
            unsigned long f = lock_chan();
            struct jotun_usb *c = chan();
            c->op = USB_OP_INTR_POLL;
            c->dev_id = dev->dev_id;
            c->ep = b->ep;
            doorbell();
            int rc = c->status;
            uint32_t n = 0;
            if (rc > 0) {
                n = (uint32_t)rc;
                if (n > sizeof pkt)
                    n = sizeof pkt;
                memcpy(pkt, c->data, n);
            }
            unlock_chan(f);

            if (rc <= 0)
                break;
            drv->on_intr(dev, b->iface_idx, b->ep, pkt, n);
        }
    }
}

void
usb_init(void)
{
    /* Register built-in kernel USB drivers before enumerating devices. */
    usb_hid_init();

    unsigned long f = lock_chan();
    struct jotun_usb *c = chan();
    c->op = USB_OP_COUNT;
    doorbell();
    int count = c->status;
    unlock_chan(f);

    if (count <= 0)
        return;
    if (count > (int)JOTUN_USB_MAX_DEVS)
        count = (int)JOTUN_USB_MAX_DEVS;

    con_printf("usb: %d device(s) attached\n", count);

    for (int i = 0; i < count; i++) {
        struct usb_device *dev = &devices[ndevices];
        memset(dev, 0, sizeof *dev);
        dev->dev_id = (uint32_t)i;

        f = lock_chan();
        c = chan();
        c->op = USB_OP_GET_INFO;
        c->dev_id = (uint32_t)i;
        doorbell();
        int rc = c->status;
        if (rc == (int)sizeof(struct jotun_usb_devinfo))
            memcpy(&dev->info, c->data, sizeof(struct jotun_usb_devinfo));
        unlock_chan(f);

        if (rc != (int)sizeof(struct jotun_usb_devinfo))
            continue;

        ndevices++;
        con_printf("usb: dev %d: %04x:%04x (%d interface(s))\n",
                   i, dev->info.vid, dev->info.pid, dev->info.nifaces);

        for (int ifi = 0; ifi < dev->info.nifaces; ifi++) {
            const struct jotun_usb_ifaceinfo *iface = &dev->info.ifaces[ifi];
            for (int d = 0; d < ndrivers; d++) {
                struct usb_driver *drv = drivers[d];
                if (drv->match && drv->match(dev, iface)) {
                    if (drv->probe && drv->probe(dev, ifi, iface) == 0) {
                        dev->drv[ifi] = drv;
                        con_printf("usb: dev %d iface %d -> driver '%s'\n",
                                   i, iface->iface_num, drv->name);
                        break;
                    }
                }
            }
        }
    }

    if (nintr_eps > 0)
        task_add_event_hook(usb_event_hook);
}
