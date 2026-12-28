/* v0.21.0 — los vertex programs en la GPU (vsh_spv.c + gpu_vk.c) contra el
 * emulador de la CPU: programas al azar, dibujados primero con los vértices de
 * la CPU (el pipeline se está compilando) y después con el shader. Ver
 * vk_direct_test.c para cómo compilarla; además source/vsh_spv.c y source/vsh. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_vk.h"
#include "vsh_spv.h"
#include "vsh_xform.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define W 640
#define H 480
#define RAM (64u << 20)
#define FA 0x02000000u
#define N 64 /* vértices por dibujo: cada uno un punto de 4x4 */
static uint8_t *ram;
static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

static void F(uint32_t *t, int w, int sh, int n, uint32_t v) { t[w] = (t[w] & ~(((1u << n) - 1u) << sh)) | (v & ((1u << n) - 1u)) << sh; }

/* una instrucción al azar: escribe r0..r11 y a veces oD0/oD1/oFog/oT */
static void rnd_ins(uint32_t *t, int first)
{
    for (int k = 0; k < 4; k++) t[k] = rnd();
    t[0] = 0;
    F(t, 3, 0, 1, 0);
    F(t, 1, 21, 4, rnd() % 14); /* MAC (13: ARL) */
    F(t, 1, 25, 3, rnd() % 3 ? 0 : rnd() % 8);
    F(t, 1, 13, 8, rnd() % 190);
    F(t, 1, 9, 4, rnd() % 6);
    F(t, 2, 26, 2, 1 + rnd() % 3); F(t, 2, 11, 2, 1 + rnd() % 3); F(t, 3, 28, 2, 1 + rnd() % 3);
    F(t, 2, 28, 4, rnd() % 13); F(t, 2, 13, 4, rnd() % 13);
    F(t, 3, 1, 1, !first && rnd() % 4 == 0); /* c[A0 + n] */
    F(t, 3, 20, 4, rnd() % 12);
    F(t, 3, 11, 1, 1);
    static const uint8_t outs[] = {3, 3, 4, 5, 9, 10, 11, 12};
    F(t, 3, 3, 8, outs[rnd() % 8]);
    if (rnd() % 2) F(t, 3, 12, 4, 0);
}

/* MOV out, (tipo, registro) y fin si final */
static void mov(uint32_t *t, int out, int type, int reg, int final)
{
    memset(t, 0, 16);
    F(t, 1, 21, 4, 1);
    F(t, 1, 0, 8, 0x1B);
    F(t, 2, 26, 2, (uint32_t)type);
    F(t, 2, 28, 4, (uint32_t)reg);
    F(t, 1, 9, 4, (uint32_t)reg);
    F(t, 2, 11, 2, 1); F(t, 3, 28, 2, 1);
    F(t, 3, 11, 1, 1); F(t, 3, 3, 8, (uint32_t)out); F(t, 3, 12, 4, 15);
    F(t, 3, 0, 1, (uint32_t)final);
}

/* oD0 = r[reg] * c[190] + c[191] (dos instrucciones; r11 de paso) */
static void show(uint32_t *t, int reg)
{
    mov(t, 0, 1, reg, 0); /* MUL r11, r[reg], c[190] */
    F(t, 1, 21, 4, 2);
    F(t, 3, 12, 4, 0);
    F(t, 2, 11, 2, 3); F(t, 2, 17, 8, 0x1B); F(t, 1, 13, 8, 190);
    F(t, 3, 20, 4, 11); F(t, 3, 24, 4, 15);
    mov(t + 4, 3, 1, 11, 0); /* ADD oD0, r11, c[191] */
    F(t + 4, 1, 21, 4, 3);
    F(t + 4, 3, 28, 2, 3); F(t + 4, 2, 2, 8, 0x1B); F(t + 4, 1, 13, 8, 191);
}

static float g_c[192 * 4], g_in[N * 64];
static int cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

/* cuántos colores distintos da el programa con esa escala (la mediana a 0.25) */
static int score(const uint32_t *w, unsigned n)
{
    Nv2aVshProgram p = {0};
    if (nv2a_vsh_parse_program(&p, w, n) != NV2AVPR_SUCCESS) return -1;
    static float tv[N][GPU_VERT_FLOATS], m[N];
    for (int pass = 0; pass < 2; pass++) {
        for (int q = 0; q < 4 && !pass; q++) g_c[190 * 4 + q] = 1, g_c[191 * 4 + q] = 0;
        for (int i = 0; i < N; i++) vsh_xform(&p, g_c, (const float (*)[4])(const void *)(g_in + i * 64), tv[i]);
        for (int q = 0; q < 4 && !pass; q++) {
            for (int i = 0; i < N; i++) m[i] = isfinite(tv[i][4 + q]) ? fabsf(tv[i][4 + q]) : 1e30f;
            qsort(m, N, 4, cmpf);
            g_c[190 * 4 + q] = m[N / 2] > 1e-20f && m[N / 2] < 1e20f ? 0.25f / m[N / 2] : 1;
            g_c[191 * 4 + q] = 0.5f;
        }
    }
    nv2a_vsh_program_destroy(&p);
    for (int i = 0; i < N; i++) m[i] = roundf(255 * fminf(fmaxf(tv[i][4], 0), 1)) + 256 * roundf(255 * fminf(fmaxf(tv[i][5], 0), 1));
    qsort(m, N, 4, cmpf);
    int k = 1;
    for (int i = 1; i < N; i++) k += m[i] != m[i - 1];
    return k;
}

static uint64_t key_of(const uint32_t *w, unsigned n)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < n * 4; i++) h = (h ^ w[i]) * 1099511628211ull;
    return h | 1;
}
static void hex(char *o, const uint32_t *w, unsigned n) { for (unsigned i = 0; i < n * 4; i++) o += sprintf(o, "%08x", w[i]); }

static void shot(GpuDraw *d, uint32_t *out)
{
    CHECK(gvk_clear_color(FA, W * 4, H, 0, 0, W, H, 0x00204060u, 0xF));
    CHECK(gvk_draw(d));
    gvk_flush_surface(FA);
    gvk_end_frame();
    memcpy(out, ram + FA, W * H * 4);
}

int main(int argc, char **argv)
{
    static GpuStats st;
    static float consts[192 * 4], in[N * 64], pk[N * 64];
    static uint32_t a[W * H], b[W * H];
    int cuantos = argc > 1 ? atoi(argv[1]) : 60, pts = 0, raros = 0, malos = 0, utiles = 0;
    ram = calloc(1, RAM);
    setenv("XBOXNX_VK_PROGRAMAS", "/tmp/vk_programas.bin", 1);
    if (argc < 3) remove("/tmp/vk_programas.bin");
    CHECK(gvk_init(&st));
    if (fails) return 1;
    if (argc > 2) { CHECK(st.vs_known > 0); printf("guardados: %u\n", st.vs_known); }
    gvk_set_ram(ram, RAM);
    for (int i = 0; i < 3; i++) { /* la pantalla */
        gvk_clear_color(FA, W * 4, H, 0, 0, W, H, 0, 0xF);
        gvk_flush_surface_async(FA);
        gvk_end_frame();
    }
    for (int k = 0; k < cuantos; k++) {
        static uint32_t w[320 * 4]; /* v0.20.51: los de la función fija pasan de 136 */
        static char txt[320 * 32 + 1];
        Nv2aVshProgram prog = {0};
        unsigned n;
        for (int i = 0; i < N * 64; i++) g_in[i] = (float)(rnd() % 2001) / 1000.0f - 0.7f;
        for (int i = 0; i < N; i++) {
            float *p = g_in + i * 64;
            p[0] = (float)(20 + (i % 16) * 30), p[1] = (float)(20 + (i / 16) * 40), p[2] = 100, p[3] = 1;
        }
        for (;;) { /* hasta que salga uno válido y que se traduzca */
            unsigned body = 1 + rnd() % (k % 20 == 19 ? 300 : k % 10 == 9 ? 120 : 24);
            for (unsigned i = 0; i < body; i++) rnd_ins(w + i * 4, i == 0);
            n = body;
            /* casi todos muestran un registro, a escala; el resto, lo que haya quedado en oD0 */
            for (int i = 0; i < 192 * 4; i++) g_c[i] = (float)(rnd() % 4001) / 1000.0f - 2.0f;
            if (k % 4) {
                int best = 0, bs = -1;
                for (int r = 0; r < 12; r++) {
                    show(w + 4 * n, r);
                    mov(w + 4 * (n + 2), 0, 2, 0, 1);
                    int sc = score(w, n + 3);
                    if (sc > bs) bs = sc, best = r;
                }
                if (bs < N / 2) continue;
                show(w + 4 * n, best);
                mov(w + 4 * (n + 2), 0, 2, 0, 1);
                score(w, n + 3); /* deja la escala en g_c */
                n += 2;
            }
            mov(w + 4 * n++, 0, 2, 0, 1);
            if (nv2a_vsh_parse_program(&prog, w, n) != NV2AVPR_SUCCESS) continue;
            size_t l; uint16_t m; unsigned c;
            uint32_t *s = vsh_spv(&prog, &l, &m, &c);
            if (s) {
                if (getenv("SPV_DIR")) {
                    char p[200];
                    snprintf(p, sizeof p, "%s/%d.spv", getenv("SPV_DIR"), k);
                    FILE *f = fopen(p, "wb");
                    fwrite(s, 1, l, f);
                    fclose(f);
                }
                free(s);
                break;
            }
            nv2a_vsh_program_destroy(&prog);
        }
        uint64_t key = key_of(w, n);
        hex(txt, w, n);
        if (argc < 3) CHECK(gvk_vs_state(key) == 0);
        CHECK(gvk_vs_prepare(key, txt));
        CHECK(gvk_vs_state(key) == 1);
        memcpy(consts, g_c, sizeof consts);
        memcpy(in, g_in, sizeof in);
        size_t l; uint16_t mask; unsigned nc;
        free(vsh_spv(&prog, &l, &mask, &nc));
        GpuDraw d;
        memset(&d, 0, sizeof d);
        d.prim = 1, d.nverts = N, d.color_pa = FA, d.pitch = W * 4, d.fmt = 8, d.w = W, d.h = H, d.zmax = 16777215.0f;
        d.x1 = W, d.y1 = H, d.cmask = 0xFFFFFFFFu, d.cctl = 1, d.fcw0 = 4, d.fcw1 = 0x1400, d.psize = 4;
        d.spec = k % 3 != 0, d.spec_a1 = k % 3 == 1;
        if (k % 5 == 2) d.fcw0 = 5; /* oD1 */
        if (k % 5 == 3) d.fcw0 = 0x13040003u, d.fog = true, d.fog_mode = 0x2601, d.fog_p[0] = 1.5f, d.fog_p[1] = 0.3f, d.fog_color = 0xFFFFFFFFu;
        d.vs_mask = mask, d.vs_consts = consts, d.vs_key = key;
        if (k % 2) {
            d.vs_in = in;
        } else {
            float *o = pk;
            for (int i = 0; i < N; i++)
                for (int r = 0; r < 16; r++)
                    if (mask >> r & 1) memcpy(o, in + i * 64 + r * 4, 16), o += 4;
            d.vs_pk = pk, d.vs_pk_n = N;
            static uint32_t idx[N];
            for (int i = 0; i < N; i++) idx[i] = (uint32_t)(N - 1 - i);
            if (k % 4) d.vs_idx = idx, d.vs_nidx = N;
        }
        /* la de la CPU, con su propio dibujo */
        static float tv[N * GPU_VERT_FLOATS];
        for (int i = 0; i < N; i++) vsh_xform(&prog, consts, (const float (*)[4])(const void *)(in + i * 64), tv + i * GPU_VERT_FLOATS);
        GpuDraw c = d;
        c.vs_in = c.vs_pk = NULL, c.vs_idx = NULL, c.verts = tv;
        shot(&c, a);
        unsigned g0 = st.vs_draws, w0 = st.vs_wait;
        shot(&d, b);
        for (int t = 0; st.vs_draws == g0 && t < 400; t++) {
            CHECK(st.vs_wait > w0);
            if (memcmp(a, b, sizeof a)) { printf("espera distinta en %d\n", k); fails++; break; }
            usleep(10000);
            shot(&d, b);
        }
        CHECK(st.vs_draws > g0);
        for (int i = 0; i < N; i++) {
            const float *o = tv + i * GPU_VERT_FLOATS;
            uint32_t at = (uint32_t)o[1] * W + (uint32_t)o[0], x = a[at], y = b[at];
            int df = 0;
            for (int q = 0; q < 32; q += 8) {
                int e = abs((int)(x >> q & 255) - (int)(y >> q & 255));
                if (e > df) df = e;
            }
            bool nan = false;
            for (int q = 4; q < 29; q++) nan |= !isfinite(o[q]) || fabsf(o[q]) > 1e6f;
            pts++;
            utiles += (x & 0xFFFFFF) != 0x204060 && x != a[(uint32_t)tv[1] * W + (uint32_t)tv[0]];
            if (df > 1) {
                if (nan) raros++;
                else { malos++; if (malos < 12) printf("prog %d punto %d: CPU %08X GPU %08X (oD0 %g %g %g %g)\n", k, i, x, y, o[4], o[5], o[6], o[7]); }
            }
        }
        /* v0.20.27: muchos modelos en un cuadro sin su pipeline: los que pasan
         * del tope se dejan (y ninguno después de que está) */
        if (k == 0 && argc < 3) {
            unsigned q0 = st.vs_skip, w1 = st.vs_wait, g1 = st.vs_draws;
            CHECK(q0 == 0);
            setenv("RECOMP_VKR_PJ_MS", "300", 1); /* como en la consola */
            for (int v = 0; v < 6 && st.vs_skip == q0; v++) {
                d.blend = true, d.sfac = 0x302 + (unsigned)v % 3, d.dfac = 1 - (unsigned)v / 3, d.beq = 0x8006; /* otro pipeline */
                gvk_clear_color(FA, W * 4, H, 0, 0, W, H, 0, 0xF);
                for (int t = 0; t < 3000 && st.vs_skip < q0 + 3; t++) CHECK(gvk_draw(&d));
                gvk_flush_surface_async(FA);
                gvk_end_frame();
            }
            printf("tope por cuadro: %u en la CPU, %u dejados, %u en la GPU\n", st.vs_wait - w1 - (st.vs_skip - q0), st.vs_skip - q0, st.vs_draws - g1);
            CHECK(st.vs_skip >= q0 + 3 && st.vs_wait - w1 > st.vs_skip - q0);
            usleep(1200000);
            unsetenv("RECOMP_VKR_PJ_MS");
            unsigned q1 = st.vs_skip, g2 = st.vs_draws;
            for (int t = 0; t < 20; t++) CHECK(gvk_draw(&d));
            CHECK(st.vs_skip == q1 && st.vs_draws == g2 + 20);
        }
        nv2a_vsh_program_destroy(&prog);
    }
    /* v0.20.37: el programa de D3D para vértices ya en pantalla, con rhw = 0
     * (los menús de Mortal Kombat: Shaolin Monks): r1.w = 1/v0.w, r2 = r1·c0,
     * oPos = r2 + c1. Y con rhw de verdad: la pantalla, igual. */
    if (argc < 3) {
        static const uint32_t pant[] = {
            0, 0x0020001B, 0x0836106C, 0x2F100FF8, 0, 0x0420061B, 0x083613FC, 0x5011F818,
            0, 0x0240081B, 0x1436186C, 0x2F20F824, 0, 0x0060201B, 0x2436106C, 0x3070F801};
        Nv2aVshProgram prog = {0};
        char txt[sizeof(pant) * 2 + 1];
        CHECK(nv2a_vsh_parse_program(&prog, pant, 4) == NV2AVPR_SUCCESS);
        hex(txt, pant, 4);
        size_t l; uint16_t mask; unsigned nc;
        free(vsh_spv(&prog, &l, &mask, &nc));
        static const float rhw[4] = {0, -0.0f, 1, 0.25f};
        memset(consts, 0, sizeof consts);
        consts[0] = consts[1] = consts[2] = consts[3] = 1;
        for (int q = 0; q < 4; q++) {
            memset(in, 0, sizeof in);
            for (int i = 0; i < 3; i++) {
                float *v = in + i * 64;
                v[0] = i == 1 ? 1300 : 0, v[1] = i == 2 ? 1000 : 0, v[2] = 100, v[3] = rhw[q];
                v[12] = v[13] = v[14] = v[15] = 1; /* v3: blanco */
            }
            GpuDraw d;
            memset(&d, 0, sizeof d);
            d.prim = 5, d.nverts = 3, d.color_pa = FA, d.pitch = W * 4, d.fmt = 8, d.w = W, d.h = H, d.zmax = 16777215.0f;
            d.x1 = W, d.y1 = H, d.cmask = 0xFFFFFFFFu, d.cctl = 1, d.fcw0 = 4, d.fcw1 = 0x1400, d.psize = 4;
            d.vs_mask = mask, d.vs_consts = consts, d.vs_key = key_of(pant, 4), d.vs_in = in;
            CHECK(gvk_vs_prepare(d.vs_key, txt));
            unsigned g0 = st.vs_draws;
            for (int t = 0; t < 400 && st.vs_draws == g0; t++) {
                usleep(10000);
                shot(&d, b);
            }
            CHECK(st.vs_draws > g0);
            CHECK((b[5 * W + 5] & 0xFFFFFF) == 0xFFFFFF && (b[240 * W + 320] & 0xFFFFFF) == 0xFFFFFF);
        }
        nv2a_vsh_program_destroy(&prog);
        printf("vértices ya en pantalla con rhw = 0: salen\n");
        /* v0.20.47: uno que copia la posición tal cual, con w = 0 (Black dibuja
         * todos sus menús así): la gráfica del Xbox lo toma como 1. */
        static const uint32_t copia[] = {0, 0x0020001B, 0x0836106C, 0x2070F800, 0, 0x0020061B, 0x0836106C, 0x2070F819};
        Nv2aVshProgram pc = {0};
        CHECK(nv2a_vsh_parse_program(&pc, copia, 2) == NV2AVPR_SUCCESS);
        hex(txt, copia, 2);
        free(vsh_spv(&pc, &l, &mask, &nc));
        static const float w0[3] = {0, -0.0f, 1};
        for (int q = 0; q < 3; q++) {
            memset(in, 0, sizeof in);
            for (int i = 0; i < 3; i++) {
                float *v = in + i * 64;
                v[0] = i == 1 ? 1300 : 0, v[1] = i == 2 ? 1000 : 0, v[2] = 100, v[3] = w0[q];
                v[12] = v[13] = v[14] = v[15] = 1;
            }
            GpuDraw d;
            memset(&d, 0, sizeof d);
            d.prim = 5, d.nverts = 3, d.color_pa = FA, d.pitch = W * 4, d.fmt = 8, d.w = W, d.h = H, d.zmax = 16777215.0f;
            d.x1 = W, d.y1 = H, d.cmask = 0xFFFFFFFFu, d.cctl = 1, d.fcw0 = 4, d.fcw1 = 0x1400, d.psize = 4;
            d.vs_mask = mask, d.vs_consts = consts, d.vs_key = key_of(copia, 2), d.vs_in = in;
            CHECK(gvk_vs_prepare(d.vs_key, txt));
            unsigned g0 = st.vs_draws;
            memset(b, 0, W * H * 4);
            for (int t = 0; t < 400 && st.vs_draws == g0; t++) {
                usleep(10000);
                shot(&d, b);
            }
            CHECK(st.vs_draws > g0);
            CHECK((b[5 * W + 5] & 0xFFFFFF) == 0xFFFFFF && (b[240 * W + 320] & 0xFFFFFF) == 0xFFFFFF);
            CHECK((b[0] & 0xFFFFFF) == 0xFFFFFF && (b[200 * W] & 0xFFFFFF) == 0xFFFFFF); /* x = 0 e y = 0 siguen en 0 */
        }
        nv2a_vsh_program_destroy(&pc);
        printf("la posición copiada con w = 0: sale\n");
    }
    printf("%d programas, %d puntos: %d distintos, %d con NaN/infinito distintos; %u dibujos en la GPU, %u mientras compilaba\n",
           cuantos, pts, malos, raros, st.vs_draws, st.vs_wait);
    printf("puntos con un color propio: %d\n", utiles);
    CHECK(malos <= pts / 200 && utiles > pts / 4);
    printf(fails ? "%d fallas\n" : "todo bien\n", fails);
    return fails != 0;
}
