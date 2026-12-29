/* v0.20.60 — los cuatro controles del Xbox, como los ve el controlador USB de un
 * juego: reinicia el puerto, le da dirección al concentrador de cada control y
 * al control de adentro, y lee sus botones. Con el juego andando se ponen y se
 * quitan.
 * gcc -Isource tests/usb_test.c source/usb/{ohci,usb,usb_hub,xid}.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usb/usb.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define RAM 0x100000u
static uint8_t *ram;
static uint64_t t_ns;
static const unsigned k_puerto[4] = {3, 4, 1, 2}; /* de cada jugador, como en la consola */

enum { HCCA = 0x1000, ED = 0x2000, TDS = 0x2100, DAT = 0x3000, ED_INT = 0x4000 };
static uint32_t rd(uint32_t a) { uint32_t v; memcpy(&v, ram + a, 4); return v; }
static void wr(uint32_t a, uint32_t v) { memcpy(ram + a, &v, 4); }
static void ms(unsigned n) { t_ns += n * 1000000ull; usb_tick(t_ns); }
static uint32_t puerto(unsigned n) { return usb_read(0x50 + 4 * n); } /* 1..4 */

/* un paquete: tipo 0 SETUP, 1 OUT, 2 IN; devuelve su código (0 bien, 5 no contesta), 15 si espera */
static unsigned td_pone(uint32_t td, unsigned tipo, uint32_t buf, unsigned len, uint32_t sig)
{
    wr(td, 0xF0000000u | 1u << 18 | tipo << 19 | (tipo ? 3u : 2u) << 24);
    wr(td + 4, len ? buf : 0);
    wr(td + 8, sig);
    wr(td + 12, len ? buf + len - 1 : 0);
    return 0;
}

/* un pedido por el extremo 0; lo que contestó, o -código */
static int control(unsigned addr, uint8_t tipo, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void *d)
{
    const bool in = tipo & 0x80;
    uint8_t s[8] = {tipo, req, (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)idx, (uint8_t)(idx >> 8), (uint8_t)len, (uint8_t)(len >> 8)};
    memcpy(ram + DAT, s, 8);
    memset(ram + DAT + 0x100, 0xEE, 0x100);
    uint32_t td = TDS;
    td_pone(td, 0, DAT, 8, td + 16), td += 16;
    if (len) {
        td_pone(td, in ? 2 : 1, DAT + 0x100, len, td + 16), td += 16;
    }
    td_pone(td, in && len ? 1 : 2, 0, 0, td + 16), td += 16;
    wr(ED, addr | 64u << 16);
    wr(ED + 4, td);
    wr(ED + 8, TDS);
    wr(ED + 12, 0);
    usb_write(0x20, ED);
    usb_write(0x08, 2); /* hay algo en la lista de control */
    for (int i = 0; i < 10 && (rd(ED + 8) & ~15u) != td && !(rd(ED + 8) & 1); i++) {
        ms(1);
        usb_write(0x0C, 2);
    }
    for (uint32_t a = TDS; a < td; a += 16) {
        unsigned cc = rd(a) >> 28;
        if (cc) {
            return -(int)cc;
        }
    }
    if (d && in) {
        memcpy(d, ram + DAT + 0x100, len);
    }
    return len;
}

/* el reporte del control, por su extremo de interrupción; 0 bien */
static int lee(unsigned addr, uint8_t r[20])
{
    td_pone(TDS + 0x80, 2, DAT + 0x300, 20, TDS + 0x90);
    wr(ED_INT, addr | 2u << 7 | 2u << 11 | 32u << 16);
    wr(ED_INT + 4, TDS + 0x90);
    wr(ED_INT + 8, TDS + 0x80);
    wr(ED_INT + 12, 0);
    for (unsigned i = 0; i < 32; i++) wr(HCCA + 4 * i, ED_INT);
    for (int i = 0; i < 4; i++) ms(1), usb_write(0x0C, 2);
    for (unsigned i = 0; i < 32; i++) wr(HCCA + 4 * i, 0);
    memcpy(r, ram + DAT + 0x300, 20);
    return (int)(rd(TDS + 0x80) >> 28);
}

/* Lo que hace un juego al ver un control nuevo en un puerto: queda en 10 + p. */
static bool enumera(unsigned p)
{
    const unsigned n = k_puerto[p], hub = 1 + p, pad = 10 + p;
    uint8_t b[32];
    if (!(puerto(n) & 1)) {
        return false;
    }
    usb_write(0x50 + 4 * n, 1u << 16); /* visto */
    usb_write(0x50 + 4 * n, 1u << 4);  /* reiniciar el puerto */
    CHECK((puerto(n) & 0x100003u) == 0x100003u);
    usb_write(0x50 + 4 * n, 1u << 20);
    if (control(0, 0x80, 6, 0x0100, 0, 18, b) != 18 || b[4] != 9) return false; /* un concentrador */
    if (control(0, 0x00, 5, (uint16_t)hub, 0, 0, NULL) != 0) return false;
    if (control(hub, 0x00, 9, 1, 0, 0, NULL) != 0) return false;
    if (control(hub, 0xA3, 0, 0, 1, 4, b) != 4 || (b[0] & 3) != 1 || !(b[2] & 1)) return false; /* en su puerto 1, algo */
    if (control(hub, 0xA3, 0, 0, 2, 4, b) != 4 || b[0] & 1) return false; /* sin tarjeta de memoria */
    control(hub, 0x23, 1, 16, 1, 0, NULL);
    control(hub, 0x23, 3, 4, 1, 0, NULL); /* reiniciarlo */
    control(hub, 0x23, 1, 20, 1, 0, NULL);
    if (control(0, 0x00, 5, (uint16_t)pad, 0, 0, NULL) != 0) return false;
    if (control(pad, 0xC1, 6, 0x4200, 0, 16, b) != 16 || b[1] != 0x42 || b[4] != 1) return false; /* un control */
    return control(pad, 0x00, 9, 1, 0, 0, NULL) == 0;
}

static void pon(unsigned p, uint16_t bot)
{
    NcPadState s = {.buttons = bot, .lx = (int16_t)(1000 * (p + 1))};
    nc_pad_set(p, &s);
}

static void arranca(void)
{
    usb_init(ram, RAM);
    usb_write(0x18, HCCA);
    usb_write(0x04, 0x94); /* operacional, listas de control y periódica */
    usb_write(0x10, 0x80000040u); /* avisar cuando cambia un puerto */
}

int main(void)
{
    uint8_t r[20];
    ram = calloc(1, RAM);
    arranca();
    for (unsigned p = 0; p < 4; p++) pon(p, (uint16_t)(1u << p));

    /* solo el 1 */
    CHECK((puerto(3) & 1) && !(puerto(4) & 1) && !(puerto(1) & 1) && !(puerto(2) & 1));
    CHECK(enumera(0) && lee(10, r) == 0 && r[1] == 20 && r[2] == 1);
    for (unsigned p = 1; p < 4; p++) CHECK(!enumera(p));

    /* llegan el 2 y el 3 con el juego andando */
    usb_write(0x0C, 0xFFFFFFFFu);
    CHECK(!usb_irq());
    usb_pads(6); /* el 1 está siempre */
    CHECK(usb_pads_puestos() == 7 && usb_irq() && (puerto(4) & 0x10001u) == 0x10001u && (puerto(1) & 1) && !(puerto(2) & 1));
    usb_write(0x0C, 0xFFFFFFFFu);
    CHECK(enumera(1) && enumera(2));
    for (unsigned p = 0; p < 3; p++) {
        CHECK(lee(10 + p, r) == 0 && r[2] == 1u << p && nc_rd16(r + 12) == 1000 * (p + 1)); /* cada uno, lo suyo */
    }
    usb_write(0x0C, 0xFFFFFFFFu);
    usb_pads(7);
    CHECK(!usb_irq()); /* los mismos: nada que avisar */

    /* la vibración, a cada uno */
    uint8_t v[6] = {0, 6, 0x34, 0x12, 0x78, 0x56};
    memcpy(ram + DAT + 0x100, v, 6);
    uint16_t g = 1, c = 1;
    {
        /* SET_REPORT con datos de salida */
        uint8_t s[8] = {0x21, 9, 0, 2, 0, 0, 6, 0};
        memcpy(ram + DAT, s, 8);
        td_pone(TDS, 0, DAT, 8, TDS + 16), td_pone(TDS + 16, 1, DAT + 0x100, 6, TDS + 32), td_pone(TDS + 32, 2, 0, 0, TDS + 48);
        wr(ED, 11u | 64u << 16), wr(ED + 4, TDS + 48), wr(ED + 8, TDS), wr(ED + 12, 0);
        usb_write(0x20, ED), usb_write(0x08, 2), ms(4);
    }
    nc_pad_rumble(1, &g, &c);
    CHECK(g == 0x1234 && c == 0x5678);
    nc_pad_rumble(0, &g, &c);
    CHECK(!g && !c);

    /* se va el 2: el puerto avisa, no contesta, y los otros siguen */
    usb_write(0x0C, 0xFFFFFFFFu);
    usb_pads(5);
    CHECK(usb_irq() && (puerto(4) & 0x30003u) == 0x30000u);
    CHECK(lee(11, r) == 5 && control(2, 0x80, 6, 0x0100, 0, 18, NULL) == -5);
    CHECK(lee(10, r) == 0 && r[2] == 1 && lee(12, r) == 0 && r[2] == 4);
    /* y vuelve */
    usb_pads(7);
    CHECK((puerto(4) & 0x10001u) == 0x10001u && lee(11, r) == 5); /* hay que saludarlo de nuevo */
    CHECK(enumera(1) && lee(11, r) == 0 && r[2] == 2);
    nc_pad_rumble(1, &g, &c);
    CHECK(!g && !c); /* recién puesto, quieto */

    /* otro juego: los que están, desde el principio */
    usb_pads(15);
    arranca();
    for (unsigned p = 0; p < 4; p++) CHECK(enumera(p));
    for (unsigned p = 0; p < 4; p++) CHECK(lee(10 + p, r) == 0 && r[2] == 1u << p);

    /* poner y quitar sin parar mientras el juego los usa */
    srand(1);
    unsigned van = 0;
    for (int i = 0; i < 3000; i++) {
        unsigned q = (unsigned)rand() & 15;
        usb_pads(q), ms((unsigned)rand() % 3);
        q |= 1;
        unsigned p = (unsigned)rand() & 3;
        if (q >> p & 1) {
            bool si = enumera(p) && lee(10 + p, r) == 0 && r[2] == 1u << p;
            van += si;
            CHECK(si);
        } else {
            CHECK(!enumera(p) && lee(10 + p, r) == 5);
        }
    }
    printf("cuatro controles; %u veces puestos y leídos de 3000 cambios\n", van);
    free(ram);
    printf(fails ? "%d fallas\n" : "todo bien (USB)\n", fails);
    return fails != 0;
}
