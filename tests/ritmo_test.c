/* v0.20.67: el sonido con el juego lento. El chip de verdad (con su hilo), una
 * voz con un tono, y la salida de la consola sacando 512 muestras cada 10,7 ms.
 * El "juego" va al 100 %, al 70 %, con parones y poniéndose al día: el tono
 * tiene que salir entero, sin repetir pedacitos. */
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
#include "sound.h"

#define VBASE 0x100000u
#define SGE 0x300000u
#define DATOS 0x400000u
#define LARGO 4800 /* 44 ciclos de 440 Hz */
#define VOZ 100 /* las primeras 64 son las 3D */
static Kernel *K;
static Vm VM;
static int fallas;
static uint64_t ahora(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void W(uint32_t o, uint32_t v) { apu_write(K, o, 4, v); }
static void P(uint32_t m, uint32_t v) { W(0x20000 + m, v); }
static void wr(uint32_t a, uint32_t v) { memcpy(VM.ram + a, &v, 4); }

/* la salida: 6 búferes de 512, como audout */
#define GRABA (48000u * 40u)
static int16_t g_sale[GRABA][2];
static volatile uint32_t g_n;
static volatile bool g_fin;
static void *salida(void *a)
{
    (void)a;
    uint64_t t = ahora();
    while (!g_fin) {
        int16_t b[512][2];
        sound_render_test(&b[0][0], 512);
        if (g_n + 512 <= GRABA) {
            memcpy(g_sale[g_n], b, sizeof(b));
            g_n += 512;
        }
        t += 10666667u;
        uint64_t n = ahora();
        if (t > n) {
            struct timespec ts = {0, (long)(t - n)};
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

static uint32_t g_gs;
static void juego(uint64_t ns)
{
    K->now_ns += ns;
    apu_tick(K);
    uint32_t g = apu_read(K, NV_PAPU_XGSCNT, 4);
    if ((int32_t)(g - g_gs) < 0) {
        printf("FALLA: el contador de muestras fue hacia atrás (%u a %u)\n", g_gs, g);
        fallas++;
    }
    g_gs = g;
}

/* seg de verdad; cada 1 ms el juego avanza vel ms; cada cada_ms se para para_ms y
 * después va al 140 % hasta ponerse al día; a saltos: de a 16,7 ms, como el que
 * termina su cuadro y espera a la pantalla */
static void corre(double seg, double vel, unsigned cada_ms, unsigned para_ms, bool saltos)
{
    uint64_t t0 = ahora(), t = t0, prox = t0 + cada_ms * 1000000ull, debe = 0;
    double junta = 0;
    while (ahora() - t0 < (uint64_t)(seg * 1e9)) {
        usleep(1000);
        uint64_t n = ahora(), d = n - t;
        t = n;
        if (cada_ms && n > prox) {
            usleep(para_ms * 1000);
            n = ahora();
            debe += n - t;
            t = n, prox = n + cada_ms * 1000000ull;
            continue;
        }
        double a = (double)d * vel;
        if (debe) {
            uint64_t m = (uint64_t)((double)d * 0.4);
            m = m < debe ? m : debe;
            a += (double)m, debe -= m;
        }
        junta += a;
        if (!saltos || junta > 16.7e6) {
            juego((uint64_t)junta);
            junta = 0;
        }
    }
}

typedef struct { uint32_t n; SoundStats s; ApuStats a; } Foto;
static Foto foto(void) { Foto f; f.n = g_n; sound_stats(&f.s); f.a = *apu_stats(); return f; }
/* lo que salió desde p: cuánto se aparta del tono (tramos de 256, ajustando fase y volumen) */
static double torcido(uint32_t de, uint32_t a)
{
    unsigned mal = 0, tot = 0;
    for (uint32_t k = de; k + 1024 <= a; k += 1024, tot++) {
        double c = 0, s = 0, e = 0, w = 2 * M_PI * 440 / 48000;
        for (unsigned i = 0; i < 1024; i++) {
            c += g_sale[k + i][0] * cos(w * i), s += g_sale[k + i][0] * sin(w * i), e += (double)g_sale[k + i][0] * g_sale[k + i][0];
        }
        double puro = (c * c + s * s) * 2 / 1024;
        mal += e < 1024 * 1e4 || puro < 0.97 * e;
    }
    return tot ? 100.0 * mal / tot : 100;
}
static void dice(const char *q, Foto a, double max_rep, double max_torc)
{
    Foto b = foto();
    double seg = (b.n - a.n) / 48000.0, rep = (double)(b.s.repetido - a.s.repetido) / 480.0 / seg, tor = torcido(a.n, b.n);
    printf("%s: %.1f s · repetido %.1f%% · saltado %.1f%% · %u empalmes · %.2f%% más despacio · tono torcido en el %.1f%% · por su cuenta %.0f ms, ya hechos %.0f ms\n",
           q, seg, rep, (double)(b.s.saltado - a.s.saltado) / 480.0 / seg, b.s.empalmes - a.s.empalmes,
           (double)(b.s.alargado - a.s.alargado) / 480.0 / seg, tor, (double)(b.a.de_mas - a.a.de_mas) / 1.5,
           (double)(b.a.ya_hechos - a.a.ya_hechos) / 1.5);
    if (rep > max_rep || tor > max_torc) {
        printf("FALLA: %s\n", q);
        fallas++;
    }
}

int main(void)
{
    K = calloc(1, sizeof(*K));
    if (!K || !vm_init(&VM)) return 1;
    K->vm = &VM;
    sound_init();
    sound_ritmo_test();
    apu_set_dsp(false);
    apu_set_threaded(true);
    if (!apu_init(K)) return 1;
    for (int i = 0; i < 64; i++) wr(SGE + (uint32_t)i * 8, DATOS + (uint32_t)i * 4096);
    for (int i = 0; i < LARGO; i++) {
        int16_t v = (int16_t)lrint(20000 * sin(2 * M_PI * 440 * i / 48000));
        memcpy(VM.ram + DATOS + i * 2, &v, 2);
    }
    W(NV_PAPU_VPVADDR, VBASE); W(NV_PAPU_VPSGEADDR, SGE); W(NV_PAPU_VPSSLADDR, 0x380000); W(NV_PAPU_FENADDR, 0x200000);
    for (int i = 0; i < 3; i++) W(NV_PAPU_TVL2D + (uint32_t)i * 0xC, 0xFFFF);
    W(NV_PAPU_FETFORCE1, NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE);
    W(NV_PAPU_IEN, 0); W(NV_PAPU_SECTL, 0x18); W(NV_PAPU_FECTL, 0);
    P(NV1BA0_PIO_SET_CURRENT_VOICE, VOZ);
    P(NV1BA0_PIO_VOICE_LOCK, 1);
    P(NV1BA0_PIO_SET_VOICE_CFG_VBIN, 0x20 | 1 << 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30 | NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28 | NV_PAVS_VOICE_CFG_FMT_LOOP);
    P(NV1BA0_PIO_SET_VOICE_TAR_VOLA, 0);
    P(NV1BA0_PIO_SET_VOICE_TAR_PITCH, 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, 0);
    P(NV1BA0_PIO_SET_VOICE_BUF_CBO, 0);
    P(NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, LARGO - 1);
    P(NV1BA0_PIO_VOICE_LOCK, 0);
    P(NV1BA0_PIO_SET_ANTECEDENT_VOICE, 0x10000 | 0xFFFF);
    P(NV1BA0_PIO_VOICE_ON, VOZ);
    pthread_t h;
    pthread_create(&h, NULL, salida, NULL);
    corre(1, 1, 0, 0, true);
    Foto f = foto(); corre(3, 1, 0, 0, true); dice("al 100 %", f, 0.1, 1);
    f = foto(); corre(4, 0.7, 0, 0, false); dice("al 70 %", f, 0.1, 1);
    f = foto(); corre(4, 0.5, 0, 0, true); dice("al 50 %, a saltos", f, 0.1, 1);
    f = foto(); corre(5, 1, 700, 120, true); dice("parones de 120 ms y se pone al día", f, 0.1, 1);
    f = foto(); corre(3, 1, 0, 0, true); dice("otra vez al 100 %", f, 0.1, 1);
    sound_set_propio(false);
    corre(0.5, 0.7, 0, 0, false);
    f = foto(); corre(3, 0.7, 0, 0, false); dice("al 70 % como antes", f, 100, 100);
    sound_set_propio(true);
    corre(0.5, 0.7, 0, 0, false);
    uint64_t c0 = apu_stats()->frames;
    usleep(500000); /* detenido: el chip también */
    uint64_t c1 = apu_stats()->frames;
    usleep(300000);
    uint64_t c2 = apu_stats()->frames;
    int mas = 0;
    for (uint32_t i = g_n - 2400; i < g_n; i++) mas = abs(g_sale[i][0]) > mas ? abs(g_sale[i][0]) : mas;
    printf("detenido: %.0f ms más de sonido y se calla (lo más fuerte, %d)\n", (double)(c1 - c0) / 1.5, mas);
    if (c1 - c0 > 450 || c2 != c1 || mas > 200) fallas++;
    corre(0.5, 1, 0, 0, false);
    f = foto(); corre(1, 1, 0, 0, false); dice("y vuelve", f, 0.1, 2);
    apu_calla(); /* se suelta la RAM: ni un cuadro más */
    c1 = apu_stats()->frames;
    corre(0.2, 1, 0, 0, false);
    if (apu_stats()->frames != c1) { printf("FALLA: siguió después de apu_calla\n"); fallas++; }
    g_fin = true;
    pthread_join(h, NULL);
    apu_exit();
    printf(fallas ? "%d fallas\n" : "todo bien\n", fallas);
    return fallas ? 1 : 0;
}
