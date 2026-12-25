/* usbtest.c : unit tests for usb_parse_vidpid (host/usb.c, included directly
 * so only the parser is exercised; the rest of usb.c is dead-stripped). */
#include <stdio.h>

#include "../host/usb.c"

static int fails;

static void
ok(const char *s, unsigned ev, unsigned ep)
{
    uint16_t v = 0, p = 0;
    int r = usb_parse_vidpid(s, &v, &p);

    if (r != 0 || v != ev || p != ep) {
        printf("FAIL parse %s -> r=%d %04x:%04x (want %04x:%04x)\n",
               s ? s : "(null)", r, v, p, ev, ep);
        fails++;
    }
}

static void
bad(const char *s)
{
    uint16_t v = 0, p = 0;

    if (usb_parse_vidpid(s, &v, &p) == 0) {
        printf("FAIL parse %s accepted as %04x:%04x (want error)\n",
               s ? s : "(null)", v, p);
        fails++;
    }
}

int
main(void)
{
    ok("046d:c52b", 0x046d, 0xc52b);
    ok("0x046d:0xc52b", 0x046d, 0xc52b);
    ok("0:0", 0, 0);
    ok("1:2", 1, 2);
    ok("ffff:FFFF", 0xffff, 0xffff);
    ok("046D:C52B", 0x046d, 0xc52b);

    bad(NULL);
    bad("");
    bad("046d");
    bad(":c52b");
    bad("046d:");
    bad("046d:c52b:1");
    bad("046d:c52b ");
    bad("10000:0");
    bad("0:10000");
    bad("zz:0");
    bad("0:zz");
    bad("046d:c52bx");
    bad("-1:0");

    if (fails) {
        printf("usbtest: %d failure(s)\n", fails);
        return 1;
    }
    printf("usbtest: ok\n");
    return 0;
}
