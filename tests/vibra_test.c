/* v0.20.26 — la vibración: del reporte que manda el juego (por el extremo de
 * interrupción o con SET_REPORT) a la fuerza de cada banda.
 * gcc -Isource tests/vibra_test.c source/vibra.c source/usb/xid.c */
#include <stdio.h>

#include "usb/usb.h"
#include "vibra.h"


static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    uint16_t g = 1, c = 1;
    NcUsbDev *d = nc_xid_gamepad_new(0);
    nc_pad_rumble(0, &g, &c);
    CHECK(g == 0 && c == 0);
    uint8_t r[6] = {0, 6, 0x34, 0x12, 0xFF, 0xFF};
    CHECK(d->data(d, false, 2, r, 6) == 6);
    nc_pad_rumble(0, &g, &c);
    CHECK(g == 0x1234 && c == 0xFFFF && nc_pad_rumble_n() == 1);
    d->data(d, false, 2, r, 6); /* lo mismo: no cuenta */
    CHECK(nc_pad_rumble_n() == 1);
    static const uint8_t set[8] = {0x21, 0x09, 0x00, 0x02, 0, 0, 6, 0};
    uint8_t q[6] = {0, 6, 0, 0, 0, 0};
    CHECK(d->control(d, set, q, 6) == 0);
    nc_pad_rumble(0, &g, &c);
    CHECK(g == 0 && c == 0 && nc_pad_rumble_n() == 2);
    d->data(d, false, 2, r, 6);
    nc_xid_gamepad_new(0); /* otro juego: empieza quieto */
    nc_pad_rumble(0, &g, &c);
    CHECK(g == 0 && c == 0);

    float b, a, pb, pa;
    for (unsigned n = 0; n < VIBRA_N; n++) {
        vibra_mapa(n, 0, 0, &b, &a);
        CHECK(b == 0 && a == 0);
        vibra_mapa(n, 65535, 65535, &b, &a);
        CHECK(n == VIBRA_NO ? b == 0 && a == 0 : b > 0.3f && b <= 1.0f && a == b);
    }
    vibra_mapa(VIBRA_FUERTE, 0x8000, 0, &b, &a); /* cada motor, su banda */
    CHECK(b > 0.5f && b < 0.6f && a == 0);
    pb = pa = 0;
    for (unsigned v = 0; v < 65536; v += 257) { /* más fuerza nunca da menos */
        vibra_mapa(VIBRA_NORMAL, (uint16_t)v, (uint16_t)v, &b, &a);
        CHECK(b >= pb && a >= pa && b <= 1 && a <= 1);
        pb = b, pa = a;
    }
    printf(fails ? "%d fallas\n" : "todo bien (vibración)\n", fails);
    return fails != 0;
}
