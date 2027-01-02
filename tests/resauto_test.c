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
        Escena e = {20, 1, 1.2, 33.3};
        corre(&m, &e, 30, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO && m.a.cambios <= 2);
        corre(&m, &e, 300, true, RES_MANO);
        CHECK(m.a.paso == RES_MANO && m.a.cambios <= 2);
        corre(&m, &e, 30, true, RES_BASE); /* en la base */
        CHECK(m.a.paso == RES_BASE);
        corre(&m, &e, 3, true, RES_MANO); /* y fuera de ella, enseguida */
        CHECK(m.a.paso == RES_MANO);
    }
    { /* v0.20.56: por encima de la pantalla solo si sobra la mitad del cuadro */
        Mundo m = {0}, q = {0};
        Escena e = {20, 1, 2.2, 33.3}, l = {20, 1, 0.8, 33.3};
        corre(&m, &e, 120, true, RES_MANO); /* 720 líneas: 7.6 ms; 1080: 15.9 (de 33.3) */
        CHECK(m.a.paso == RES_MANO);
        e.px = 3; /* 1080: 21.3 ms: no; 900: 15.1 */
        corre(&q, &e, 120, true, RES_MANO);
        CHECK(q.a.paso == 4);
        memset(&q, 0, sizeof(q));
        corre(&q, &l, 120, true, RES_BASE);
        CHECK(q.a.paso == RES_BASE);
    }
    { /* el filtro de las texturas: primero baja la resolución; si ni así, se apaga, y vuelve cuando sobra */
        DetAuto d = {0};
        double t = 1, g = 0;
        uint32_t n = 0;
        unsigned fl = 0;
        bool si = true;
        const struct { double ms, seg; bool baja, espera_si; } caso[] = {
            {10, 60, false, true}, {31, 30, true, true}, {31, 30, false, false}, {31, 200, false, false}, {10, 20, false, true}, {31, 8, false, false}, {10, 60, false, false}, {10, 100, false, true},
        };
        for (unsigned i = 0; i < sizeof(caso) / sizeof(caso[0]); i++) {
            for (double fin = t + caso[i].seg * 1000; t < fin; t += 33.3) {
                g += caso[i].ms * 1e6, n++, fl++;
                si = det_auto(&d, (uint64_t)t, (uint64_t)g, n, fl, caso[i].baja);
            }
            CHECK(si == caso[i].espera_si);
        }
        CHECK(d.cambios == 4);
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
        CHECK(m.a.paso == RES_PANTALLA(RES_MANO));
        corre(&m, &p, 8, true, RES_MANO);
        CHECK(m.a.paso <= 1);
        double f = corre(&m, &p, 60, true, RES_MANO);
        CHECK(f > 28);
        corre(&m, &l, 400, true, RES_MANO);
        CHECK(m.a.paso == RES_PANTALLA(RES_MANO));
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
        CHECK(m.a.cambios == c && m.a.paso == RES_PANTALLA(RES_MANO));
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
    { /* v0.20.69: el reloj del procesador: bajo si le sobra, y al máximo cuando hace falta */
        static const unsigned mhz[] = {1224, 1428, 1581, 1785, 1963};
        static const struct { double c; int s, quiere; } esc[] = {{8, 60, 0}, {28, 60, 4}, {17, 120, -1}, {45, 30, 4}, {8, 300, 0}, {24, 60, 4}, {31, 60, 4}};
        RelojAuto r = {0};
        double t = 1000, juego = 0, libre = 0;
        for (unsigned e = 0; e < sizeof(esc) / sizeof(esc[0]); e++) { /* c: los ms que tarda un cuadro a 1963 (de 33.4) */
            double t1 = t + esc[e].s * 1000.0, lento = 0, suma = 0, nn = 0;
            while (t < t1) {
                int n = reloj_auto(&r, (uint64_t)t, (uint64_t)(juego * 1e6), (uint64_t)(libre * 1e6), mhz, 5);
                double c = esc[e].c * 1963 / mhz[n], dura = c > 33.37 ? c : 33.37;
                t += dura, juego += 33.37, libre += dura - c;
                lento += dura > 34 && esc[e].c < 33 ? dura : 0;
                suma += mhz[n], nn++;
            }
            printf("  un cuadro en %.0f ms a 1963 MHz: termina a %u, %.0f de media, %.1f s lentos\n", esc[e].c, mhz[r.nivel], suma / nn, lento / 1000);
            CHECK(lento < 1000);
            CHECK(esc[e].quiere < 0 || r.nivel == esc[e].quiere);
        }
        CHECK(r.cambios < 30);
        int antes = r.nivel; /* en pausa: se queda */
        for (int i = 0; i < 100; i++) t += 100, reloj_auto(&r, (uint64_t)t, (uint64_t)(juego * 1e6), (uint64_t)(libre * 1e6), mhz, 5);
        CHECK(r.nivel == antes);
    }
    { /* v0.20.78: el reloj de la gráfica: bajo si le sobra, al máximo si no alcanza, y quieto en medio */
        static const unsigned mhz[] = {307, 384, 460, 614, 768};
        static const struct { double c, f; int s; bool tope; int quiere; } esc[] = {
            {5, 30, 40, true, 0}, {16, 30, 60, true, 4}, {15, 30, 60, true, 3}, {5, 60, 60, true, 1}, {24, 30, 40, true, 4}, {5, 30, 60, false, 4}, {5, 30, 90, true, 0}, {12, 60, 60, true, 4}};
        RelojGpu r = {0};
        double t = 1000, gns = 0;
        unsigned nn = 0;
        for (unsigned e = 0; e < sizeof(esc) / sizeof(esc[0]); e++) { /* c: los ms que le toma un cuadro a 768 */
            double t1 = t + esc[e].s * 1000.0, lento = 0;
            while (t < t1) {
                int n = reloj_gpu(&r, (uint64_t)t, (uint64_t)gns, nn, nn, esc[e].tope, mhz, 5);
                double c = esc[e].c * 768 / mhz[n], dura = 1000 / esc[e].f;
                lento += c > dura ? c : 0;
                t += c > dura ? c : dura, gns += c * 1e6, nn++;
            }
            printf("  la gráfica, un cuadro en %.0f ms a 768 MHz y %.0f por segundo%s: termina a %u, %.1f s lentos\n", esc[e].c, esc[e].f, esc[e].tope ? "" : " (falta resolución)", mhz[r.nivel], lento / 1000);
            CHECK(lento < 2500 && r.nivel == esc[e].quiere);
        }
        CHECK(r.cambios < 25);
        const int antes = r.nivel;
        for (int i = 0; i < 100; i++) t += 100, reloj_gpu(&r, (uint64_t)t, (uint64_t)gns, nn, nn, true, mhz, 5);
        CHECK(r.nivel == antes); /* en pausa */
    }
    printf(g_mal ? "%d fallas\n" : "todo bien\n", g_mal);
    return g_mal != 0;
}
