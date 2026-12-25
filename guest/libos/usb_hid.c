/* usb_hid.c : guest kernel USB HID boot keyboard driver.
 *
 * Binds to any USB HID Boot Keyboard interface (class 3, subclass 1, proto 1),
 * configures boot protocol, polls its interrupt IN endpoint via the USB core,
 * translates 8-byte boot keyboard reports into ASCII / ANSI escape sequences,
 * and injects them into the guest console TTY so user-space apps transparently
 * receive keystrokes without knowing about USB. */

#include "usb_hid.h"
#include "usb.h"

#include <stdint.h>

#include "linuxelf.h"
#include "mem.h"
#include "print.h"
#include "string.h"

#define USB_CLASS_HID           3
#define USB_SUBCLASS_BOOT       1
#define USB_PROTO_KEYBOARD      1

#define HID_REQ_SET_IDLE        0x0A
#define HID_REQ_SET_PROTOCOL    0x0B

#define MOD_LCTRL   0x01
#define MOD_LSHIFT  0x02
#define MOD_RCTRL   0x10
#define MOD_RSHIFT  0x20

struct hid_kbd_state {
    uint8_t prev_keys[6];
};

static const char hid_normal[128] = {
    [0x04] = 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
             'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
    [0x1E] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    [0x28] = '\r', '\x1b', '\x7f', '\t', ' ',
    [0x2D] = '-', '=', '[', ']', '\\', '#', ';', '\'', '`', ',', '.', '/',
};

static const char hid_shift[128] = {
    [0x04] = 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
             'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
    [0x1E] = '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',
    [0x28] = '\r', '\x1b', '\x7f', '\t', ' ',
    [0x2D] = '_', '+', '{', '}', '|', '~', ':', '"', '~', '<', '>', '?',
};

static void
push_str(const char *s)
{
    while (*s)
        con_input_push((uint8_t)*s++);
}

static void
emit_key(uint8_t mod, uint8_t code)
{
    int shift = (mod & (MOD_LSHIFT | MOD_RSHIFT)) != 0;
    int ctrl  = (mod & (MOD_LCTRL | MOD_RCTRL)) != 0;

    switch (code) {
    case 0x4A: push_str("\x1b[H");  return; /* Home */
    case 0x4C: push_str("\x1b[3~"); return; /* Delete */
    case 0x4D: push_str("\x1b[F");  return; /* End */
    case 0x4F: push_str("\x1b[C");  return; /* Right */
    case 0x50: push_str("\x1b[D");  return; /* Left */
    case 0x51: push_str("\x1b[B");  return; /* Down */
    case 0x52: push_str("\x1b[A");  return; /* Up */
    default: break;
    }

    if (code >= 128)
        return;

    char ch = shift ? hid_shift[code] : hid_normal[code];
    if (!ch)
        return;

    if (ctrl) {
        if (ch >= 'a' && ch <= 'z')
            ch = (char)(ch - 'a' + 1);
        else if (ch >= 'A' && ch <= 'Z')
            ch = (char)(ch - 'A' + 1);
    }
    con_input_push((uint8_t)ch);
}

static int
hid_kbd_match(struct usb_device *dev, const struct jotun_usb_ifaceinfo *iface)
{
    (void)dev;
    return iface->iface_class == USB_CLASS_HID &&
           iface->iface_subclass == USB_SUBCLASS_BOOT &&
           iface->iface_proto == USB_PROTO_KEYBOARD;
}

static int
hid_kbd_probe(struct usb_device *dev, int iface_idx,
              const struct jotun_usb_ifaceinfo *iface)
{
    /* Find the interrupt IN endpoint. */
    const struct jotun_usb_epinfo *intr_ep = NULL;
    for (int i = 0; i < iface->neps; i++) {
        const struct jotun_usb_epinfo *ep = &iface->eps[i];
        if ((ep->addr & 0x80u) && (ep->attr & 0x03u) == 3u) {
            intr_ep = ep;
            break;
        }
    }
    if (!intr_ep)
        return -1;

    struct hid_kbd_state *st = kmalloc(sizeof *st);
    if (!st)
        return -1;
    memset(st, 0, sizeof *st);
    dev->drv_data[iface_idx] = st;

    /* Best-effort SET_PROTOCOL(Boot=0) and SET_IDLE(0). */
    (void)usb_control(dev, 0x21, HID_REQ_SET_PROTOCOL, 0, iface->iface_num, NULL, 0);
    (void)usb_control(dev, 0x21, HID_REQ_SET_IDLE, 0, iface->iface_num, NULL, 0);

    if (usb_intr_start(dev, iface_idx, intr_ep->addr, intr_ep->max_packet) != 0) {
        kfree(st);
        dev->drv_data[iface_idx] = NULL;
        return -1;
    }

    con_printf("usb-hid: keyboard %04x:%04x bound (ep 0x%02x)\n",
               dev->info.vid, dev->info.pid, intr_ep->addr);
    return 0;
}

static void
hid_kbd_on_intr(struct usb_device *dev, int iface_idx, uint8_t ep,
                const uint8_t *data, uint32_t len)
{
    (void)ep;
    if (len < 8)
        return;

    struct hid_kbd_state *st = dev->drv_data[iface_idx];
    if (!st)
        return;

    uint8_t mod = data[0];
    const uint8_t *keys = &data[2];

    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (k == 0 || k == 1)
            continue;
        int was_down = 0;
        for (int j = 0; j < 6; j++) {
            if (st->prev_keys[j] == k) {
                was_down = 1;
                break;
            }
        }
        if (!was_down)
            emit_key(mod, k);
    }

    memcpy(st->prev_keys, keys, 6);
}

static struct usb_driver hid_kbd_driver = {
    .name    = "usb-hid-kbd",
    .match   = hid_kbd_match,
    .probe   = hid_kbd_probe,
    .on_intr = hid_kbd_on_intr,
};

void
usb_hid_init(void)
{
    usb_register_driver(&hid_kbd_driver);
}
