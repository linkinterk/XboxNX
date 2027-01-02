/* v0.20.68: el sonido sin chasquidos. Veinte voces con un tono cada una mientras
 * el "juego" les cambia el volumen sin parar, como GTA San Andreas (unas 17 000
 * veces por segundo: agarra la voz, le pone el volumen y la suelta). Lo que no
 * sea los tonos es basura: se mide. Después, voces tan fuertes que la suma se
 * pasa del máximo, y cambios de volumen de golpe. */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "apu/apu.h"
#include "apu/apu_regs.h"
#include "kernel.h"

#define VBASE 0x100000u
#define SGE 0x300000u
#define DATOS 0x400000u
#define LARGO 4800 /* 0,1 s: cada tono, un múltiplo de 10 Hz */
#define NV 20
#define V0 100 /* las primeras 64 son las 3D */
static Kernel *K;
static Vm VM;
static int fallas;
extern uint32_t g_vp_held_skips, g_vp_held_waits;
static uint64_t ahora(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void W(uint32_t o, uint32_t v) { apu_write(K, o, 4, v); }
static void P(uint32_t m, uint32_t v) { W(0x20000 + m, v); }
static void wr(uint32_t a, uint32_t v) { memcpy(VM.ram + a, &v, 4); }

#define GRABA (48000u * 8u)
static int16_t g_s[GRABA][2];
static volatile uint32_t g_n;
static void sale(void *c, const int16_t *st, unsigned n)
{
    (void)c;
    if (g_n + n <= GRABA) {
        memcpy(g_s[g_n], st, n * 4u);
        g_n += n;
    }
}
static int tono(int i) { return 300 + i * 170; }
static uint32_t vol(uint32_t db64) { return (db64 & 0xFFF) << 4 | (db64 & 0xFFF) << 20 | 0xF000F; } /* 1/64 dB */
static void gira(uint64_t ns) { for (uint64_t t = ahora(); ahora() - t < ns;) { } }
static void pone(int v, uint32_t x, uint64_t ns)
{
    P(NV1BA0_PIO_SET_CURRENT_VOICE, (uint32_t)v);
    P(NV1BA0_PIO_VOICE_LOCK, 1);
    P(NV1BA0_PIO_SET_VOICE_TAR_VOLA, x);
    gira(ns);
    P(NV1BA0_PIO_VOICE_LOCK, 0);
}
/* lo que no es ninguno de los tonos, en dB contra lo que sí (tramos de 0,1 s) */
static double basura(uint32_t de, uint32_t a, int nv, bool armonicos)
{
    double st = 0, sb = 0;
    for (uint32_t k = de; k + LARGO <= a; k += LARGO) {
        static double x[LARGO];
        double e = 0, t = 0;
        for (int i = 0; i < LARGO; i++) x[i] = g_s[k + (uint32_t)i][0], e += x[i] * x[i];
        for (int v = 0; v < nv; v++) {
            double c = 0, s = 0, w = 2 * M_PI * tono(v) / 48000;
            for (int i = 0; i < LARGO; i++) c += x[i] * cos(w * i), s += x[i] * sin(w * i);
            t += (c * c + s * s) * 2 / LARGO;
        }
        (void)armonicos;
        st += t, sb += e > t ? e - t : 0;
    }
    return 10 * log10((sb + 1e-3) / (st + 1e-3));
}
static void corre(double seg, int modo, uint64_t ns)
{
    static int v;
    static uint64_t t0;
    uint64_t fin = ahora() + (uint64_t)(seg * 1e9);
    if (!t0) t0 = ahora();
    unsigned vueltas = 0;
    while (ahora() < fin) {
        K->now_ns = ahora() - t0;
        apu_tick(K);
        if (modo == 1) { /* 17 000 por segundo */
            pone(V0 + v, vol(modo == 1 ? 28 * 64 : 0), ns);
            v = (v + 1) % NV;
            gira(55000);
        } else if (modo == 2) { /* cada 33 ms, de golpe, 12 dB arriba o abajo */
            pone(V0, vol(vueltas++ & 1 ? 6 * 64 : 18 * 64), 500);
            uint64_t s = ahora() + 33000000;
            while (ahora() < s) { K->now_ns = ahora() - t0; apu_tick(K); usleep(300); }
        } else {
            usleep(300);
        }
    }
}
static void enciende(int i, uint32_t x)
{
    P(NV1BA0_PIO_SET_CURRENT_VOICE, (uint32_t)(V0 + i));
    P(NV1BA0_PIO_VOICE_LOCK, 1);
    P(NV1BA0_PIO_SET_VOICE_CFG_VBIN, 1 << 5);
    P(NV1BA0_PIO_SET_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30 | NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28 | NV_PAVS_VOICE_CFG_FMT_LOOP);
    P(NV1BA0_PIO_SET_VOICE_TAR_VOLA, x);
    P(NV1BA0_PIO_SET_VOICE_TAR_VOLB, 0xFFFFFFFF);
    P(NV1BA0_PIO_SET_VOICE_TAR_VOLC, 0xFFFFFFFF);
    P(NV1BA0_PIO_SET_VOICE_TAR_PITCH, 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, (uint32_t)i * 12288);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, 0);
    P(NV1BA0_PIO_SET_VOICE_BUF_CBO, 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, LARGO - 1);
    P(NV1BA0_PIO_VOICE_LOCK, 0);
    P(NV1BA0_PIO_SET_ANTECEDENT_VOICE, 0x10000 | 0xFFFF);
    P(NV1BA0_PIO_VOICE_ON, (uint32_t)(V0 + i));
}
static void apaga(int i) { P(NV1BA0_PIO_VOICE_OFF, (uint32_t)(V0 + i)); }

int main(void)
{
    K = calloc(1, sizeof(*K));
    if (!K || !vm_init(&VM)) return 1;
    K->vm = &VM;
    apu_set_output(sale, NULL);
    apu_set_dsp(false);
    apu_set_threaded(true);
    if (!apu_init(K)) return 1;
    for (uint32_t i = 0; i < 128; i++) wr(SGE + i * 8, DATOS + i * 4096);
    for (int v = 0; v < NV; v++) {
        for (int i = 0; i < LARGO; i++) {
            int16_t x = (int16_t)lrint(26000 * sin(2 * M_PI * tono(v) * i / 48000));
            memcpy(VM.ram + DATOS + v * 12288 + i * 2, &x, 2);
        }
    }
    W(NV_PAPU_VPVADDR, VBASE); W(NV_PAPU_VPSGEADDR, SGE); W(NV_PAPU_VPSSLADDR, 0x380000); W(NV_PAPU_FENADDR, 0x200000);
    for (int i = 0; i < 3; i++) W(NV_PAPU_TVL2D + (uint32_t)i * 0xC, 0xFFFF);
    W(NV_PAPU_FETFORCE1, 0);
    W(NV_PAPU_IEN, 0); W(NV_PAPU_SECTL, 0x18); W(NV_PAPU_FECTL, 0);
    for (int i = 0; i < NV; i++) enciende(i, vol(28 * 64));
    corre(0.3, 0, 0);
    uint32_t a = g_n, s0 = g_vp_held_skips;
    corre(1.0, 0, 0);
    double b0 = basura(a, g_n, NV, false);
    a = g_n;
    corre(2.0, 1, 2500);
    double b1 = basura(a, g_n, NV, false);
    printf("20 voces quietas: basura %.0f dB · cambiándoles el volumen: %.0f dB, %u huecos en %.1f s (%u esperas)\n", b0, b1,
           g_vp_held_skips - s0, (g_n - a) / 48000.0, g_vp_held_waits);
    if (b0 > -60 || b1 > -45) { printf("FALLA: chasquidos\n"); fallas++; }
    /* la suma se pasa: cuatro a todo volumen */
    for (int i = 4; i < NV; i++) apaga(i);
    for (int i = 0; i < 4; i++) pone(V0 + i, vol(0), 500);
    corre(0.5, 0, 0);
    a = g_n;
    corre(1.0, 0, 0);
    unsigned tope = 0;
    int pico = 0;
    for (uint32_t i = a; i < g_n; i++) tope += abs(g_s[i][0]) >= 32766, pico = abs(g_s[i][0]) > pico ? abs(g_s[i][0]) : pico;
    double b2 = basura(a, g_n, 4, false);
    printf("cuatro a todo volumen (la suma, 3,2 veces el máximo): basura %.0f dB, %u muestras recortadas, pico %d\n", b2, tope, pico);
    if (b2 > -30 || tope > 4 || pico < 26000) { printf("FALLA: recorta\n"); fallas++; }
    /* cambios de golpe */
    for (int i = 1; i < 4; i++) apaga(i);
    corre(0.5, 2, 0);
    a = g_n;
    corre(1.0, 2, 0);
    double hf = 0, tot = 0;
    for (uint32_t i = a + 4; i < g_n; i++) { /* lo muy agudo, con la cuarta diferencia */
        double d = g_s[i][0] - 4.0 * g_s[i - 1][0] + 6.0 * g_s[i - 2][0] - 4.0 * g_s[i - 3][0] + g_s[i - 4][0];
        hf += d * d, tot += (double)g_s[i][0] * g_s[i][0];
    }
    printf("volumen de golpe cada 33 ms: lo agudo %.0f dB\n", 10 * log10(hf / tot));
    if (10 * log10(hf / tot) > -50) { printf("FALLA: el cambio de volumen suena\n"); fallas++; }
    apu_exit();
    printf(fallas ? "%d fallas\n" : "todo bien\n", fallas);
    return fallas ? 1 : 0;
}
