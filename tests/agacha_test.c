/* agacha.c contra la regla de Halo 2. SPDX-License-Identifier: GPL-3.0-or-later */
#include "agacha.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* Como el juego: una lectura por cuadro; se agacha si en la primera con el botón
 * apretado el joystick va a menos de la mitad; se levanta al soltarlo. */
typedef struct { unsigned n; bool agachado; } Juego;
static double eje(int v) { return v > 9000 ? (v - 9000) / 23767.0 : v < -9000 ? (v + 9000) / 23767.0 : 0; }
static void lee(Juego *j, bool l3, int x, int y)
{
    j->n = l3 ? j->n + 1 : 0;
    if (j->n == 1) {
        double a = eje(x), b = eje(y);
        if (a * a + b * b < 0.25) {
            j->agachado = true;
        }
    } else if (!j->n) {
        j->agachado = false;
    }
}

int main(void)
{
    unsigned con = 0, antes = 0, total = 0;
    uint64_t peor = 0;
    srand(3);
    for (int k = 0; k < 20000; k++) {
        Agacha a = {0};
        Juego c = {0}, s = {0};
        unsigned fps = 15 + (unsigned)rand() % 16; /* de 15 a 30 cuadros por segundo */
        uint64_t cuadro = 1000000000u / fps, lazo = 1000000u + (unsigned)rand() % 16000000u; /* cada cuánto se lee el control de la Switch */
        uint64_t t = 1000000000u, sig = t + (uint64_t)rand() % cuadro, aprieta = t + 100000000u + (uint64_t)rand() % cuadro, quieto = 0;
        double ang = rand() % 360 * 3.14159265 / 180;
        int x = (int)(cos(ang) * 32767), y = (int)(sin(ang) * 32767), px = 0, py = 0;
        uint32_t cuadros = 77;
        bool l3 = false;
        struct { uint64_t t; bool l3; int x, y; } h[64] = {{0, false, x, y}};
        unsigned nh = 1;
        for (; t < aprieta + 600000000u; t += lazo) {
            while (sig <= t) { /* el juego lee lo que le llegó hace un rato, y muestra su cuadro */
                uint64_t hace = sig - (uint64_t)rand() % 10000000u;
                unsigned i = nh;
                while (i > 1 && h[(i - 1) % 64].t > hace) i--;
                lee(&c, h[(i - 1) % 64].l3, h[(i - 1) % 64].x, h[(i - 1) % 64].y);
                lee(&s, h[(i - 1) % 64].l3, x, y);
                cuadros++, sig += cuadro * (80 + (unsigned)rand() % 41) / 100; /* no todos duran igual */
            }
            l3 = t >= aprieta;
            bool q = agacha_tick(&a, l3, x, y, cuadros, t);
            px = q ? 0 : x, py = q ? 0 : y;
            quieto += q ? lazo : 0;
            h[nh % 64].t = t, h[nh % 64].l3 = l3, h[nh % 64].x = px, h[nh % 64].y = py, nh++;
        }
        total++, con += c.agachado, antes += s.agachado;
        CHECK(px == x && py == y); /* ya camina otra vez, con el botón apretado */
        peor = quieto > peor ? quieto : peor;
    }
    printf("agacharse caminando: %u de %u (antes %u); quieto a lo más %u ms\n", con, total, antes, (unsigned)(peor / 1000000));
    CHECK(con == total && antes == 0 && peor <= 220000000u);
    /* quieto o despacio no se toca; mantenerlo tampoco; sin cuadros, el tope; y soltarlo */
    Agacha a = {0};
    CHECK(!agacha_tick(&a, true, 9000, 9000, 1, 1000));
    CHECK(!agacha_tick(&a, true, 32767, 0, 1, 2000));
    CHECK(!agacha_tick(&a, false, 32767, 0, 1, 3000));
    CHECK(agacha_tick(&a, true, -32768, -32768, 1, 4000));
    CHECK(agacha_tick(&a, true, 32767, 0, 1, 190000000));
    CHECK(!agacha_tick(&a, true, 32767, 0, 1, 201000000));
    CHECK(!agacha_tick(&a, false, 32767, 0, 1, 202000000));
    CHECK(agacha_tick(&a, true, 32767, 0, 1, 203000000));
    CHECK(!agacha_tick(&a, false, 32767, 0, 1, 204000000));
    printf(fails ? "agacha: %d fallas\n" : "agacha: todo bien\n", fails);
    return fails != 0;
}
