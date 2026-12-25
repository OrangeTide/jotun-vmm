/* usb.c : host USB device takeover provider over libusb-1.0. */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libusb.h>
#include "usb.h"

#define USB_INTR_QSIZE   64
#define USB_INTR_MAXPKT  64
#define USB_MAX_READERS  16

struct intr_pkt {
    uint16_t len;
    uint8_t  data[USB_INTR_MAXPKT];
};

struct intr_reader {
    int active;
    volatile int stop;
    struct usbdev *owner;
    int dev_idx;
    uint8_t ep;
    uint16_t max_packet;
    pthread_t th;
    pthread_mutex_t mu;
    struct intr_pkt q[USB_INTR_QSIZE];
    unsigned head;
    unsigned tail;
};

struct host_usb_dev {
    libusb_device_handle *handle;
    struct jotun_usb_devinfo info;
    uint8_t claimed[JOTUN_USB_MAX_IFACES];
    int nclaimed;
};

struct usbdev {
    libusb_context *ctx;
    struct jotun_usb *chan;
    void (*wake)(void *ctx);
    void *wake_ctx;
    struct host_usb_dev devs[JOTUN_USB_MAX_DEVS];
    int ndevs;
    struct intr_reader readers[USB_MAX_READERS];
    int nreaders;
};

int
usb_parse_vidpid(const char *s, uint16_t *vid, uint16_t *pid)
{
    const char *colon;
    char *end;
    unsigned long v, p;

    if (!s)
        return -1;
    colon = strchr(s, ':');
    if (!colon || colon == s || colon[1] == '\0')
        return -1;

    errno = 0;
    v = strtoul(s, &end, 16);
    if (errno || end != colon || v > 0xffffu)
        return -1;

    errno = 0;
    p = strtoul(colon + 1, &end, 16);
    if (errno || *end != '\0' || p > 0xffffu)
        return -1;

    *vid = (uint16_t)v;
    *pid = (uint16_t)p;
    return 0;
}

static int
rule_matches(const struct usb_rule *rules, int nrules, uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < nrules; i++) {
        if (rules[i].vid == vid && rules[i].pid == pid)
            return 1;
    }
    return 0;
}

static void *
intr_reader_main(void *arg)
{
    struct intr_reader *r = arg;
    struct usbdev *ud = r->owner;
    libusb_device_handle *h = ud->devs[r->dev_idx].handle;
    uint8_t buf[USB_INTR_MAXPKT];
    int xfer_len = (r->max_packet > 0 && r->max_packet <= USB_INTR_MAXPKT)
                   ? (int)r->max_packet : USB_INTR_MAXPKT;

    while (!__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
        int actual = 0;
        int rc = libusb_interrupt_transfer(h, r->ep, buf, xfer_len, &actual, 100);
        if (rc == LIBUSB_ERROR_TIMEOUT)
            continue;
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            fprintf(stderr, "usb: dev %d disconnected\n", r->dev_idx);
            break;
        }
        if (rc != 0 || actual <= 0)
            continue;

        pthread_mutex_lock(&r->mu);
        if (r->head - r->tail < USB_INTR_QSIZE) {
            struct intr_pkt *p = &r->q[r->head % USB_INTR_QSIZE];
            p->len = (uint16_t)actual;
            memcpy(p->data, buf, (size_t)actual);
            r->head++;
        }
        pthread_mutex_unlock(&r->mu);

        __atomic_store_n(&ud->chan->evt, 1, __ATOMIC_SEQ_CST);
        if (ud->wake)
            ud->wake(ud->wake_ctx);
    }
    return NULL;
}

struct usbdev *
usb_init(struct jotun_usb *chan, void (*wake)(void *ctx), void *wake_ctx,
         const struct usb_rule *rules, int nrules)
{
    struct usbdev *ud;
    libusb_device **list = NULL;
    ssize_t cnt;

    if (!chan || nrules <= 0)
        return NULL;

    ud = calloc(1, sizeof *ud);
    if (!ud)
        return NULL;
    ud->chan = chan;
    ud->wake = wake;
    ud->wake_ctx = wake_ctx;

    if (libusb_init(&ud->ctx) != 0) {
        fprintf(stderr, "usb: libusb_init failed\n");
        free(ud);
        return NULL;
    }

    cnt = libusb_get_device_list(ud->ctx, &list);
    if (cnt < 0) {
        fprintf(stderr, "usb: libusb_get_device_list failed\n");
        libusb_exit(ud->ctx);
        free(ud);
        return NULL;
    }

    for (ssize_t i = 0; i < cnt && ud->ndevs < (int)JOTUN_USB_MAX_DEVS; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) != 0)
            continue;
        if (!rule_matches(rules, nrules, dd.idVendor, dd.idProduct))
            continue;

        libusb_device_handle *h = NULL;
        int rc = libusb_open(list[i], &h);
        if (rc != 0) {
            fprintf(stderr, "usb: failed to open %04x:%04x: %s\n",
                    dd.idVendor, dd.idProduct, libusb_strerror(rc));
            continue;
        }

        /* Best-effort detach of host kernel driver so the guest takes over. */
        (void)libusb_set_auto_detach_kernel_driver(h, 1);

        struct host_usb_dev *hd = &ud->devs[ud->ndevs];
        hd->handle = h;
        hd->info.vid = dd.idVendor;
        hd->info.pid = dd.idProduct;
        hd->info.dev_class = dd.bDeviceClass;
        hd->info.dev_subclass = dd.bDeviceSubClass;
        hd->info.dev_proto = dd.bDeviceProtocol;
        hd->info.nifaces = 0;
        hd->nclaimed = 0;

        struct libusb_config_descriptor *cfg = NULL;
        if (libusb_get_active_config_descriptor(list[i], &cfg) == 0 && cfg) {
            for (int ifi = 0;
                 ifi < cfg->bNumInterfaces && hd->info.nifaces < JOTUN_USB_MAX_IFACES;
                 ifi++) {
                const struct libusb_interface *iface = &cfg->interface[ifi];
                if (iface->num_altsetting <= 0)
                    continue;
                const struct libusb_interface_descriptor *id = &iface->altsetting[0];
                rc = libusb_claim_interface(h, id->bInterfaceNumber);
                if (rc != 0) {
                    fprintf(stderr, "usb: %04x:%04x iface %d claim failed: %s\n",
                            dd.idVendor, dd.idProduct, id->bInterfaceNumber,
                            libusb_strerror(rc));
                    continue;
                }
                hd->claimed[hd->nclaimed++] = id->bInterfaceNumber;

                struct jotun_usb_ifaceinfo *dst = &hd->info.ifaces[hd->info.nifaces++];
                dst->iface_num = id->bInterfaceNumber;
                dst->iface_class = id->bInterfaceClass;
                dst->iface_subclass = id->bInterfaceSubClass;
                dst->iface_proto = id->bInterfaceProtocol;
                dst->neps = 0;
                for (int e = 0;
                     e < id->bNumEndpoints && dst->neps < JOTUN_USB_MAX_EPS;
                     e++) {
                    const struct libusb_endpoint_descriptor *ed = &id->endpoint[e];
                    struct jotun_usb_epinfo *epd = &dst->eps[dst->neps++];
                    epd->addr = ed->bEndpointAddress;
                    epd->attr = ed->bmAttributes;
                    epd->max_packet = ed->wMaxPacketSize;
                    epd->interval = ed->bInterval;
                }
            }
            libusb_free_config_descriptor(cfg);
        }

        fprintf(stderr, "usb: took over %04x:%04x (dev %d, %d interface(s))\n",
                dd.idVendor, dd.idProduct, ud->ndevs, hd->info.nifaces);
        ud->ndevs++;
    }

    libusb_free_device_list(list, 1);
    return ud;
}

static struct intr_reader *
find_reader(struct usbdev *ud, int dev_idx, uint8_t ep)
{
    for (int i = 0; i < ud->nreaders; i++) {
        if (ud->readers[i].active &&
            ud->readers[i].dev_idx == dev_idx &&
            ud->readers[i].ep == ep)
            return &ud->readers[i];
    }
    return NULL;
}

void
usb_handle(struct usbdev *ud, struct jotun_usb *chan)
{
    if (!ud) {
        if (chan->op == USB_OP_COUNT)
            chan->status = 0;
        else
            chan->status = USB_ENODEV;
        return;
    }

    switch (chan->op) {
    case USB_OP_COUNT:
        chan->status = ud->ndevs;
        return;

    case USB_OP_GET_INFO:
        if (chan->dev_id >= (uint32_t)ud->ndevs) {
            chan->status = USB_ENODEV;
            return;
        }
        memcpy(chan->data, &ud->devs[chan->dev_id].info,
               sizeof(struct jotun_usb_devinfo));
        chan->status = (int32_t)sizeof(struct jotun_usb_devinfo);
        return;

    case USB_OP_CONTROL: {
        if (chan->dev_id >= (uint32_t)ud->ndevs || chan->len > JOTUN_USB_MSIZE) {
            chan->status = USB_EINVAL;
            return;
        }
        int rc = libusb_control_transfer(
            ud->devs[chan->dev_id].handle,
            chan->bmRequestType, chan->bRequest,
            chan->wValue, chan->wIndex,
            chan->data, (uint16_t)chan->len, 1000);
        chan->status = (rc >= 0) ? rc : USB_EIO;
        return;
    }

    case USB_OP_BULK_OUT:
    case USB_OP_BULK_IN: {
        if (chan->dev_id >= (uint32_t)ud->ndevs || chan->len > JOTUN_USB_MSIZE) {
            chan->status = USB_EINVAL;
            return;
        }
        int actual = 0;
        int rc = libusb_bulk_transfer(
            ud->devs[chan->dev_id].handle,
            (uint8_t)chan->ep, chan->data, (int)chan->len, &actual, 1000);
        chan->status = (rc == 0) ? actual : USB_EIO;
        return;
    }

    case USB_OP_INTR_START: {
        if (chan->dev_id >= (uint32_t)ud->ndevs) {
            chan->status = USB_ENODEV;
            return;
        }
        if (find_reader(ud, (int)chan->dev_id, (uint8_t)chan->ep)) {
            chan->status = 0;
            return;
        }
        if (ud->nreaders >= USB_MAX_READERS) {
            chan->status = USB_EINVAL;
            return;
        }
        struct intr_reader *r = &ud->readers[ud->nreaders++];
        memset(r, 0, sizeof *r);
        r->active = 1;
        r->owner = ud;
        r->dev_idx = (int)chan->dev_id;
        r->ep = (uint8_t)chan->ep;
        r->max_packet = (uint16_t)chan->len;
        pthread_mutex_init(&r->mu, NULL);
        if (pthread_create(&r->th, NULL, intr_reader_main, r) != 0) {
            r->active = 0;
            chan->status = USB_EIO;
            return;
        }
        chan->status = 0;
        return;
    }

    case USB_OP_INTR_POLL: {
        struct intr_reader *r = find_reader(ud, (int)chan->dev_id, (uint8_t)chan->ep);
        if (!r) {
            chan->status = USB_ENODEV;
            return;
        }
        pthread_mutex_lock(&r->mu);
        if (r->head == r->tail) {
            pthread_mutex_unlock(&r->mu);
            chan->status = USB_EAGAIN;
            return;
        }
        struct intr_pkt *p = &r->q[r->tail % USB_INTR_QSIZE];
        uint16_t n = p->len;
        memcpy(chan->data, p->data, n);
        r->tail++;
        pthread_mutex_unlock(&r->mu);
        chan->status = (int32_t)n;
        return;
    }

    default:
        chan->status = USB_EINVAL;
        return;
    }
}

void
usb_close(struct usbdev *ud)
{
    if (!ud)
        return;

    for (int i = 0; i < ud->nreaders; i++) {
        if (ud->readers[i].active) {
            __atomic_store_n(&ud->readers[i].stop, 1, __ATOMIC_RELEASE);
            pthread_join(ud->readers[i].th, NULL);
            pthread_mutex_destroy(&ud->readers[i].mu);
        }
    }

    for (int i = 0; i < ud->ndevs; i++) {
        struct host_usb_dev *hd = &ud->devs[i];
        if (!hd->handle)
            continue;
        for (int j = 0; j < hd->nclaimed; j++)
            libusb_release_interface(hd->handle, hd->claimed[j]);
        libusb_close(hd->handle);
    }

    if (ud->ctx)
        libusb_exit(ud->ctx);
    free(ud);
}
