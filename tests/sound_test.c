/* v0.18.76: el sonido estirado cuando el juego va lento (sound.c, en la PC).
 * Un tono de 440 Hz entregado a la mitad de la velocidad debe salir sin
 * huecos y en su tono; si el juego se para, se apaga sin cortar. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "sound.h"
#include "apu/apu.h"
#include "apu/vp/resample.h"
#include "estira.h"

/* lo único del APU que usa sound.c */
void apu_set_output(void (*fn)(void *, const int16_t *, unsigned), void *ctx)
{
    (void)fn;
    (void)ctx;
}

void apu_set_ritmo(ApuRitmoFn fn) { (void)fn; } /* v0.20.67: lo prueba ritmo_test */

static int fails;
#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            fprintf(stderr, "FALLA %s:%d: %s\n", __FILE__, __LINE__, #c);        \
            fails++;                                                             \
        }                                                                        \
    } while (0)

static double v_f;
static long v_n;
static long voz(void *ctx, float **out)
{
    static float b[32][2];
    (void)ctx;
    for (int i = 0; i < 32; i++, v_n++) {
        b[i][0] = b[i][1] = (float)sin(2 * M_PI * v_f * (double)v_n);
    }
    *out = &b[0][0];
    return 32;
}

static double ph;
static void push_tone(unsigned n, double hz)
{
    int16_t b[512][2];
    for (unsigned i = 0; i < n; i++) {
        int16_t v = (int16_t)lrint(12000.0 * sin(ph));
        b[i][0] = b[i][1] = v;
        ph += 2 * M_PI * hz / 48000.0;
    }
    sound_push_test(&b[0][0], n);
}

/* rms de cada tramo de 256 y cruces por cero (para el tono) */
static void analyze(const int16_t *o, unsigned frames, double *min_rms, double *hz)
{
    *min_rms = 1e9;
    unsigned zc = 0;
    for (unsigned k = 0; k + 256 <= frames; k += 256) {
        double e = 0;
        for (unsigned i = 0; i < 256; i++) {
            e += (double)o[2 * (k + i)] * o[2 * (k + i)];
        }
        e = sqrt(e / 256);
        if (e < *min_rms) {
            *min_rms = e;
        }
    }
    for (unsigned i = 1; i < frames; i++) {
        zc += (o[2 * (i - 1)] < 0) != (o[2 * i] < 0);
    }
    *hz = zc / 2.0 / (frames / 48000.0);
}

int main(void)
{
    sound_init();
    enum { HOPS = 600 };
    int16_t *out = calloc(HOPS * 256 * 2, sizeof(int16_t));
    double mr, hz;
    /* 1. a toda velocidad: igual que entra */
    for (int i = 0; i < 16; i++) {
        push_tone(256, 440);
    }
    for (int h = 0; h < HOPS; h++) {
        push_tone(256, 440);
        sound_render_test(out + 2 * 256 * h, 256);
    }
    analyze(out + 2 * 256 * 100, 256 * (HOPS - 100), &mr, &hz);
    printf("a toda velocidad: rms mínimo %.0f, %.1f Hz\n", mr, hz);
    CHECK(mr > 7000 && fabs(hz - 440) < 8);
    /* 2. a la mitad: un tramo del juego por cada dos de salida */
    for (int h = 0; h < HOPS; h++) {
        if (h % 2 == 0) {
            push_tone(256, 440);
        }
        sound_render_test(out + 2 * 256 * h, 256);
    }
    analyze(out + 2 * 256 * 150, 256 * (HOPS - 150), &mr, &hz);
    printf("a la mitad: rms mínimo %.0f (antes 0: silencio la mitad del tiempo), %.1f Hz\n", mr, hz);
    CHECK(mr > 4000 && fabs(hz - 440) < 15);
    /* 3. a un tercio, con tramos que llegan de a montones */
    for (int h = 0; h < HOPS; h++) {
        if (h % 6 == 0) {
            push_tone(512, 440);
        }
        sound_render_test(out + 2 * 256 * h, 256);
    }
    analyze(out + 2 * 256 * 150, 256 * (HOPS - 150), &mr, &hz);
    printf("a un tercio: rms mínimo %.0f, %.1f Hz\n", mr, hz);
    CHECK(mr > 3000 && fabs(hz - 440) < 20);
    /* 4. el juego se para: sale lo que quedaba, se apaga (250 ms en total) y queda en silencio */
    for (int h = 0; h < 60; h++) {
        sound_render_test(out + 2 * 256 * h, 256);
    }
    double tail = 0;
    for (unsigned i = 48 * 256; i < 60 * 256; i++) {
        tail = fmax(tail, fabs((double)out[2 * i]));
    }
    printf("parado: lo más fuerte después de 250 ms %.0f\n", tail);
    CHECK(tail < 200);
    /* 5. y vuelve sin chasquido grande */
    for (int i = 0; i < 12; i++) {
        push_tone(256, 440);
    }
    for (int h = 0; h < 40; h++) {
        push_tone(256, 440);
        sound_render_test(out + 2 * 256 * h, 256);
    }
    int jump = 0;
    for (unsigned i = 1; i < 40 * 256; i++) {
        int d = abs(out[2 * i] - out[2 * (i - 1)]);
        jump = d > jump ? d : jump;
    }
    analyze(out + 2 * 256 * 10, 256 * 30, &mr, &hz);
    printf("vuelve: salto máximo entre muestras %d, rms %.0f, %.1f Hz\n", jump, mr, hz);
    CHECK(jump < 2500 && mr > 5000); /* un tramo de transición más bajo */
    /* 6. v0.20.29: a toda velocidad sale lo mismo que entra, muestra por muestra,
     * aunque llegue de a montones (un cuadro del juego cada vez) */
    static int16_t ruido[48000][2], sale[60000][2];
    srand(9);
    for (int i = 0; i < 48000; i++) {
        ruido[i][0] = (int16_t)(rand() % 40000 - 20000), ruido[i][1] = (int16_t)(rand() % 40000 - 20000);
    }
    Estira *e = malloc(sizeof(*e));
    estira_nuevo(e);
    unsigned in = 0, ns = 0, des = 0; /* des: desde dónde va a la velocidad justa (v0.20.50: al empezar se acomoda) */
    for (int h = 0; in < 48000 - 1600; h++) {
        CHECK(estira_cabe(e) >= 1600);
        unsigned toca = (unsigned)(h + 1) * 256 / 1600 * 1600 + 1600, n = toca > in ? 1600 : 0;
        memcpy(estira_donde(e), ruido[in], n * 4u);
        estira_puso(e, n), in += n;
        estira_saca(e, sale[ns]);
        ns += e->espera || e->gan < 1 ? 0 : 256;
        des = e->vel != 1 || e->fr != 0 ? ns : des;
    }
    des += 256;
    unsigned mal = 0, d = 0;
    while (d < 47000 && memcmp(ruido[d], sale[des], 64)) {
        d++;
    }
    for (unsigned i = des; i < ns; i++) {
        mal += memcmp(ruido[d + i - des], sale[i], 4) != 0;
    }
    printf("a toda velocidad, %u muestras, tal cual desde la %u: %u cambiadas, %llu empalmes\n", ns, des, mal, (unsigned long long)e->empalmes);
    CHECK(ns > 40000 && des < 24000 && !mal && !e->empalmes);
    /* 6b. v0.20.50: el juego al 98 % (en montones de un cuadro): se toca un poco más
     * despacio, sin empalmes, sin saltos y con el tono casi igual; al 100 % otra vez,
     * vuelve a salir tal cual */
    for (int caso = 0; caso < 3; caso++) {
        double va = caso == 0 ? 0.98 : caso == 1 ? 0.93 : 1.015, ha = 0;
        estira_nuevo(e);
        unsigned pone = 0, sale_n = 0, emp0 = 0;
        static int16_t so[48000 * 12][2];
        for (int h = 0; h < 48000 * 12 / 256; h++) {
            ha += 256 * (h < 48000 * 8 / 256 ? va : 1.0);
            while (pone + 800 <= ha + 1600) {
                int16_t *w = estira_donde(e);
                if (estira_cabe(e) < 800) {
                    break;
                }
                w = estira_donde(e);
                for (unsigned i = 0; i < 800; i++) {
                    w[2 * i] = w[2 * i + 1] = (int16_t)lrint(9000 * sin(2 * M_PI * 300 * (pone + i) / 48000.0));
                }
                estira_puso(e, 800), pone += 800;
            }
            estira_saca(e, so[sale_n]);
            sale_n += 256;
            if (h == 48000 / 256) {
                emp0 = (unsigned)e->empalmes;
            }
        }
        double curva = 0;
        unsigned cruces = 0;
        for (unsigned i = 48000; i < 48000 * 7; i++) {
            double c = fabs(so[i + 1][0] - 2.0 * so[i][0] + so[i - 1][0]);
            curva = c > curva ? c : curva;
            cruces += so[i - 1][0] < 0 && so[i][0] >= 0;
        }
        printf("juego al %.1f %%: %u empalmes, tono %.1f Hz (de 300), lo más brusco %.0f, al final a %.4f\n", va * 100, (unsigned)e->empalmes - emp0,
               cruces / 6.0, curva, (double)e->vel);
        CHECK(fabs(cruces / 6.0 - 300) < 12 && curva < 60 && e->vel == 1 && e->fr == 0);
        CHECK(caso == 1 || (unsigned)e->empalmes == emp0);
    }
    { /* 6c. v0.20.51: los atrasos de verdad vienen en tandas (varios cuadros seguidos
       * de 17 a 39 ms, como en Burnout Revenge): un minuto, y pocos empalmes */
        srand(5);
        estira_nuevo(e);
        double t = 0, prox = 0, virt = 0;
        unsigned tanda = 0;
        uint64_t hecho = 0;
        int16_t o[2 * EST_TRAMO];
        while (t < 60000) {
            if (!tanda && rand() % 1000 < 6) {
                tanda = 8;
            }
            const double dura = tanda ? 16.67 + 22.0 * rand() / RAND_MAX : 16.67 + 3.0 * rand() / RAND_MAX - 1.5;
            tanda -= tanda > 0;
            virt += 16.67;
            for (int i = 1; i <= 3; i++) {
                for (; prox <= t + dura * i / 3; prox += EST_TRAMO / 48.0) {
                    estira_saca(e, o);
                }
                const unsigned n = (unsigned)((uint64_t)((virt - 16.67 + 16.67 * i / 3) * 48.0) - hecho);
                CHECK(estira_cabe(e) >= n);
                int16_t *w = estira_donde(e);
                for (unsigned q = 0; q < n; q++) {
                    w[2 * q] = w[2 * q + 1] = (int16_t)(9000 * sin((double)(hecho + q) * 2 * M_PI * 147 / 48000) + 4000 * sin((double)(hecho + q) * 2 * M_PI * 311 / 48000));
                }
                estira_puso(e, n), hecho += n;
            }
            t += dura;
        }
        printf("con atrasos en tandas, al %.1f %%: %.0f empalmes por minuto\n", 100 * (double)hecho / 48 / t, (double)e->empalmes);
        CHECK(e->empalmes < 110 && !e->forzados); /* hasta la 0.20.50, 200 */
    }
    /* 7. una voz de 22 kHz pasada a 48: el tono queda, y su espejo casi no */
    for (int hz = 1000; hz <= 7000; hz += 2000) {
        v_f = hz / 22050.0, v_n = 0;
        int er;
        SRC_STATE *sr = src_callback_new(voz, SRC_SINC_FASTEST, 2, &er, NULL);
        static float o[48032][2];
        for (int k = 0; k < 48000;) {
            k += (int)src_callback_read(sr, 48000 / 22050.0, 32, o[k]);
        }
        double re = 0, im = 0, tot = 0;
        for (int i = 960; i < 47040; i++) {
            double w = 2 * M_PI * hz * i / 48000;
            re += o[i][0] * cos(w), im += o[i][0] * sin(w), tot += o[i][0] * o[i][0];
        }
        double p = 2 * (re * re + im * im) / 46080;
        printf("voz de 22 kHz, %d Hz: nivel %.2f dB, basura %.0f dB\n", hz, 10 * log10(p / 23040), 10 * log10(fabs(tot - p) / tot + 1e-9));
        CHECK(fabs(10 * log10(p / 23040)) < 0.3 && fabs(tot - p) / tot < 1e-3);
        free(sr);
    }
    printf("%s\n", sound_info());
    puts(fails ? "FALLÓ" : "todo bien");
    return fails != 0;
}
