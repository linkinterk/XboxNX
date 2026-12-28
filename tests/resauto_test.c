/* v0.20.51: la resolución automática contra una gráfica y un juego de mentira.
 * gcc -std=gnu11 -O2 -Wall -Wextra -Werror -Isource -o resauto_test tests/resauto_test.c source/resauto.c */
#include "resauto.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_mal;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); g_mal++; } } while (0)

typedef struct {
    double cpu;      /* ms del procesador por cuadro */
    double fijo, px; /* ms de la gráfica: lo que no depende de los puntos, y por cada 640x480 */
    double tope;     /* el juego no va más rápido que esto (ms por cuadro) */
} Escena;

typedef struct { ResAuto a; double t, gns, fl; uint32_t n; double fps; } Mundo;

static double corre(Mundo *m, const Escena *e, double seg, bool ancha, int max)
{
    double fin = m->t + seg * 1000, suma = 0, cu = 0;
    while (m->t < fin) {
        float x, y;
        res_escala(m->a.paso, ancha, &x, &y);
        double g = (e->fijo + e->px * x * y) * (0.95 + 0.1 * rand() / RAND_MAX), c = e->cpu * (0.9 + 0.2 * rand() / RAND_MAX);
        double d = fmax(fmax(g, c), e->tope);
        m->t += d, m->gns += g * 1e6, m->n++, m->fl++;
        suma += d, cu++;
        res_auto(&m->a, (uint64_t)m->t + 1, (uint64_t)m->gns, m->n, (unsigned)m->fl, ancha, max);
    }
    return 1000 * cu / suma;
}

int main(void)
{
    { /* un juego de 30 que casi no usa la gráfica: a lo más alto, y ahí se queda */
        Mundo m = {0};
        Escena e = {20, 1, 3, 33.3};
        corre(&m, &e, 30, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO && m.a.cambios <= 2);
        corre(&m, &e, 300, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO && m.a.cambios <= 2);
        corre(&m, &e, 30, true, RES_BASE); /* en la base */
        CHECK(m.a.paso == RES_BASE);
        corre(&m, &e, 3, true, RES_MANO); /* y fuera de ella, enseguida */
        CHECK(m.a.paso == RES_MANO);
    }
    { /* Halo 2 en la mano a 60: sube lo que cabe sin bajar de 60 */
        Mundo m = {0};
        Escena e = {12, 1.5, 4, 16.7};
        corre(&m, &e, 60, true, RES_MANO);
        CHECK(m.a.paso >= 2);
        double f = corre(&m, &e, 60, true, RES_MANO);
        CHECK(f > 58);
        printf("a 60: paso %d, %.1f FPS, %u cambios\n", m.a.paso, f, m.a.cambios);
    }
    { /* una gráfica cargada: en el original, sin probar a cada rato */
        Mundo m = {0};
        Escena e = {10, 6, 22, 33.3};
        double f = corre(&m, &e, 600, true, RES_MANO);
        CHECK(m.a.paso == 0 && m.a.cambios <= 2 && f > 29);
    }
    { /* pasa a una parte pesada: baja en pocos segundos; y vuelve cuando se puede */
        Mundo m = {0};
        Escena l = {15, 1, 4, 33.3}, p = {15, 4, 17, 33.3};
        corre(&m, &l, 20, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO);
        corre(&m, &p, 8, true, RES_MANO);
        CHECK(m.a.paso <= 1);
        double f = corre(&m, &p, 60, true, RES_MANO);
        CHECK(f > 28);
        corre(&m, &l, 400, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO);
    }
    { /* justo en el borde: pocos cambios en diez minutos */
        for (double px = 6; px < 14; px += 0.5) {
            Mundo m = {0};
            Escena e = {20, 2, px, 33.3};
            double f = corre(&m, &e, 600, true, RES_MANO);
            CHECK(m.a.cambios <= 16);
            CHECK(f > 28.5);
            if (m.a.cambios > 6) printf("px %.1f: paso %d, %u cambios, %.1f FPS\n", px, m.a.paso, m.a.cambios, f);
        }
    }
    { /* al azar: nunca se sale de sus pasos, y a 4:3 también */
        for (int s = 0; s < 200; s++) {
            Mundo m = {0};
            bool ancha = s & 1;
            for (int k = 0; k < 20; k++) {
                Escena e = {5 + rand() % 40, rand() % 10, 1 + rand() % 25, rand() % 2 ? 33.3 : 16.7};
                int max = rand() % 4 ? RES_MANO : RES_BASE;
                corre(&m, &e, 2 + rand() % 30, ancha, max);
                CHECK(m.a.paso >= 0 && m.a.paso <= max);
            }
        }
    }
    { /* una carga (sin cuadros) no cambia nada */
        Mundo m = {0};
        Escena e = {20, 1, 4, 33.3};
        corre(&m, &e, 20, true, RES_MANO);
        unsigned c = m.a.cambios;
        for (int i = 0; i < 100; i++) {
            m.t += 500;
            res_auto(&m.a, (uint64_t)m.t, (uint64_t)m.gns, m.n, (unsigned)m.fl, true, RES_MANO);
        }
        CHECK(m.a.cambios == c && m.a.paso == RES_MANO);
    }
    { /* v0.20.53: a 30 solo cuando el procesador no llega a 60 */
        static const struct { double cpu; int s; } esc[] = {{10, 60}, {20, 120}, {24, 60}, {9, 200}, {15.9, 200}, {40, 30}, {8, 60}};
        LimAuto l = {0};
        double t = 1000, juego = 0, libre = 0, lento = 0, total = 0;
        unsigned fl = 0;
        for (unsigned e = 0; e < sizeof(esc) / sizeof(esc[0]); e++) {
            bool en30 = false;
            double t1 = t + esc[e].s * 1000.0, lento1 = 0;
            while (t < t1) {
                double c = esc[e].cpu, v = en30 ? 33.37 : 16.68, dura = c > v ? c : v; /* un cuadro: v del juego, c de verdad */
                t += dura, juego += v, libre += dura - c, fl++;
                lento1 += dura > v * 1.02 ? dura : 0;
                en30 = lim_auto(&l, (uint64_t)t, (uint64_t)(juego * 1e6), (uint64_t)(libre * 1e6), fl);
            }
            printf("  un cuadro en %.1f ms: a %d, %.1f s en cámara lenta de %d\n", esc[e].cpu, l.en30 ? 30 : 60, lento1 / 1000, esc[e].s);
            CHECK(esc[e].cpu > 33 || lento1 < 10000);
            CHECK(l.en30 == (esc[e].cpu > 16.7) || esc[e].cpu > 13);
            lento += lento1, total += esc[e].s;
        }
        CHECK(l.cambios < 12);
    }
    printf(g_mal ? "%d fallas\n" : "todo bien\n", g_mal);
    return g_mal != 0;
}
