/*
 * XboxNX — repetir en la PC un cuadro capturado en la Switch (− en el
 * registro: volcado/cuadro_ram.bin y volcado/cuadro.bin) con el dibujo por
 * software, para depurar el dibujo sin la Switch.
 *
 *   replay cuadro_ram.bin cuadro.bin salida.ppm [destino pitch w h] [dibujos]
 *
 * dibujos: parar tras ese número de dibujos (0 = todos). Con LISTA=1 escribe
 * cada dibujo (destino, texturas, modos) a stderr.
 */
#include <stdbool.h>
#include <stdio.h>
#include <time.h>
#ifdef REPLAY_CALLGRIND
#include <valgrind/callgrind.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "nv2a_sw.h"
#include "workers.h"
#include "gpu.h"
#include "hd.h"

#define RAM (64u << 20)
static uint8_t *g_ram;
static uint32_t g_base; /* la base del objeto DMA del método que se está dando */
static uint32_t dma_rec(uint32_t h) { (void)h; return g_base; }

typedef struct { uint32_t m, v, base; } CapRec;

static uint32_t clear_value, clear_h, clear_v, color_off, color_base, surf_pitch;

static uint32_t surf_format;
/* como hw.c: el rectángulo va en puntos de la pantalla; con antialiasing, al doble */
static int cx1(void) { return (int)(clear_h & 0xFFFF) * (surf_format >> 12 & 15 ? 2 : 1); }
static int cx2(void)
{
    int x = (int)((clear_h >> 16) + 1) * (surf_format >> 12 & 15 ? 2 : 1), w = (int)(surf_pitch & 0xFFFF) / 4;
    return w && x > w ? w : x;
}
static int cy1(void) { return (int)(clear_v & 0xFFFF) * ((surf_format >> 12 & 15) == 2 ? 2 : 1); }
static int cy2(void) { return (int)((clear_v >> 16) + 1) * ((surf_format >> 12 & 15) == 2 ? 2 : 1); }
static void color_clear(uint32_t flags)
{
    if (!(flags & 0xF0)) {
        return;
    }
    if ((surf_format & 15) == 3) { /* como hw.c (v0.20.15) */
        uint32_t lw = surf_format >> 16 & 255, lh = surf_format >> 24, c = clear_value;
        uint32_t argb = 0xFF000000u | ((c >> 11 & 31) * 255 / 31) << 16 | ((c >> 5 & 63) * 255 / 63) << 8 | (c & 31) * 255 / 31;
        gpu_clear_color(color_base + color_off, 4u << lw, 1 << lh, 0, 0, 1 << lw, 1 << lh, argb, 0x1Fu | lh << 8);
        return;
    }
    uint32_t mask = (flags & 0x10 ? 0x00FF0000u : 0) | (flags & 0x20 ? 0x0000FF00u : 0) |
                    (flags & 0x40 ? 0x000000FFu : 0) | (flags & 0x80 ? 0xFF000000u : 0);
    uint32_t pitch = surf_pitch & 0xFFFF;
    uint32_t x1 = (uint32_t)cx1(), x2 = (uint32_t)cx2(), y1 = (uint32_t)cy1(), y2 = (uint32_t)cy2();
    for (uint32_t y = y1; y < y2; y++) {
        for (uint32_t x = x1; x < x2 && x * 4 < pitch; x++) {
            uint32_t a = color_base + color_off + y * pitch + x * 4;
            if (a + 4 > RAM) {
                return;
            }
            uint32_t v;
            memcpy(&v, g_ram + a, 4);
            v = (v & ~mask) | (clear_value & mask);
            memcpy(g_ram + a, &v, 4);
        }
    }
}

static void *g_estado;

static uint8_t *g_antes_fin;
static void *g_antes_est;
static CapRec *g_antes_rec;
static size_t g_antes_n;

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "uso: replay cuadro_ram.bin cuadro.bin salida.ppm [destino pitch w h] [dibujos]\n");
        return 1;
    }
    g_ram = malloc(RAM);
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(g_ram, 1, RAM, f) != RAM) {
        fprintf(stderr, "no se pudo leer %s\n", argv[1]);
        return 1;
    }
    fclose(f);
    f = fopen(argv[2], "rb");
    if (!f) {
        fprintf(stderr, "no se pudo leer %s\n", argv[2]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t n = (size_t)sz / sizeof(CapRec);
    CapRec *rec = malloc((size_t)sz + 1);
    if (fread(rec, sizeof(CapRec), n, f) != n) {
        return 1;
    }
    fclose(f);
    uint32_t dst = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) : 0x3374000;
    uint32_t pitch = argc > 5 ? (uint32_t)strtoul(argv[5], NULL, 0) : 2560;
    int w = argc > 6 ? atoi(argv[6]) : 640, h = argc > 7 ? atoi(argv[7]) : 480;
    unsigned stop = argc > 8 ? (unsigned)atoi(argv[8]) : 0;
    bool list = getenv("LISTA") != NULL;
    workers_init();
    sw_init(g_ram, RAM, dma_rec);
    if (getenv("GPU")) { /* 4c: con OpenGL (mesa en la PC) */
        if (!gpu_init(NULL)) {
            fprintf(stderr, "sin GPU: %s\n", gpu_info());
            return 1;
        }
        if (getenv("GPU_MT") && !gpu_thread_start()) { /* etapa 5: la GPU en su hilo */
            fprintf(stderr, "no se pudo poner la GPU en su hilo\n");
        }
        gpu_set_ram(g_ram, RAM);
        gpu_enable(true);
        g_gpu_sin_aire = getenv("SIN_AIRE") != NULL; /* v0.20.75 */
        if (getenv("PANTALLA")) { /* v0.20.49: el ancho de AvSetDisplayMode */
            gpu_display_mode((uint32_t)atoi(getenv("PANTALLA")), false);
        }
        if (getenv("PASO")) { /* la resolución (resauto.h), a 16:9; con RECOMP_VK_PRESENT=0 solo cambia el dibujo */
            gpu_display((unsigned)atoi(getenv("PASO")), true, 1280, 720);
        }
        if (getenv("PRE")) { /* cuadros previos: los shaders guardados se compilan de a uno */
            for (int i = atoi(getenv("PRE")); i > 0; i--) {
                gpu_end_frame();
            }
            gpu_flush_all(); /* con el hilo: esperar a que los compile */
            if (getenv("GPU_MT")) { /* v0.18.91: con el hilo los compila cuando no tiene órdenes (uno cada 250 ms) */
                struct timespec ts = {0, 300000000};
                for (int i = atoi(getenv("PRE")); i > 0; i--) {
                    nanosleep(&ts, NULL);
                }
            }
        }
        if (!getenv("PRESUPUESTO")) { /* un solo cuadro: todos los programas ya, para comparar la imagen */
            gpu_set_link_budget(~0ull);
        }
        sw_set_vs_gpu(!getenv("VS_CPU")); /* VS_CPU=1: los vértices en la CPU, como antes */
        fprintf(stderr, "GPU: %s\n", gpu_info());
    }
    /* lo que suele venir de antes del cuadro: el modo del vertex shader y los
     * objetos DMA (en D3D todos con base 0) */
    g_base = 0;
    sw_method(0x1E94, 2);
    for (uint32_t m = 0x0184; m <= 0x01A0; m += 4) {
        sw_method(m, 1);
    }
    if (getenv("ESTADO")) { /* cuadro_estado.bin: el estado de Kelvin al empezar el cuadro */
        FILE *fe = fopen(getenv("ESTADO"), "rb");
        size_t ss = sw_state_size();
        void *st = malloc(ss);
        if (!fe || !st || fread(st, 1, ss, fe) != ss) {
            fprintf(stderr, "no se pudo leer el estado (¿otra versión?)\n");
            return 1;
        }
        fclose(fe);
        g_estado = st;
    }
    unsigned draws = 0, inf_n = 0, inf_draw[64];
    bool inf_on = false;
    uint32_t tex_fmt[4] = {0}, tex_off[4] = {0}, shader = 0, cctl = 0, prim = 0;
    const bool sin_tramos = getenv("SIN_TRAMOS") != NULL, informes = getenv("INFORMES") != NULL;
    const bool sin_cull = getenv("SIN_CULL") != NULL, cull_inv = getenv("CULL_INV") != NULL;
    /* v0.18.77: REPETIR=n el cuadro n veces (para medir el camino del juego ya
     * con todo compilado: la primera vuelta no cuenta) */
    int reps = getenv("REPETIR") ? atoi(getenv("REPETIR")) : 1;
    /* v0.20.18: ANTES="ram estado cuadro vueltas;...": otras capturas primero, en
     * la misma gráfica (entrar a un nivel viniendo de otro) */
    char *antes = getenv("ANTES") ? strdup(getenv("ANTES")) : NULL;
    if (antes) {
        uint8_t *ram_f = malloc(RAM);
        void *est_f = g_estado;
        CapRec *rec_f = rec;
        size_t n_f = n;
        memcpy(ram_f, g_ram, RAM);
        g_antes_fin = ram_f;
        g_antes_est = est_f;
        g_antes_rec = rec_f;
        g_antes_n = n_f;
    }
    int antes_quedan = 0;
    if (getenv("HD")) { /* v0.20.74: HD="modo título carpeta" (hd.h); con XBOXNX_HD_YA=1, sin esperar 20 cuadros */
        unsigned m = 1, t = 1;
        static char c[400] = "/tmp/hd_replay";
        sscanf(getenv("HD"), "%u%*c%x%*c%399s", &m, &t, c);
        mkdir(c, 0777);
        hd_modo(m);
        hd_juego(t, c);
    }
    for (int rep = 0; rep < (reps > 0 ? reps : 1); rep++) {
        if (getenv("HD") && rep) { /* que el hilo termine las que tiene */
            HdStats q;
            for (int i = 0; i < 600 && (hd_stats(&q), q.en_cola || i < 2); i++) {
                usleep(50000);
            }
            fprintf(stderr, "HD, vuelta %d: %u hechas (%u del paquete), %u guardadas, %.1f ms cada una\n", rep, q.hechas, q.paquete, q.guardadas,
                    q.hechas ? (double)q.ns / 1e6 / q.hechas : 0.0);
        }
    if (antes && !antes_quedan) {
        char a[3][400];
        int v = 1;
        if (sscanf(antes, "%399s %399s %399s %d", a[0], a[1], a[2], &v) == 4) {
            FILE *x = fopen(a[0], "rb");
            if (!x || fread(g_ram, 1, RAM, x) != RAM) return 1;
            fclose(x);
            g_estado = malloc(sw_state_size());
            x = fopen(a[1], "rb");
            if (!x || fread(g_estado, 1, sw_state_size(), x) != sw_state_size()) return 1;
            fclose(x);
            x = fopen(a[2], "rb");
            fseek(x, 0, SEEK_END);
            n = (size_t)ftell(x) / sizeof(CapRec);
            fseek(x, 0, SEEK_SET);
            rec = malloc(n * sizeof(CapRec) + 1);
            if (fread(rec, sizeof(CapRec), n, x) != n) return 1;
            fclose(x);
            antes_quedan = v;
            fprintf(stderr, "== antes: %s, %d vueltas\n", a[2], v);
            antes = strchr(antes, ';');
            antes = antes ? antes + 1 : "";
        } else {
            memcpy(g_ram, g_antes_fin, RAM);
            g_estado = g_antes_est;
            rec = g_antes_rec;
            n = g_antes_n;
            antes = NULL;
            fprintf(stderr, "== la captura\n");
        }
    }
    if (antes_quedan) {
        antes_quedan--;
        rep--;
    }
    if (getenv("ALTERNA")) { /* v0.20.50: "cuadro2 destino2": uno y uno, como el juego con sus dos pantallas */
        static CapRec *r1, *r2;
        static size_t n1, n2;
        static uint32_t d1, d2;
        if (!r2) {
            char a[400];
            if (sscanf(getenv("ALTERNA"), "%399s %x", a, &d2) != 2) return 1;
            FILE *x = fopen(a, "rb");
            fseek(x, 0, SEEK_END);
            n2 = (size_t)ftell(x) / sizeof(CapRec);
            fseek(x, 0, SEEK_SET);
            r2 = malloc(n2 * sizeof(CapRec) + 1);
            if (fread(r2, sizeof(CapRec), n2, x) != n2) return 1;
            fclose(x);
            r1 = rec, n1 = n, d1 = dst;
        }
        bool seg = (reps - 1 - rep) & 1; /* el último, el primero de los dos */
        rec = seg ? r2 : r1, n = seg ? n2 : n1, dst = seg ? d2 : d1;
    }
    struct timespec rt0, rt1;
#ifdef REPLAY_CALLGRIND
    if (rep == reps - 4) { /* medir solo las últimas vueltas (todo ya compilado) */
        CALLGRIND_ZERO_STATS;
    }
#endif
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &rt0);
    if (g_estado && !(getenv("SEGUIDO") && rep)) { /* v0.22.2: cada vuelta empieza con el estado del cuadro (SEGUIDO=1: solo la primera) */
        sw_state_set(g_estado);
    }
    static const bool bulk = true; /* v0.18.92: los tramos de índices y vértices en línea de una vez, como hw.c */
    static uint32_t *bw;
    if (!bw) {
        bw = malloc((n + 1000000) * 4 + 4);
    }
    if (getenv("PAQUETES")) { /* v0.20.50: los paquetes como salen del push buffer (método y cuántas, y sus palabras), igual que pb_run_ */
        static uint32_t *pq;
        static size_t np;
        if (!pq) {
            FILE *fp = fopen(getenv("PAQUETES"), "rb");
            fseek(fp, 0, SEEK_END);
            np = (size_t)ftell(fp) / 4;
            fseek(fp, 0, SEEK_SET);
            pq = malloc(np * 4);
            if (fread(pq, 4, np, fp) != np) return 1;
            fclose(fp);
        }
        g_base = 0;
        for (size_t i = 0; i + 1 < np;) {
            uint32_t m = pq[i] & 0x1FFC, k = pq[i + 1];
            bool non = pq[i] >> 31;
            const uint32_t *w = pq + i + 2;
            i += 2 + k;
            static const uint16_t r[][2] = {{0x0260, 0x0400}, {0x09C0, 0x09CC}, {0x0A20, 0x0C00}, {0x1720, 0x1760}, {0x1E20, 0x1E60}};
            bool plano = false;
            for (int q = 0; q < 5; q++) {
                plano = plano || (m >= r[q][0] && m + 4 * k <= r[q][1]);
            }
            if (non && k > 1 && (m == 0x1800 || m == 0x1818)) {
                m == 0x1800 ? sw_array_elements16(w, k) : sw_inline_words(w, k);
                continue;
            }
            if (!non && plano) {
                sw_method_run(m, w, k);
                continue;
            }
            for (uint32_t j = 0; j < k; j++) {
                uint32_t mm = non ? m : m + 4 * j, v = w[j];
                switch (mm) {
                case 0x0208: surf_format = v; break;
                case 0x1D90: clear_value = v; break;
                case 0x1D98: clear_h = v; break;
                case 0x1D9C: clear_v = v; break;
                case 0x0210: color_off = v; break;
                case 0x020C: surf_pitch = v; break;
                case 0x1D94:
                    if ((v & 0xF0) && (surf_format & 15) != 3) {
                        gpu_clear_color(color_off, surf_pitch & 0xFFFF, cy2(), cx1(), cy1(), cx2(), cy2(), clear_value,
                                        (v & 0x10 ? 4u : 0) | (v & 0x20 ? 2u : 0) | (v & 0x40 ? 1u : 0) | (v & 0x80 ? 8u : 0));
                    }
                    break;
                default: break;
                }
                sw_method(mm, v);
            }
        }
    } else
    for (size_t i = 0; i < n; i++) {
        uint32_t m = rec[i].m, v = rec[i].v;
        g_base = rec[i].base;
        if (bulk && !sin_tramos && (m == 0x1800 || m == 0x1818) && i + 1 < n && rec[i + 1].m == m) {
            size_t j = i;
            unsigned k = 0;
            while (j < n && rec[j].m == m) {
                bw[k++] = rec[j++].v;
            }
            if (m == 0x1800) {
                sw_array_elements16(bw, k);
            } else {
                sw_inline_words(bw, k);
            }
            i = j - 1;
            continue;
        }
        if (bulk && !sin_tramos && ((m >= 0x0260 && m < 0x0300) || (m >= 0x0A20 && m < 0x0C00) || (m >= 0x1720 && m < 0x1760))) {
            /* v0.22.9: los paquetes de estado y constantes, como hw.c */
            unsigned k = 0;
            while (k < 32 && i + k < n && rec[i + k].m == m + 4 * k && (rec[i + k].m >> 8) == (m >> 8)) {
                bw[k] = rec[i + k].v;
                k++;
            }
            sw_method_run(m, bw, k);
            i += k - 1;
            continue;
        }
        switch (m) {
        case 0x0208: surf_format = v; break;
        case 0x0194: color_base = rec[i].base; break;
        case 0x1D90: clear_value = v; break;
        case 0x1D98: clear_h = v; break;
        case 0x1D9C: clear_v = v; break;
        case 0x0210: color_off = v; break;
        case 0x020C: surf_pitch = v; break;
        case 0x1D94:
            if (gpu_enabled() && (v & 0xF0) && (surf_format & 15) != 3) {
                unsigned m4 = (v & 0x10 ? 4u : 0) | (v & 0x20 ? 2u : 0) | (v & 0x40 ? 1u : 0) | (v & 0x80 ? 8u : 0);
                gpu_clear_color(color_base + color_off, surf_pitch & 0xFFFF, cy2(), cx1(), cy1(), cx2(), cy2(), clear_value, m4);
            } else {
                color_clear(v);
            }
            break;
        case 0x1E70: shader = v; break;
        case 0x1E60: cctl = v; break;
        default: break;
        }
        if (m >= 0x1B00 && m < 0x1C00 && ((m - 0x1B00) & 0x3F) == 4) {
            tex_fmt[(m - 0x1B00) / 0x40] = v;
        }
        if (m >= 0x1B00 && m < 0x1C00 && ((m - 0x1B00) & 0x3F) == 0) {
            tex_off[(m - 0x1B00) / 0x40] = v;
        }
        if (m == 0x17FC && v) {
            prim = v;
        }
        if (sin_cull && m == 0x0308) {
            v = 0;
        }
        if (cull_inv && m == 0x03A0) {
            v ^= 1;
        }
        sw_method(m, v);
        if (m == 0x17FC && !v && informes) { /* v0.22.7: cuánto cuenta cada prueba de visibilidad */
            if (inf_on && inf_n < 64) {
                uint32_t *p = (uint32_t *)(void *)(g_ram + 0x3FF0000 + inf_n * 16);
                p[2] = 0xFFFFFFFFu, p[3] = 0x01000000;
                sw_method(0x17CC, 0);
                if (!gpu_query_report(0x3FF0000 + inf_n * 16, 1)) {
                    p[2] = (uint32_t)sw_zpass_result(), p[3] = 0;
                }
                inf_draw[inf_n++] = draws + 1;
            }
            inf_on = false;
        }
        inf_on = inf_on || (m == 0x17CC && v);
        if (m == 0x17FC && !v) {
            draws++;
            if (list) {
                fprintf(stderr, "dibujo %u: prim %u destino %08X modos %X/%X/%X/%X tex", draws, prim,
                        color_base + color_off, shader & 31, (shader >> 5) & 31, (shader >> 10) & 31,
                        (shader >> 15) & 31);
                for (int s = 0; s < 4; s++) {
                    fprintf(stderr, " %02X@%08X", (tex_fmt[s] >> 8) & 0xFF, tex_off[s]);
                }
                const __typeof__(sw_stats()->last) *L = &sw_stats()->last;
                fprintf(stderr, " cctl %X v %u tri %llu px %llu ocultos %u z %u alfa %u pos %.1f %.1f %.1f %.1f\n", cctl, L->nverts,
                        (unsigned long long)L->tris, (unsigned long long)L->pixels, L->culled, L->depth_fail, L->alpha_fail, L->pos[0], L->pos[1],
                        L->pos[2], L->pos[3]);
            }
            if (stop && draws >= stop) {
                break;
            }
        }
    }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &rt1);
    if (reps > 1) {
        fprintf(stderr, "vuelta %d: %.2f ms de CPU del hilo principal\n", rep,
                (rt1.tv_sec - rt0.tv_sec) * 1e3 + (rt1.tv_nsec - rt0.tv_nsec) / 1e6);
        if (getenv("GPU")) { /* con Vulkan: así sabe cuál es la pantalla */
            gpu_flush_surface_async(dst);
        }
        gpu_end_frame();
        sw_frame_end();
    }
    }
    if (inf_n) {
        for (int i = 0; i < 6; i++) {
            gpu_flush_surface(dst), gpu_end_frame();
        }
        for (unsigned i = 0; i < inf_n; i++) {
            const uint32_t *p = (const uint32_t *)(const void *)(g_ram + 0x3FF0000 + i * 16);
            fprintf(stderr, "informe del dibujo %u: %u%s\n", inf_draw[i], p[2], p[3] ? " (pendiente)" : "");
        }
    }
    fprintf(stderr, "visibilidad: %u píxeles pasaron Z\n", (unsigned)sw_zpass_result());
    if (getenv("ASYNC")) { /* el camino de la Switch: al PBO y a la RAM después */
        if (getenv("ZERO")) { /* que lo que sale sea lo leído de la GPU (sin GPU_MT) */
            memset(g_ram + dst, 0, (size_t)pitch * (size_t)h);
        }
        gpu_flush_surface_async(dst);
        gpu_readback_poll();
    }
    gpu_flush_all();
    const SwStats *st = sw_stats();
    fprintf(stderr, "%zu métodos, %u dibujos, %llu triángulos, %llu píxeles, sin destino %u, vs con error %u, ff %u\n", n,
            st->draws, (unsigned long long)st->triangles, (unsigned long long)st->pixels, st->no_target, st->vs_errors,
            st->ff_draws);
    if (getenv("GPU")) {
        const GpuStats *g = gpu_stats();
        fprintf(stderr, "GPU: %u dibujos, %u a la CPU; vs en el GPU %u (%u programas, %u sin compilar, %u sin traducir)\n",
                g->draws, g->fallbacks, g->vs_draws, g->vs_progs, g->vs_bad, st->vs_untranslated);
        fprintf(stderr, "caché de shaders: %u leídos, %u guardados · constantes subidas %u vec4 · con índices %u\n", g->vs_cached, g->vs_saved, g->vs_const_vec, g->indexed);
        if (g->mt) {
            fprintf(stderr, "juntados %u en %u llamadas\n", g->merged, g->merge_calls);
            fprintf(stderr, "hilo GPU: %u dibujos por la cola, %u perdidos, %.1f ms ocupado, juego: %.1f ms copiando, %.1f ms esperando lugar, %u esperas (%.1f ms), cola máx %.1f MB\n",
                    g->mt_draws, g->mt_lost, g->ns_busy / 1e6, g->ns_enq / 1e6, g->ns_qwait / 1e6, g->syncs, g->ns_sync / 1e6,
                    g->q_max / 1048576.0);
        }
        if (getenv("XBOXNX_DBG_C")) {
            unsigned cb = 0, cok = 0;
            gpu_dbg_consts(&cb, &cok);
            fprintf(stderr, "constantes en el hilo: %u iguales, %u distintas\n", cok, cb);
        }
        fprintf(stderr, "a la medida: %u compilados, %u de la SD, %u sin compilar, %llu dibujos\n", g->fsx_built,
                g->fsx_cached, g->fsx_bad, (unsigned long long)g->fsx_draws);
        fprintf(stderr, "compilar programas: %.1f ms (%s) · %u dibujos esperaron · %u guardados de antes, %u por adelantado\n",
                (double)g->ns_link / 1e6, g->sso ? "por etapas" : "enteros", g->vs_deferred, g->vs_known, g->vs_pre);
        { /* v0.18.76: el tiempo del chip por destino (en la PC es mesa, sirve para comparar) */
            char pt[480];
            gpu_end_frame();
            gpu_flush_all();
            gpu_prof_text(pt, sizeof(pt));
            gpu_end_frame();
            gpu_flush_all();
            gpu_prof_text(pt, sizeof(pt));
            fprintf(stderr, "%s\n", pt[0] ? pt : "chip de la GPU: sin marcas de tiempo");
        }
    }
    FILE *o = fopen(argv[3], "wb");
    fprintf(o, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t v;
            memcpy(&v, g_ram + ((dst + (uint32_t)y * pitch + (uint32_t)x * 4) & (RAM - 1)), 4);
            uint8_t px[3] = {(uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
            fwrite(px, 1, 3, o);
        }
    }
    fclose(o);
    return 0;
}
