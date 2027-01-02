/* v0.21.0 — de punta a punta con Vulkan: métodos del NV2A (nv2a_sw.c), la cola,
 * el hilo de la GPU y vkr. La misma malla con los vértices en la CPU y en la
 * GPU tiene que dar la misma imagen; dice también cuánto trabajó cada hilo. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gpu.h"
#include "nv2a_sw.h"
#include "vk/vkr.h"
#define W 640
#define H 480
#define RAM (64u << 20)
#define FA 0x02000000u
#define VB 0x01000000u
#define GX 60
#define GY 60
static uint8_t *ram;
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)
static uint32_t dma(uint32_t h) { (void)h; return 0; }
static uint32_t fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void F(uint32_t *t, int w, int sh, int n, uint32_t v) { t[w] = (t[w] & ~(((1u << n) - 1u) << sh)) | (v & ((1u << n) - 1u)) << sh; }
/* op: 2 MUL (a, b) o 3 ADD (a, c); a: v[in] o r0; b/c: c[con]. A r0 y/o a la salida out */
static void ins(uint32_t *t, int op, int vin, int con, int out, int fin)
{
    memset(t, 0, 16);
    F(t, 1, 21, 4, (uint32_t)op); F(t, 1, 0, 8, 0x1B); F(t, 1, 13, 8, (uint32_t)con);
    F(t, 2, 26, 2, vin >= 0 ? 2 : 1); F(t, 1, 9, 4, vin >= 0 ? (uint32_t)vin : 0);
    F(t, 2, 11, 2, op == 2 ? 3 : 1); F(t, 2, 17, 8, 0x1B);
    F(t, 3, 28, 2, op == 3 ? 3 : 1); F(t, 2, 2, 8, 0x1B);
    if (out < 0) F(t, 3, 24, 4, 15);
    else F(t, 3, 11, 1, 1), F(t, 3, 3, 8, (uint32_t)out), F(t, 3, 12, 4, 15);
    F(t, 3, 0, 1, (uint32_t)fin);
}
static uint64_t cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }

/* v0.22.4: un rectángulo que muestra la textura lineal de 32 bits de tex_pa (0: blanco) */
static int g_rw;     /* el ancho de la textura, si no es el de la pantalla */
static bool g_ram16; /* en la RAM hay R5G6B5 */
static void tex_decode(const void *ctx, int face, uint32_t *out)
{
    uint32_t pa;
    (void)face;
    memcpy(&pa, ctx, 4);
    if (g_ram16) {
        for (int i = 0; i < g_rw * H; i++) {
            uint32_t c = ((const uint16_t *)(const void *)(ram + pa))[i];
            out[i] = 0xFF000000u | (c >> 11) * 255 / 31 << 16 | (c >> 5 & 63) * 255 / 63 << 8 | (c & 31) * 255 / 31;
        }
        return;
    }
    memcpy(out, ram + pa, W * H * 4);
}
static uint32_t g_borde;
static float g_w, g_clip;
static int g_corre;
static unsigned g_fmt;  /* el formato de la textura, si no es A8R8G8B8 */
static bool g_escribe; /* con zeta: escribe la profundidad */
static unsigned g_b8;  /* la superficie es de 8 o 16 bits (GpuDraw.b8) */
static int g_dw;       /* el ancho del destino, si no es el de la pantalla */
static float g_esc = 1; /* la coordenada de la textura, por cuánto */
static void quad(uint32_t dst, uint32_t tex_pa, int x0, int y0, int x1, int y1, uint32_t zeta, bool query)
{
    static float v[4 * GPU_VERT_FLOATS];
    GpuDraw d;
    memset(&d, 0, sizeof d), memset(v, 0, sizeof v);
    const int X[4] = {x0, x1, x1, x0}, Y[4] = {y0, y0, y1, y1};
    for (int i = 0; i < 4; i++) {
        float *o = v + i * GPU_VERT_FLOATS;
        o[0] = (float)X[i], o[1] = (float)Y[i], o[2] = 8000000.0f, o[3] = 1;
        o[4] = o[5] = o[6] = o[7] = 1;
        o[12] = (float)(X[i] + g_corre) * g_esc, o[13] = (float)Y[i], o[15] = 1;
    }
    d.prim = 8, d.nverts = 4, d.verts = v, d.color_pa = dst, d.pitch = W * 4, d.fmt = 8, d.w = W, d.h = H, d.x1 = W, d.y1 = H;
    d.zmax = 16777215.0f, d.cmask = 0x01010101, d.cctl = 1;
    if (zeta) d.zeta_pa = zeta, d.zpitch = W * 4, d.zfmt = 2, d.dtest = true, d.dfunc = 0x203;
    d.c_icw[0] = tex_pa ? 0x08200000 : 0x04200000, d.a_icw[0] = tex_pa ? 0x18300000 : 0x14300000;
    d.c_ocw[0] = d.a_ocw[0] = 0xC0, d.fcw0 = 0x0C, d.fcw1 = 0x1C00;
    d.query = query;
    if (g_escribe) d.dmask = true;
    if (g_dw) d.w = d.x1 = g_dw, d.pitch = (uint32_t)g_dw * 4;
    if (g_b8) d.b8 = g_b8, d.fmt = 5, d.cmask &= 0xFFFFFF;
    d.epoch = g_gpu_epoch;
    if (g_w > 0) {
        d.wbuf = true, d.clip_min = g_clip, d.dmask = true;
        for (int i = 0; i < 4; i++) v[i * GPU_VERT_FLOATS + 3] = g_w;
    }
    if (tex_pa) {
        GpuTex *t = &d.tex[0];
        t->on = t->linear = true, t->mode = 1, t->addr = tex_pa, t->fmt = g_fmt ? g_fmt : 0x12, t->w = (uint32_t)(g_rw ? g_rw : W), t->h = H, t->au = t->av = 3;
        t->data = ram + tex_pa, t->bytes = W * H * 4, t->decode = tex_decode, memcpy(t->ctx, &tex_pa, 4);
        if (g_borde) t->au = t->av = 4, t->border = g_borde;
    }
    CHECK(gpu_draw(&d));
}
static bool g_cambia;
static uint64_t cuadro(int reps, uint32_t *out)
{
    gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
    uint64_t t0 = cpu_ns();
    for (int r = 0; r < reps; r++) {
        for (int i = 0; i < 8; i++) { /* una constante distinta por dibujo */
            sw_method(0x1EA4, (uint32_t)i);
            static const float c[8][4] = {{1, 1, 1, 1}, {0, 0, 0, 0}, {0.5f, 0.5f, 0.5f, 1}, {0.25f, 0.25f, 0.25f, 0}};
            for (int q = 0; q < 4; q++) sw_method(0x0B80 + (uint32_t)q * 4, fb(c[i][q] + (i == 1 && q == 0 ? (float)r * 0.25f : 0)));
        }
        sw_method(0x17FC, 5);
        for (int y = 0; y < GY; y++) for (int x = 0; x < GX; x++) {
            unsigned a = (unsigned)(y * (GX + 1) + x), b = a + 1, c = a + GX + 1, d = c + 1;
            sw_method(0x1800, a | b << 16), sw_method(0x1800, c | b << 16), sw_method(0x1800, d | c << 16);
        }
        sw_method(0x17FC, 0);
        for (int i = 0; g_cambia && i < (GX + 1) * (GY + 1); i++) ((float *)(void *)(ram + VB))[i * 8 + 4] += (r & 1) ? -0.1f : 0.1f;
    }
    t0 = cpu_ns() - t0;
    gpu_flush_surface(FA);
    gpu_end_frame();
    sw_frame_end();
    memcpy(out, ram + FA, W * H * 4);
    return t0;
}

/* v0.20.48: la pantalla de 16 bits (Max Payne, y muchos). La dibuja la gráfica,
 * y a la RAM va de 16 bits: antes iba como de 32 y tapaba el doble, los vértices
 * del juego incluidos. */
static void pantalla16(void)
{
    for (unsigned f = 0; f < 2; f++) { /* R5G6B5 y X1R5G5B5 */
        const uint32_t a = 0x02400000u + f * 0x200000u, n = W * H * 2;
        uint16_t *p = (uint16_t *)(void *)(ram + a);
        memset(p, 0xA5, 2 * n);
        gpu_display_mode(0, true);
        const uint16_t fondo = f ? 0x8000 | 4 << 10 | 8 << 5 | 24 : 4 << 11 | 16 << 5 | 24;
        g_b8 = 3 + f;
        for (int k = 0; k < 5; k++) {
            CHECK(gpu_clear_color(a, W * 4, H, 0, 0, W, H, 0xFF2040C0u, 0xFu | g_b8 << 5));
            quad(a, 0, 100 + k, 100, 200, 200, 0, false);
            gpu_flush_surface_async(a), gpu_end_frame();
        }
        gpu_flush_surface(a);
        gpu_flush_all();
        CHECK(p[0] == fondo && p[W * H - 1] == fondo && p[150 * W + 150] == 0xFFFF && p[150 * W + 200] == fondo);
        unsigned mal = 0;
        for (uint32_t i = W * H; i < 2 * W * H; i++) mal += p[i] != 0xA5A5;
        CHECK(!mal); /* lo que está después, igual */
        g_b8 = 0;
        /* y por los métodos del NV2A: sin pasar por el procesador */
        static uint32_t b[W * H];
        const uint32_t px0 = p[150 * W + 150];
        sw_method(0x210, a), sw_method(0x208, f ? 0x121 : 0x123), sw_method(0x20C, W * 2 | W * 2 << 16);
        const unsigned long long d0 = gpu_stats()->draws;
        cuadro(1, b);
        gpu_flush_surface(a);
        gpu_flush_all();
        CHECK(gpu_stats()->draws > d0);
        unsigned otros = 0;
        mal = 0;
        for (uint32_t i = 0; i < W * H; i++) otros += p[i] != fondo && p[i] != px0;
        for (uint32_t i = W * H; i < 2 * W * H; i++) mal += p[i] != 0xA5A5;
        printf("pantalla de 16 bits (%s): %u puntos de la malla, %u tapados después\n", f ? "555" : "565", otros, mal);
        CHECK(otros > 10000 && !mal);
        sw_method(0x210, FA), sw_method(0x208, 0x128), sw_method(0x20C, W * 4 | W * 4 << 16);
    }
    gpu_display_mode(0, true);
    for (int k = 0; k < 3; k++) gpu_flush_surface_async(FA), gpu_end_frame();
}

/* v0.20.61: superficies con antialiasing (Max Payne): los vértices, los recortes y
 * el tamaño van en píxeles, y la memoria tiene 2x1 o 2x2 muestras por píxel. Con la
 * GPU (los vértices en la CPU y en su programa) y por software. */
static void suavizado(void)
{
    enum { X0 = 10, X1 = 100, Y0 = 20, Y1 = 90, CX = 30, CY = 40 };
    const uint32_t V = 0x00380000u;
    float *v = (float *)(void *)(ram + V);
    uint32_t *pant = (uint32_t *)(void *)(ram + FA);
    unsigned mal = 0, casos = 0;
    for (int i = 0; i < 4; i++, v += 8) {
        v[0] = i & 1 ? X1 : X0, v[1] = i & 2 ? Y1 : Y0, v[2] = 1000, v[3] = 1, v[4] = v[5] = v[6] = v[7] = 1;
    }
    sw_method(0x1720, V), sw_method(0x172C, V + 16);
    for (unsigned aa = 0; aa < 3; aa++) for (unsigned modo = 0; modo < 3; modo++) for (unsigned corta = 0; corta < 2; corta++) {
        const int fx = aa ? 2 : 1, fy = aa == 2 ? 2 : 1, x0 = (corta ? CX : X0) * fx, y0 = (corta ? CY : Y0) * fy;
        sw_method(0x208, 0x128 | aa << 12), sw_method(0x200, (uint32_t)(W / fx) << 16), sw_method(0x204, (uint32_t)(H / fy) << 16);
        sw_method(0x2B4, 0), sw_method(0x2C0, (uint32_t)(W / fx - 1) << 16 | (corta ? CX : 0)), sw_method(0x2E0, (uint32_t)(H / fy - 1) << 16 | (corta ? CY : 0));
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
        gpu_flush_surface(FA);
        sw_set_vs_gpu(modo == 1);
        if (modo == 2) gpu_enable(false);
        sw_method(0x17FC, 6);
        sw_method(0x1800, 0 | 1 << 16), sw_method(0x1800, 2 | 3 << 16);
        sw_method(0x17FC, 0);
        if (modo == 2) gpu_enable(true), gpu_invalidate(FA, W * H * 4);
        else gpu_flush_surface(FA);
        gpu_end_frame(), sw_frame_end();
        unsigned m = 0;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            const bool es = (pant[y * W + x] & 0xFFFFFF) != 0x203040;
            m += es != (x >= x0 && x < X1 * fx && y >= y0 && y < Y1 * fy);
        }
        if (m) printf("  antialiasing %u, modo %u, recorte %u: %u puntos mal\n", aa, modo, corta, m);
        mal += m != 0, casos++;
    }
    sw_set_vs_gpu(true);
    sw_method(0x1720, VB), sw_method(0x172C, VB + 16);
    sw_method(0x208, 0x128), sw_method(0x200, W << 16), sw_method(0x204, H << 16);
    sw_method(0x2C0, (W - 1) << 16), sw_method(0x2E0, (H - 1) << 16);
    printf("superficies con antialiasing: %u casos, %u mal\n", casos, mal);
    CHECK(!mal);
}

/* v0.20.57: el juego suelta una textura cuando el push buffer ya pasó sus dibujos,
 * y ahí pone otra cosa; el hilo de la GPU, atrasado, todavía no la leyó. */
static void suelta_textura(void)
{
    const uint32_t D = 0x03000000u, T = 0x03200000u;
    unsigned mal[2] = {0, 0};
    for (int k = 0; k < 24; k++) {
        const bool espera = k & 1;
        const uint32_t t = T + (uint32_t)(k >> 1) * 0x10000u; /* una nueva cada vez: sin caché */
        for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + t))[i] = 0xFF00FF00u - (uint32_t)k;
        gpu_clear_color(D, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        for (int i = 0; i < 400; i++) quad(D, 0, i % 600, 0, i % 600 + 9, 20, 0, false); /* trabajo de antes */
        quad(D, t, 0, 100, W, H, 0, false);
        if (espera) gpu_ram_lee(t & ~0xFFFu, W * H * 4);
        gpu_ram_suelta(t, W * H * 4);
        for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + t))[i] = 0xFFFF0000u; /* lo que pone después */
        gpu_flush_surface_async(D), gpu_end_frame();
        gpu_flush_surface(D);
        gpu_flush_all();
        const uint32_t v = ((uint32_t *)(void *)(ram + D))[300 * W + 300] & 0xFFFFFF;
        mal[espera] += k > 5 && v != 0x00FF00u - (uint32_t)k;
    }
    printf("textura soltada con dibujos en la cola: sin esperar %u mal de 9, esperando %u (%u esperas)\n", mal[0], mal[1], gpu_ram_esperas());
    CHECK(!mal[1] && gpu_ram_esperas() > 0);
}

/* v0.20.48: con antialiasing, el juego dibuja en una superficie del doble de
 * ancho y la reduce a la pantalla (Max Payne). La pantalla sigue siendo de su
 * medida, sale entera, y al juego siguiente no le queda nada. */
static void doble_ancho(void)
{
    const uint32_t A = 0x02800000u, F[2] = {0x02B00000u, 0x02D00000u};
    static uint32_t b[W * H];
    gpu_display_mode(W, true);
    /* antes, sin antialiasing: la misma memoria fue pantalla */
    for (int k = 0; k < 3; k++) {
        gpu_clear_color(A, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        quad(A, 0, 0, 0, 10, 10, 0, false);
        gpu_flush_surface_async(A), gpu_end_frame();
    }
    int mal = 0;
    for (int k = 0; k < 12; k++) {
        const uint32_t f = F[k & 1];
        gpu_clear_color(A, 2 * W * 4, H, 0, 0, 2 * W, H, 0xFF103050u, 0xF);
        g_dw = 2 * W;
        quad(A, 0, 1000, 100, 1200, 300, 0, false); /* en la mitad derecha */
        g_dw = 0;
        g_rw = 2 * W, g_esc = 0;
        gpu_clear_color(f, W * 4, H, 0, 0, W, H, 0xFFFF0000u, 0xF);
        g_esc = 2;
        /* el alto no se escala: solo se mira en x */
        quad(f, A, 0, 0, W, H, 0, false);
        g_esc = 1, g_rw = 0;
        gpu_flush_surface_async(f);
        gpu_flush_surface(f);
        gpu_end_frame();
        gpu_flush_all();
        memcpy(b, ram + f, sizeof b);
        if (k >= 4) { /* ya se sabe cuáles son las pantallas */
            mal += (b[100 * W + 100] & 0xFFFFFF) != 0x103050;
            mal += (b[100 * W + 550] & 0xFFFFFF) != 0xFFFFFF; /* 1100 / 2 */
            mal += (b[100 * W + 630] & 0xFFFFFF) != 0x103050;
            mal += gpu_stats()->main_w != W || gpu_stats()->main_h != H;
        }
    }
    printf("antialiasing (del doble de ancho): %d mal, la pantalla de %ux%u\n", mal, gpu_stats()->main_w, gpu_stats()->main_h);
    CHECK(!mal);
    /* y uno que muestra la ancha misma: se ve esa */
    gpu_display_mode(W, true);
    for (int k = 0; k < 8; k++) {
        gpu_clear_color(A, 2 * W * 4, H, 0, 0, 2 * W, H, 0xFF103050u, 0xF);
        gpu_flush_surface_async(A), gpu_end_frame();
    }
    gpu_flush_all();
    CHECK(gpu_stats()->main_w == 2 * W);
    gpu_reset(); /* otro juego */
    gpu_display_mode(W, false);
    for (int k = 0; k < 3; k++) {
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u + (uint32_t)k, 0xF);
        gpu_flush_surface_async(FA), gpu_end_frame();
    }
    gpu_flush_all();
    CHECK(gpu_stats()->main_w == W && gpu_stats()->main_h == H);
    gpu_display_mode(0, true);
    for (int k = 0; k < 3; k++) gpu_flush_surface_async(FA), gpu_end_frame();
}

/* v0.20.26: los modelos que no cambian quedan convertidos de un cuadro al otro.
 * El juego cambia un vértice cualquiera cada tanto: a los 4 cuadros, a más tardar,
 * tiene que verse. Y muchos modelos, más de los que caben (XBOXNX_FIJOS=2 y
 * RECOMP_VKR_VC_KB=1024): la suma de los cuadros tiene que ser la de XBOXNX_FIJOS=0. */
static void fijos(void)
{
    static uint32_t ref[W * H], b[W * H];
    float *v = (float *)(void *)(ram + VB);
    const unsigned nv = (GX + 1) * (GY + 1);
    unsigned p0, c0, h0 = sw_fijos(&p0, &c0), mal = 0, tarde = 0, desde = 0;
    srand(5);
    for (int f = 0; f < 60; f++, desde++) {
        if (f % 7 == 6) {
            v[(unsigned)rand() % nv * 8 + 4 + (unsigned)rand() % 3] = (float)(rand() % 100) / 100;
            desde = 0;
            sw_set_vs_gpu(false), cuadro(1, ref);
        } else if (!f) {
            sw_set_vs_gpu(false), cuadro(1, ref);
        }
        sw_set_vs_gpu(true), cuadro(1, b);
        unsigned d = 0;
        for (int i = 0; i < W * H; i++) for (int s = 0; s < 32; s += 8) d += abs((int)(ref[i] >> s & 255) - (int)(b[i] >> s & 255)) > 1;
        if (d) desde >= 4 ? mal++ : tarde++;
    }
    unsigned p1, c1, h1 = sw_fijos(&p1, &c1);
    printf("modelos que no cambian: %u veces sin convertir de 60, %u guardados, %u cambiados; cuadros con lo viejo %u, mal %u\n", h1 - h0, p1 - p0, c1 - c0, tarde, mal);
    CHECK(!mal && (getenv("XBOXNX_FIJOS") || h1 - h0 >= 40));
    /* muchos: 48 modelos en lugares distintos, un grupo al azar por cuadro; algunos cambian */
    uint64_t suma = 7;
    float *m = (float *)(void *)(ram + 0x00400000u);
    for (unsigned i = 0; i < 48u * 1024 * 8; i++) m[i] = (i & 7) < 2 ? (float)(rand() % 600) : (i & 7) == 2 ? 1000.0f : (i & 7) == 3 ? 1.0f : (float)(rand() % 100) / 100;
    for (int f = 0; f < 90; f++) {
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
        if (f % 3 == 0) { /* uno entero: así las muestras lo ven */
            unsigned q = (unsigned)rand() % 48;
            for (unsigned i = 0; i < 1024; i++) m[(q * 1024 + i) * 8 + 5] = (float)(rand() % 100) / 100;
        }
        unsigned grupo = (unsigned)(f / 12) * 7 % 48;
        for (unsigned j = 0; j < 14; j++) {
            unsigned q = j < 10 ? (grupo + j) % 48 : (unsigned)rand() % 48;
            sw_method(0x1720, 0x00400000u + q * 32768), sw_method(0x172C, 0x00400000u + q * 32768 + 16);
            sw_method(0x17FC, 5);
            for (unsigned i = 0; i + 5 < 1024; i += 6) sw_method(0x1800, i | (i + 1) << 16), sw_method(0x1800, (i + 2) | (i + 3) << 16), sw_method(0x1800, (i + 4) | (i + 5) << 16);
            sw_method(0x17FC, 0);
        }
        gpu_flush_surface(FA);
        gpu_end_frame(), sw_frame_end();
        for (int i = 0; i < W * H; i++) suma = (suma ^ ((uint32_t *)(void *)(ram + FA))[i]) * 0x100000001B3ull;
    }
    sw_method(0x1720, VB), sw_method(0x172C, VB + 16);
    unsigned p2, c2, h2 = sw_fijos(&p2, &c2);
    printf("48 modelos: %u veces sin convertir de 1260, %u guardados, %u cambiados; suma %016llX\n", h2 - h1, p2 - p1, c2 - c1, (unsigned long long)suma);
    /* v0.20.59: una partida larga: 20000 modelos chicos en total, 200 por vez. Cuando
     * la cola se llenaba (8191) no se guardaba ninguno más hasta cerrar el juego. */
    if (!getenv("XBOXNX_FIJOS")) {
        static uint32_t con[W * H];
        unsigned mal2 = 0, malos = 0;
        sw_method(0x1720, 0x00400000u), sw_method(0x172C, 0x00400000u + 16);
        for (unsigned g = 0; g < 100; g++) {
            unsigned pa, ca, ha = 0;
            for (int f = 0; f < 5; f++) {
                if (f == 3) ha = sw_fijos(&pa, &ca);
                gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
                for (unsigned j = 0; j < 200; j++) {
                    unsigned v0 = (g % 40 * 200 + j) * 6;
                    if (!f && !j) for (unsigned i = 0; i < 1200; i++) for (int k = 4; k < 7; k++) m[(v0 + i) * 8 + (unsigned)k] = (float)(rand() % 100) / 100;
                    sw_method(0x17FC, 5);
                    for (unsigned i = 0; i < 6; i += 2) sw_method(0x1800, (v0 + i) | (v0 + i + 1) << 16);
                    sw_method(0x17FC, 0);
                }
                gpu_flush_surface(FA);
                gpu_end_frame(), sw_frame_end();
                if (f == 1) memcpy(con, ram + FA, sizeof con); /* recién convertidos */
                if (f == 4) malos += memcmp(con, ram + FA, sizeof con) != 0;
            }
            unsigned pb, cb, hb = sw_fijos(&pb, &cb);
            mal2 += hb - ha < 380;
        }
        sw_method(0x1720, VB), sw_method(0x172C, VB + 16);
        printf("20000 modelos en una partida: %u grupos sin guardar de 100, %u cuadros distintos\n", mal2, malos);
        CHECK(!mal2 && !malos);
    }
}

/* v0.20.14: relieve y reflejos: etapas que leen a otra. Los mismos métodos
 * dibujados por Vulkan y por el software (que sigue a xemu aparte). */
#define TN 0x03B00000u /* 16x16 A8R8G8B8 con swizzle: vectores */
#define TS 0x03B01000u /* 16x16 G8B8 con signo */
#define TC 0x03B02000u /* cubo de 16x16 */
#define T2 0x03B08000u /* 16x16, un dibujo */
#define T3 0x03B09000u /* v0.20.15: con volumen, 8x8x8 A8R8G8B8 */
#define TD 0x03B0A000u /* 16x16x8 DXT1 */
static void relieve(const unsigned modo[4], const uint32_t tex[4], const uint32_t fmt[4], const uint32_t filt[4], uint32_t mapa, uint32_t entra, int ver)
{
    uint32_t prog = 0;
    for (int s = 0; s < 4; s++) {
        uint32_t b = 0x1B00 + (uint32_t)s * 0x40;
        prog |= modo[s] << (5 * s);
        sw_method(b, tex[s]), sw_method(b + 4, fmt[s]), sw_method(b + 8, 0x00010101);
        sw_method(b + 0xC, tex[s] ? 1u << 30 : 0), sw_method(b + 0x14, filt[s]);
        static const float m[6] = {0.25f, 0.125f, -0.125f, 0.375f, 0.75f, 0.25f};
        for (int i = 0; i < 6; i++) sw_method(b + 0x28 + (uint32_t)i * 4, fb(m[i]));
    }
    sw_method(0x1E70, prog), sw_method(0x1E74, mapa), sw_method(0x1E78, entra);
    sw_method(0x0AC0, (uint32_t)(8 + ver) << 24 | 0x200000), sw_method(0x0260, (uint32_t)(0x18 + ver) << 24 | 0x300000);
    sw_method(0x1E40, 0xC0), sw_method(0x0AA0, 0xC0), sw_method(0x288, 0x0C), sw_method(0x28C, 0x1C00);
    sw_method(0x17FC, 8);
    static const float X[4] = {40, 600, 600, 40}, Y[4] = {40, 40, 440, 440};
    for (int i = 0; i < 4; i++) {
        float u = X[i] > 100, v = Y[i] > 100;
        const float T[4][4] = {{u, v, 0.05f + 0.9f * v, 1}, {1, 0.2f, 0.1f * v, 0.3f + u}, {0.1f, 1, 0.2f * u, -0.4f + v}, {0.2f * v, 0.1f, 1, 0.8f}};
        for (int t = 0; t < 4; t++) for (int c = 0; c < 4; c++) sw_method(0x1A00 + (uint32_t)(9 + t) * 16 + (uint32_t)c * 4, fb(T[t][c]));
        sw_method(0x1518, fb(X[i])), sw_method(0x151C, fb(Y[i])), sw_method(0x1520, fb(1000)), sw_method(0x1524, fb(1));
    }
    sw_method(0x17FC, 0);
}
static void relieves(void)
{
    static uint32_t v[W * H], c[W * H];
    uint32_t p[20], *n = (uint32_t *)(void *)(ram + TN), *d = (uint32_t *)(void *)(ram + T2), *q = (uint32_t *)(void *)(ram + TC);
    uint16_t *g = (uint16_t *)(void *)(ram + TS);
    for (unsigned i = 0; i < 256; i++) {
        n[i] = 0xFF000000u | (90 + i * 37 % 77) << 16 | (90 + i * 59 % 77) << 8 | (170 + i % 80);
        d[i] = 0xFF000000u | (i * 7 & 255) << 16 | (i * 29 & 255) << 8 | (i * 53 & 255);
        g[i] = (uint16_t)(((i * 5 & 63) - 32) << 8 | (((i * 11 & 63) - 32) & 255));
    }
    for (unsigned f = 0; f < 6; f++) for (unsigned i = 0; i < 256; i++)
        q[f * 256 + i] = 0xFF000000u | ((f + 1) & 1 ? 200u : 40u) << 16 | ((f + 1) & 2 ? 200u : 40u) << 8 | ((f + 1) & 4 ? 200u : 40u);
    for (unsigned i = 0; i < 512; i++) ((uint32_t *)(void *)(ram + T3))[i] = 0xFF000000u | (i * 73 & 255) << 16 | (i * 151 & 255) << 8 | (i * 199 & 255);
    for (unsigned i = 0; i < 128; i++) {
        uint32_t *b = (uint32_t *)(void *)(ram + TD + i * 8);
        b[0] = (i * 40503u & 0x7FFF) << 16 | 0x8000 | (i * 9973u & 0x7FFF), b[1] = i * 2654435761u;
    }
    static const float ojo[3] = {0.3f, -0.2f, 0.9f};
    for (uint32_t i = 0; i < 3; i++) sw_method(0x181C + i * 4, fb(ojo[i]));
    /* oPos = v0, oTn = v(9 + n) */
    for (int i = 0; i < 5; i++) ins(p + i * 4, 3, i ? 8 + i : 0, 1, i ? 8 + i : 0, i == 4);
    static const uint32_t st[][2] = {{0x30C, 0}, {0x35C, 0}, {0x304, 0}, {0x300, 0}, {0x210, FA}, {0x1E60, 1}, {0x1E94, 2}};
    for (unsigned i = 0; i < sizeof st / sizeof st[0]; i++) sw_method(st[i][0], st[i][1]);
    for (uint32_t a = 0; a < 16; a++) sw_method(0x1760 + a * 4, 2);
    sw_method(0x1E9C, 0);
    for (int i = 0; i < 20; i++) sw_method(0x0B00 + (uint32_t)(i & 3) * 4, p[i]);
    sw_method(0x1EA0, 0), sw_method(0x1EA4, 1);
    for (uint32_t i = 0; i < 4; i++) sw_method(0x0B80 + i * 4, 0);
#define F2 (0x04410629u)            /* 16x16, un nivel, A8R8G8B8, DMA A */
#define FC2 (F2 | 4)
#define FG ((F2 & ~0xFF00u) | 0x2800)
#define F3 (0x33310639u)            /* 3D */
#define FDX (0x34410C39u)            /* 3D, DXT1 */
#define PT 0x01012000u               /* sin filtro */
    static const struct { const char *que; unsigned m[4]; uint32_t t[4], f[4]; uint32_t signo, mapa, entra; int ver; } C[] = {
        {"reflejo con brillo (DOT_RFLCT_SPEC)", {1, 0x11, 0x11, 0x0C}, {TN, 0, 0, TC}, {F2, F2, F2, FC2}, 0, 0x111, 0, 3},
        {"cubo por vector (DOT_STR_CUBE)", {1, 0x11, 0x11, 0x0E}, {TN, 0, 0, TC}, {F2, F2, F2, FC2}, 0, 0x222, 0, 3},
        {"cubo por vector, sin signo", {1, 0x11, 0x11, 0x0E}, {TN, 0, 0, TC}, {F2, F2, F2, FC2}, 0, 0, 0, 3},
        {"reflejo difuso (DOT_RFLCT_DIFF)", {1, 0x11, 0x0B, 0x0C}, {TN, 0, TC, TC}, {F2, F2, FC2, FC2}, 0, 0x111, 0, 2},
        {"textura por producto punto (DOT_ST)", {1, 0x11, 9, 0}, {TN, 0, T2, 0}, {F2, F2, F2, F2}, 0, 0x11, 0, 2},
        {"desplazamiento (BUMPENVMAP)", {1, 6, 0, 0}, {TN, T2, 0, 0}, {F2, F2, F2, F2}, 0, 0, 0, 1},
        {"desplazamiento con signo (G8B8)", {1, 6, 0, 0}, {TS, T2, 0, 0}, {FG, F2, F2, F2}, 0xC0000000u, 0, 0, 1},
        {"desplazamiento con luz (BUMPENVMAP_LUM)", {1, 1, 7, 0}, {T2, TN, T2, 0}, {F2, F2, F2, F2}, 0, 0, 1u << 16, 2},
        {"lectura encadenada (DPNDNT_AR)", {1, 0x0F, 0, 0}, {TN, T2, 0, 0}, {F2, F2, F2, F2}, 0, 0, 0, 1},
        {"lectura encadenada (DPNDNT_GB)", {1, 0x10, 0, 0}, {TN, T2, 0, 0}, {F2, F2, F2, F2}, 0, 0, 0, 1},
        {"mapa con signo, directo", {1, 0, 0, 0}, {TN, 0, 0, 0}, {F2, F2, F2, F2}, 0xF0000000u, 0, 0, 0},
        {"mapa con signo G8B8, con filtro", {1, 0, 0, 0}, {TS, 0, 0, 0}, {FG, F2, F2, F2}, 0xF1000000u, 0, 0, 0},
        {"reflejo con vectores con signo", {1, 0x11, 0x11, 0x0C}, {TN, 0, 0, TC}, {F2, F2, F2, FC2}, 0xF0000000u, 0, 0, 3},
        {"textura 3D", {2, 0, 0, 0}, {T3, 0, 0, 0}, {F3, F2, F2, F2}, 0, 0, 0, 0},
        {"textura 3D con filtro", {2, 0, 0, 0}, {T3, 0, 0, 0}, {F3, F2, F2, F2}, 0x01000000u, 0, 0, 0},
        {"textura 3D DXT1", {2, 0, 0, 0}, {TD, 0, 0, 0}, {FDX, F2, F2, F2}, 0, 0, 0, 0},
        {"3D por vector (DOT_STR_3D)", {1, 0x11, 0x11, 0x0D}, {TN, 0, 0, TD}, {F2, F2, F2, FDX}, 0, 0x222, 0, 3},
        {"reflejo con ojo fijo (DOT_RFLCT_SPEC_CONST)", {1, 0x11, 0x11, 0x12}, {TN, 0, 0, TC}, {F2, F2, F2, FC2}, 0, 0x111, 0, 3},
        {"coordenadas como color, sin textura", {1, 4, 0, 0}, {TN, 0, 0, 0}, {F2, F2, F2, F2}, 0, 0, 0, 1},
    };
    for (unsigned k = 0; k < sizeof C / sizeof C[0]; k++) {
        const uint32_t filt[4] = {PT + C[k].signo, PT, PT, PT};
        gpu_flush_all();
        gpu_enable(false);
        for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + FA))[i] = 0xFF101010u;
        relieve(C[k].m, C[k].t, C[k].f, filt, C[k].mapa, C[k].entra, C[k].ver);
        memcpy(c, ram + FA, sizeof c);
        gpu_enable(true);
        int mal = 0, lit = 0, col = 0;
        for (int v0 = 0; v0 < 200; v0++) { /* mientras compila el suyo dibuja el común */
            gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF101010u, 0xF);
            relieve(C[k].m, C[k].t, C[k].f, filt, C[k].mapa, C[k].entra, C[k].ver);
            gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
            memcpy(v, ram + FA, sizeof v);
            mal = lit = col = 0;
            for (int i = 0; i < W * H; i++) {
                int e = 0;
                for (int z = 0; z < 24; z += 8) { int x = abs((int)(v[i] >> z & 255) - (int)(c[i] >> z & 255)); e = x > e ? x : e; }
                mal += e > 3, lit += (c[i] & 0xFFFFFF) != 0x101010, col += i && c[i] != c[i - 1];
            }
            if (mal * 100 < lit) break;
            usleep(20000);
        }
        printf("%s: %d distintos de %d (%d cambios de color)\n", C[k].que, mal, lit, col);
        CHECK(lit > 200000 && col > 400 && mal * 100 < lit);
    }
}

/* v0.20.17: muchas superficies chicas dibujadas una vez y leídas en los cuadros
 * que siguen (los mapas de luz de Conker), y una que el juego suelta y llena. */
#define MA(i) (0x03C00000u + (uint32_t)(i) * 0x1080u)
#define FM (0x05510629u)            /* 32x32 A8R8G8B8 con swizzle */
static void mapas(void)
{
    enum { N = 100 };
    static uint32_t v[W * H];
    const unsigned modo[4] = {1, 0, 0, 0};
    const uint32_t f[4] = {FM, F2, F2, F2}, filt[4] = {PT, PT, PT, PT};
    gpu_flush_all();
    memset(ram + MA(0), 0x5A, N * 0x1080); /* lo que se veía */
    for (int i = 0; i < N; i++) {
        CHECK(gpu_clear_color(MA(i), 32 * 4, 32, 0, 0, 32, 32, 0xFF000000u | (uint32_t)(i + 1) * 0x020201u, 0x1Fu | 5 << 8));
    }
    int mal = 0;
    for (int r = 0; r < 8; r++) {
        for (int i = 0; i < N; i++) {
            if (r == 4 && i == 50) { /* otra textura en esa dirección */
                for (int k = 0; k < 1024; k++) ((uint32_t *)(void *)(ram + MA(50)))[k] = 0xFF11EE33u;
            }
            const uint32_t t[4] = {MA(i), 0, 0, 0}, quiere = r >= 4 && i == 50 ? 0x11EE33u : (uint32_t)(i + 1) * 0x020201u;
            gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF101010u, 0xF);
            relieve(modo, t, f, filt, 0, 0, 0);
            gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
            memcpy(v, ram + FA, sizeof v);
            mal += (v[W * 240 + 320] & 0xFFFFFF) != quiere;
        }
    }
    printf("%d mapas chicos, 8 cuadros: %d mal\n", N, mal);
    CHECK(mal == 0);
}

/* con un argumento: el programa ya quedó guardado por la corrida anterior */
/* v0.20.18: una textura que se dibuja en todos los cuadros no se suelta por vieja
 * (se soltaba a los 1800 cuadros aunque la gráfica la estuviera usando: en la
 * Switch eso la tumba, y queda la pantalla negra con el juego andando) */
static void en_uso(void)
{
    const uint32_t FD = 0x03400000u;
    for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + FD))[i] = 0xFF00FFFFu;
    unsigned antes = 0;
    for (int k = 0; k < 3900; k++) {
        if (k == 2) gpu_flush_surface(FA), antes = gpu_stats()->uploads; /* con lo anterior ya hecho */
        quad(FA, FD, 0, 0, 8, 8, 0, false);
        gpu_flush_surface_async(FA), gpu_end_frame();
    }
    gpu_flush_surface(FA);
    printf("la misma textura 3900 cuadros: subida %u veces más\n", gpu_stats()->uploads - antes);
    CHECK(gpu_stats()->uploads == antes);
}

/* v0.20.23: cada textura se lee entera una vez por cuadro aunque la usen muchos
 * dibujos, y si el juego la cambia a mitad del cuadro (después de un semáforo),
 * los de después ven la nueva */
static void repetidas(void)
{
    const uint32_t T0 = 0x03600000u, N = 24; /* direcciones seguidas, como las de un juego */
    uint32_t *pant = (uint32_t *)(void *)(ram + FA);
    unsigned mal = 0;
    static uint8_t copia[W * H * 4];
    memcpy(copia, ram + T0, sizeof copia);
    for (int c = 0; c < 3; c++) {
        unsigned van = gpu_stats()->tex_checks;
        for (int rep = 0; rep < 8; rep++) /* las mismas, intercaladas */
            for (uint32_t i = 0; i < N; i++) {
                quad(FA, T0 + i * 128, (int)i * 4, rep, (int)i * 4 + 4, rep + 1, 0, false);
            }
        gpu_flush_surface(FA);
        van = gpu_stats()->tex_checks - van;
        printf("%u texturas usadas 8 veces: leídas %u\n", N, van);
        mal += van != N;
        gpu_end_frame();
    }
    uint32_t *t = (uint32_t *)(void *)(ram + T0);
    for (uint32_t k = 0; k < 5; k++) { /* el mismo lugar con otra cosa, en un solo cuadro */
        gpu_flush_surface(FA); /* que el hilo ya haya leído la de antes */
        for (int i = 0; i < W * H; i++) t[i] = 0xFF000000u | (k * 40 + 20);
        g_gpu_epoch++;
        for (int r = 0; r < 3; r++) quad(FA, T0, (int)k * 20, 20 + r * 10, (int)k * 20 + 20, 30 + r * 10, 0, false);
    }
    gpu_flush_surface(FA);
    for (uint32_t k = 0; k < 5; k++)
        for (int r = 0; r < 3; r++) mal += (pant[(25 + r * 10) * W + k * 20 + 10] & 0xFFFFFF) != k * 40 + 20;
    gpu_end_frame();
    memcpy(ram + T0, copia, sizeof copia);
    printf("texturas que cambian en medio del cuadro: %u mal\n", mal);
    CHECK(!mal);
}

/* v0.20.59: las comprimidas que llevan un rato sin cambiar se leen de a un pedazo;
 * si cambian enteras se ve en el momento, y si cambia un poquito, en 16 cuadros (8 con paleta) */
static void quietas(void)
{
    const uint32_t T = 0x03900000u;
    uint32_t *t = (uint32_t *)(void *)(ram + T), *pant = (uint32_t *)(void *)(ram + FA);
    unsigned mal = 0, peor = 0;
    uint64_t leido = 0;
#define CUADRO() do { quad(FA, T, 0, 0, W, H, 0, false); gpu_flush_surface(FA); gpu_end_frame(); } while (0)
    g_fmt = 0x0C;
    for (int i = 0; i < W * H; i++) t[i] = 0xFF102030u;
    for (int c = 0; c < 60; c++) {
        leido = gpu_stats()->tex_check_bytes;
        CUADRO();
        leido = gpu_stats()->tex_check_bytes - leido;
        mal += (pant[H / 2 * W + W / 2] & 0xFFFFFF) != 0x102030;
    }
    mal += leido != W * H * 4 / 16;
    for (int i = 0; i < W * H; i++) t[i] = 0xFF908070u; /* otra */
    CUADRO();
    mal += (pant[H / 2 * W + W / 2] & 0xFFFFFF) != 0x908070;
    const uint64_t b0 = gpu_stats()->tex_check_bytes;
    CUADRO();
    mal += gpu_stats()->tex_check_bytes - b0 != W * H * 4; /* entera otra vez */
    for (int donde = 0; donde < 24; donde++) { /* un punto, en cualquier parte */
        for (int c = 0; c < 125; c++) CUADRO();
        const int k = (W * H - 1) * donde / 23 ^ 5;
        const uint32_t v = 0xFF000000u | (uint32_t)(donde * 7 + 1) * 0x010101u;
        t[k] = v;
        unsigned n = 0;
        do CUADRO(); while (++n < 40 && (pant[k] & 0xFFFFFF) != (v & 0xFFFFFF));
        peor = n > peor ? n : peor;
        mal += (pant[k] & 0xFFFFFF) != (v & 0xFFFFFF);
    }
#undef CUADRO
    g_fmt = 0;
    printf("texturas quietas: se lee 1 de cada 16 partes; un punto distinto se ve en %u cuadros como mucho, %u mal\n", peor, mal);
    CHECK(!mal && peor <= 16);
}

/* v0.20.18: si la gráfica se cae, se abre otra vez y sigue dibujando igual */
static void caida(void)
{
    const uint32_t FD = 0x03400000u, *pant = (uint32_t *)(void *)(ram + FA);
    static uint32_t ref[W * H];
    unsigned mal = 0, van = gpu_stats()->lost;
    for (int k = 0; k < 6; k++) {
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u + (uint32_t)k, 0xF);
        quad(FA, FD, 50, 50, 300, 300, 0, k & 1);
        gpu_flush_surface(FA);
        if (k == 0 || k == 1) memcpy(ref, pant, sizeof ref);
        else for (int i = 0; i < W * H; i++) mal += (pant[i] & 0xFFFFFF) != ((i % W >= 50 && i % W < 300 && i / W >= 50 && i / W < 300) ? ref[W * 100 + 100] & 0xFFFFFF : (uint32_t)k);
        if (k == 1 || k == 3) vkr_test_lose();
        gpu_end_frame();
    }
    printf("caídas: %u, píxeles mal %u\n", gpu_stats()->lost - van, mal);
    CHECK(gpu_stats()->lost - van == 2 && !mal && gpu_enabled());
}

/* v0.20.20: 76800 dibujos sin mostrar un cuadro (Conker, al cargar un nivel):
 * ninguno se pierde, y ningún envío pasa del tamaño que la Switch aguanta */
static void carga(void)
{
    const uint32_t FC = 0x02800000u, FD = 0x03400000u, *pant = (uint32_t *)(void *)(ram + FA);
    for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + FD))[i] = 0xFF3366CCu;
    unsigned van = gpu_stats()->splits, caen = gpu_stats()->lost;
    gpu_clear_color(FC, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
    for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2) quad(FC, FD, x, y, x + 2, y + 2, 0, false);
    gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
    quad(FA, FC, 0, 0, W, H, 0, false);
    gpu_flush_surface(FA), gpu_end_frame();
    int mal = 0;
    for (int i = 0; i < W * H; i++) mal += (pant[i] & 0xFFFFFF) != 0x3366CC;
    printf("76800 dibujos en un cuadro: %d píxeles mal, en %u partes\n", mal, gpu_stats()->splits - van + 1);
    CHECK(!mal && gpu_stats()->splits - van >= 10 && gpu_stats()->lost == caen);
}

/* v0.20.25: miles de dibujos que leen la pantalla mientras la dibujan (Conker, al
 * empezar un nivel): cada uno copia el cuadrito que dibujó el de antes, así que
 * si alguno lee algo viejo, de ahí en adelante sale mal */
static void se_lee(void)
{
    const uint32_t *pant = (uint32_t *)(void *)(ram + FA);
    uint32_t copias = g_vkr_perf.copies, sin = g_vkr_perf.live;
    unsigned mal = 0;
    gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
    for (int f = 0; f < 8; f++) gpu_clear_color(FA, W * 4, H, 0, f * 4, 2, f * 4 + 2, 0xFF102030u + (uint32_t)f * 0x070503u, 0xF);
    g_corre = -2;
    for (int x = 2; x < W; x += 2)
        for (int f = 0; f < 8; f++) {
            quad(FA, FA, x, f * 4, x + 2, f * 4 + 2, 0, false);
            g_corre = 0;
            quad(FA, 0, x, 100 + f * 4, x + 2, 102 + f * 4, 0, false); /* y otro que no la lee */
            g_corre = -2;
        }
    g_corre = 0;
    gpu_flush_surface(FA), gpu_end_frame();
    for (int f = 0; f < 8; f++)
        for (int x = 0; x < W; x++)
            for (int y = 0; y < 2; y++) {
                mal += (pant[(f * 4 + y) * W + x] & 0xFFFFFF) != 0x102030u + (uint32_t)f * 0x070503u;
                mal += x >= 2 && (pant[(100 + f * 4 + y) * W + x] & 0xFFFFFF) != 0xFFFFFF;
            }
    copias = g_vkr_perf.copies - copias, sin = g_vkr_perf.live - sin;
    printf("%d dibujos que leen su propio destino: %u píxeles mal, %u copias y %u sin copiar\n", 319 * 8, mal, copias, sin);
    CHECK(!mal && copias + sin == 319 * 8 && copias <= 24);
}

/* v0.20.21: la profundidad y el stencil leídos como una textura de 32 bits,
 * byte por byte: 160 franjas con valores al azar, y una parte dibujada encima */
static void profundidad(void)
{
    const uint32_t ZT = 0x03B00000u, *pant = (uint32_t *)(void *)(ram + FA);
    static const struct { unsigned fmt; int r, g, b; } F[] = {{0x12, 16, 8, 0}, {0x3F, 0, 8, 16}, {0x41, 24, 16, 8}, {0x1E, 16, 8, 0}, {0x40, 8, 16, 24}};
    uint32_t v[160];
    unsigned mal = 0;
    uint64_t van = gpu_stats()->ztex;
    memset(ram + ZT, 0xA5, W * H * 4); /* lo que hay en la RAM no vale */
    for (unsigned k = 0; k < 11; k++) { /* el primero avisa que se va a leer; después, cada formato dos veces */
        for (int i = 0; i < 160; i++) v[i] = (uint32_t)rand() << 16 ^ (uint32_t)rand();
        v[0] = 0xFFFFFFFFu, v[1] = 0, v[2] = 0xFFFFFE01u, v[3] = 0x80000080u, v[4] = 0x7FFFFF7Fu;
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        quad(FA, 0, 0, 0, 1, 1, ZT, false); /* pone esa profundidad */
        for (int i = 0; i < 160; i++) gpu_clear_zeta(ZT, W * 4, H, i * 4, 0, i * 4 + 4, H, v[i], 2, 3, NULL);
        gpu_clear_zeta(ZT, W * 4, H, 0, 400, W, H, 0xFFFFFF33u, 2, 3, NULL);
        g_escribe = true;
        quad(FA, 0, 0, 400, W, H, ZT, false); /* a 8000000 */
        g_escribe = false;
        g_fmt = F[k ? (k - 1) / 2 : 0].fmt;
        quad(FA, ZT, 0, 0, W, H, 0, false);
        g_fmt = 0;
        gpu_flush_surface(FA), gpu_end_frame();
        for (int y = 0; k && y < H; y += 7)
            for (int x = 0; x < W; x++) {
                uint32_t t = y < 400 ? v[x / 4] : 8000000u << 8 | 0x33;
                unsigned f = (k - 1) / 2;
                /* Z más 1 también vale: así pasa llvmpipe de 24 bits a float (en la Switch es exacto) */
                uint32_t t1 = t >> 8 < 0xFFFFFF ? t + 256 : t, p = pant[y * W + x] & 0xFFFFFF;
                mal += p != ((t >> F[f].r & 255) << 16 | (t >> F[f].g & 255) << 8 | (t >> F[f].b & 255)) &&
                       p != ((t1 >> F[f].r & 255) << 16 | (t1 >> F[f].g & 255) << 8 | (t1 >> F[f].b & 255));
            }
    }
    printf("profundidad como textura: %u píxeles mal, %llu lecturas de la gráfica\n", mal, (unsigned long long)(gpu_stats()->ztex - van));
    CHECK(!mal && gpu_stats()->ztex - van >= 10);
}

/* v0.20.50: cambiar de destino y borrar solo la profundidad (Burnout Revenge): se
 * borra la de ese destino, no la del que se dibujó antes, aunque sea más chico */
static void borrar_solo_z(void)
{
    const uint32_t ZT = 0x03900000u, SM = 0x03980000u, *pant = (uint32_t *)(void *)(ram + FA);
    const GpuDest grande = {.pa = FA, .pitch = W * 4, .w = W, .h = H};
    unsigned mal = 0;
    for (int k = 0; k < 3; k++) {
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        gpu_clear_zeta(ZT, W * 4, H, 0, 0, W, H, 0, 2, 3, &grande); /* algo pegado a la cámara */
        quad(FA, 0, 0, 0, W, H, ZT, false);                        /* nada pasa */
        gpu_clear_color(SM, 128 * 4, 128, 0, 0, 128, 128, 0xFF00FF00u, 0xF);
        gpu_clear_zeta(ZT, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 3, &grande);
        quad(FA, 0, 0, 0, W, H / 2, ZT, false); /* ahora sí */
        gpu_flush_surface(FA), gpu_end_frame();
        for (int i = 0; i < W * H; i++) mal += (pant[i] & 0xFFFFFF) != (i < W * H / 2 ? 0xFFFFFFu : 0u);
    }
    printf("borrar solo la profundidad de otro destino: %u píxeles mal\n", mal);
    CHECK(!mal);
}

/* v0.20.51: el juego dibuja en una superficie de 32 bits y después usa esa memoria
 * para otra cosa, escrita por el procesador (una cinemática): vale lo que escribió.
 * Y si la dibuja otra vez, vale lo dibujado. */
static void encima(void)
{
    const uint32_t OA = 0x03200000u, *pant = (uint32_t *)(void *)(ram + FA);
    unsigned mal = 0;
    for (unsigned k = 0; k < 12; k++) {
        const bool dibuja = k % 6 < 2;
        const uint32_t c = 0x102030u * (k + 1) & 0xFFFFFF;
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        if (dibuja) {
            gpu_clear_color(OA, W * 4, H, 0, 0, W, H, 0xFF000000u | c, 0xF);
        } else {
            for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + OA))[i] = 0xFF000000u | (c ^ (uint32_t)(i / W));
        }
        quad(FA, OA, 0, 0, W, H, 0, false);
        gpu_flush_surface(FA), gpu_end_frame();
        for (int i = 0; i < W * H; i++) mal += (pant[i] & 0xFFFFFF) != (dibuja ? c : (c ^ (uint32_t)(i / W)));
    }
    printf("escribir donde se había dibujado: %u píxeles mal\n", mal);
    CHECK(!mal);
}

/* v0.20.51: cambiar la resolución con el juego andando. Lo que ya estaba en la
 * pantalla (y en una superficie de su tamaño) sigue ahí, aunque el cuadro que
 * viene dibuje solo un pedazo; y la profundidad nueva empieza borrada. */
static void otra_medida(void)
{
    const uint32_t OA = 0x03000000u, *pant = (uint32_t *)(void *)(ram + FA);
    unsigned mal = 0;
    static const int pasos[] = {3, 5, 1, 0, 2, 4, 0, 3, 0};
    gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF0000FFu, 0xF);
    gpu_clear_color(OA, W * 4, H, 0, 0, W, H, 0xFF00C000u, 0xF);
    gpu_flush_surface_async(FA), gpu_flush_surface_async(FA), gpu_end_frame();
    for (unsigned k = 0; k < sizeof pasos / sizeof pasos[0]; k++) {
        gpu_display((unsigned)pasos[k], true, 1280, 720);
        gpu_flush_surface_async(FA), gpu_end_frame(); /* aquí cambia */
        /* un cuadro que solo toca una esquina de cada una */
        gpu_clear_color(OA, W * 4, H, 0, 0, 40, 40, 0xFFFF0000u, 0xF);
        quad(FA, 0, 600, 440, W, H, 0, false);
        gpu_flush_surface(FA), gpu_end_frame();
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                if (abs(x - 600) > 2 && abs(y - 440) > 2) mal += (pant[y * W + x] & 0xFFFFFF) != (x > 600 && y > 440 ? 0xFFFFFFu : 0x0000FFu);
        /* y la superficie, entera, a la pantalla */
        quad(FA, OA, 0, 0, W, H, 0, false);
        gpu_flush_surface(FA), gpu_end_frame();
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                if (abs(x - 40) > 2 && abs(y - 40) > 2) mal += (pant[y * W + x] & 0xFFFFFF) != (x < 40 && y < 40 ? 0xFF0000u : 0x00C000u);
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF0000FFu, 0xF);
    }
    printf("cambiar de resolución: %u píxeles mal\n", mal);
    CHECK(!mal);
}

/* v0.20.27: con W-buffer (Halo 2) la RAM del Xbox lleva w; la gráfica, 1 - k/w. La
 * niebla de Halo 2 lee esos bytes: leídos como estaban, todo quedaba lejísimos. */
static void profundidad_w(void)
{
    const uint32_t ZT = 0x03A00000u, *pant = (uint32_t *)(void *)(ram + FA);
    float w[160];
    unsigned mal = 0, cerca = 0;
    double peor = 0;
    for (unsigned k = 0; k < 4; k++) {
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        gpu_clear_zeta(ZT, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 3, NULL);
        for (int i = 0; i < 160; i++) { /* de 40 (el arma) a 16 millones (el cielo) */
            w[i] = i < 20 ? 40.0f + (float)i * 9 : 256.0f * powf(1.0725f, (float)(i - 20));
            g_w = w[i], g_clip = i < 20 ? 38.4f : 256.0f;
            quad(FA, 0, i * 4, 0, i * 4 + 4, 400, ZT, false);
        }
        g_w = g_clip = 0;
        g_fmt = 0x12;
        quad(FA, ZT, 0, 0, W, H, 0, false); /* rojo, verde y azul: los bytes 2, 1 y 0 de los de arriba */
        g_fmt = 0x41;
        quad(FA, ZT, 0, 200, W, H, 0, false); /* y los tres de w */
        g_fmt = 0;
        gpu_flush_surface(FA), gpu_end_frame();
        for (int x = 0; k && x < W; x++) {
            uint32_t v = pant[300 * W + x] & 0xFFFFFF, alto = pant[100 * W + x] >> 8 & 0xFFFF;
            double e = fabs((double)v - w[x / 4]) / w[x / 4], tope = w[x / 4] < 256 ? 0.02 : w[x / 4] < 1e5 ? 0.004 : w[x / 4] * 2.5e-7 + 0.004;
            peor = w[x / 4] >= 256 && w[x / 4] < 1e5 && e > peor ? e : peor;
            if (e > tope) {
                if (mal++ < 4) printf("w %.0f salió %u\n", w[x / 4], v);
            }
            cerca += w[x / 4] < 256 && v < 256;
            mal += pant[450 * W + x] != 0xFFFFFFFFu && (pant[450 * W + x] & 0xFFFFFF) != 0xFFFFFF; /* donde no se dibujó: lo más lejos */
            (void)alto;
        }
    }
    printf("profundidad con W-buffer: %u píxeles mal, %u de lo que está pegado a la cámara, error %.3f %%\n", mal, cerca, peor * 100);
    CHECK(!mal && cerca >= 3 * 70);
}

/* v0.20.69: la capa de video (PVIDEO) con la gráfica: la imagen de siempre y otra
 * en el mismo lugar, estirada a toda la pantalla y en una parte */
static void capa_video(void)
{
    const uint32_t vid = 0x00800000u;
    uint32_t *pant = (uint32_t *)(void *)(ram + FA);
    for (int vez = 0; vez < 4; vez++) {
        for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x += 2) { /* cuatro colores, que cambian cada vez */
            static const uint8_t c[4][3] = {{81, 90, 240}, {145, 54, 34}, {41, 240, 110}, {180, 128, 128}};
            const uint8_t *k = c[((x >= 160) + 2 * (y >= 120) + vez) & 3];
            uint8_t *q = ram + vid + y * 704 + 64 + x * 2;
            q[0] = q[2] = k[0], q[1] = k[1], q[3] = k[2];
        }
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
        const bool parte = vez == 3;
        SwVideo v = {.pa = vid + 64, .pitch = 704, .w = 320, .h = 240, .uw = 320, .vh = 240, .x = parte ? 100 : 0, .y = parte ? 60 : 0,
                     .dw = parte ? 200 : W, .dh = parte ? 100 : H, .dst = FA, .dpitch = W * 4, .dbpp = 4, .scr_w = W, .scr_h = H};
        CHECK(sw_video(&v));
        gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
        static const uint32_t es[4] = {0xFF0000, 0x00FF01, 0x0000FF, 0xBFBFBF};
        int mal = 0;
        for (int q = 0; q < 4; q++) {
            int x = v.x + v.dw * (1 + 2 * (q & 1)) / 4, y = v.y + v.dh * (1 + 2 * (q >> 1)) / 4;
            uint32_t a = pant[y * W + x] & 0xFFFFFF, b = es[(q + vez) & 3];
            for (int k = 0; k < 24; k += 8) mal += abs((int)(a >> k & 255) - (int)(b >> k & 255)) > 3;
            if (mal) printf("  video vez %d, parte %d: %06X y no %06X\n", vez, q, a, b);
        }
        CHECK(!mal);
        CHECK((pant[(v.y + v.dh - 1) * W + v.x + v.dw - 1] & 0xFFFFFF) != 0x203040);
        if (parte) CHECK((pant[59 * W + 150] & 0xFFFFFF) == 0x203040 && (pant[160 * W + 150] & 0xFFFFFF) == 0x203040 && (pant[100 * W + 300] & 0xFFFFFF) == 0x203040);
    }
    printf("la capa de video con la gráfica: bien\n");
}

/* v0.20.71: la sombra de GTA: San Andreas. D3D suma 0.53125 a cada punto y el NV2A,
 * con 4 bits de fracción, lo toma como 0.5: un rectángulo desde 0 tapa la primera fila
 * y la primera columna; un marco de líneas cierra en las cuatro esquinas; y lo dibujado
 * con alfa 0 vale 1 si el juego lo lee como X8R8G8B8. */
static void bordes(bool en_gpu)
{
    enum { VP = 0x00900000 };
    sw_set_vs_gpu(en_gpu);
    static uint32_t b[W * H];
    const float m = 0.53125f;
    static const float c[4][4] = {{1, 1, 1, 1}, {0, 0, 0, 0}, {1, 1, 1, 1}, {0, 0, 0, 0}};
    for (int caso = 0; caso < 2; caso++) {
        const float x1 = caso ? 31 : W, y1 = caso ? 31 : H;
        const float P[5][2] = {{0, 0}, {x1, 0}, {x1, y1}, {0, y1}, {0, 0}};
        float *v = (float *)(void *)(ram + VP);
        for (int i = 0; i < 5; i++, v += 8) {
            v[0] = P[i][0] + m, v[1] = P[i][1] + m, v[2] = 1000, v[3] = 1, v[4] = v[5] = v[6] = v[7] = 1;
        }
        for (int f = 0; f < 4; f++) { /* su pipeline puede estar en camino */
            gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
            for (int i = 0; i < 4; i++) {
                sw_method(0x1EA4, (uint32_t)i);
                for (int q = 0; q < 4; q++) sw_method(0x0B80 + (uint32_t)q * 4, fb(c[i][q]));
            }
            sw_method(0x1720, VP), sw_method(0x172C, VP + 16);
            sw_method(0x17FC, caso ? 4 : 8);
            sw_method(0x1800, 0 | 1 << 16), sw_method(0x1800, 2 | 3 << 16);
            if (caso) sw_method(0x1808, 4);
            sw_method(0x17FC, 0);
            gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
        }
        memcpy(b, ram + FA, sizeof b);
        unsigned falta = 0, sobra = 0;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            bool toca = caso ? x < 32 && y < 32 && (!x || !y || x == 31 || y == 31) : true, si = (b[y * W + x] & 0xFFFFFF) == 0xFFFFFF;
            falta += toca && !si, sobra += !toca && si;
        }
        printf("%s: %u puntos sin pintar, %u de más\n", caso ? "marco de líneas" : "rectángulo de pantalla completa", falta, sobra);
        CHECK(!falta && !sobra);
    }
    sw_method(0x1720, VB), sw_method(0x172C, VB + 16);
    const uint32_t otra = 0x02C00000u;
    unsigned mal = 0;
    for (int f = 0; f < 8; f++) { /* f & 1: la pantalla, o la otra superficie, como X8R8G8B8 */
        const bool x8 = f & 1, pant = f & 2;
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0x00FF8040u, 0xF);
        g_fmt = x8 && pant ? 0x1E : 0x12;
        quad(otra, FA, 0, 0, W, H, 0, false);
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0x80000000u, 0xF);
        g_fmt = x8 && !pant ? 0x1E : 0x12;
        quad(FA, otra, 0, 0, W, H, 0, false);
        gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
        const uint32_t r = ((uint32_t *)(void *)(ram + FA))[100 * W + 100], es = x8 ? 0xFFFF8040u : 0x00FF8040u;
        if (r != es) printf("  sin alfa %d: %08X y no %08X\n", f, r, es), mal++;
    }
    CHECK(!mal);
    g_fmt = 0;
    printf("lo dibujado, leído sin alfa: bien\n");
}

int main(int argc, char **argv)
{
    static uint32_t a[W * H], b[W * H];
    ram = calloc(1, RAM);
    setenv("XBOXNX_VULKAN_RENDER", "1", 1);
    setenv("XBOXNX_VK_PROGRAMAS", "/tmp/vk_programas_e2e.bin", 1);
    (void)argv;
    if (argc < 2) remove("/tmp/vk_programas_e2e.bin");
    sw_init(ram, RAM, dma);
    CHECK(gpu_init(NULL) && gpu_vulkan());
    CHECK(gpu_thread_start());
    gpu_set_ram(ram, RAM);
    gpu_enable(true);
    float *v = (float *)(void *)(ram + VB);
    for (int y = 0; y <= GY; y++) for (int x = 0; x <= GX; x++, v += 8) {
        v[0] = 20 + x * 9.3f, v[1] = 15 + y * 7.1f, v[2] = 1000, v[3] = 1;
        v[4] = (float)x / GX, v[5] = (float)y / GY, v[6] = (float)((x ^ y) & 7) / 7, v[7] = 1;
    }
    static const uint32_t st[][2] = {{0x1E94, 2}, {0x194, 1}, {0x198, 0}, {0x19C, 1}, {0x200, W << 16}, {0x204, H << 16}, {0x208, 0x128},
        {0x20C, W * 4 | W * 4 << 16}, {0x210, FA}, {0x358, 0x01010101}, {0x1E60, 1}, {0x288, 4}, {0x28C, 0x1400}, {0x1720, VB}, {0x1760, 0x2042},
        {0x172C, VB + 16}, {0x176C, 0x2042}};
    for (unsigned i = 0; i < sizeof st / sizeof st[0]; i++) sw_method(st[i][0], st[i][1]);
    uint32_t p[16];
    ins(p, 2, 0, 0, -1, 0), ins(p + 4, 3, -1, 1, 0, 0), ins(p + 8, 2, 3, 2, -1, 0), ins(p + 12, 3, -1, 3, 3, 1);
    sw_method(0x1E9C, 0);
    for (int i = 0; i < 16; i++) sw_method(0x0B00 + (uint32_t)(i & 3) * 4, p[i]);
    sw_method(0x1EA0, 0);
    sw_set_vs_gpu(false);
    for (int i = 0; i < 3; i++) gpu_flush_surface_async(FA), gpu_end_frame(); /* la pantalla */
    cuadro(8, a);
    uint64_t busy0 = gpu_stats()->ns_busy, cpu = cuadro(8, a), busy_c = gpu_stats()->ns_busy - busy0;
    CHECK(gpu_stats()->vs_draws == 0 && sw_stats()->no_target == 0);
    int lit = 0;
    for (int i = 0; i < W * H; i++) lit += (a[i] & 0xFFFFFF) != 0x203040;
    CHECK(lit > W * H / 2);
    sw_set_vs_gpu(true);
    for (int i = 0; i < 300 && !gpu_stats()->vs_draws; i++) {
        cuadro(8, b);
        CHECK(gpu_stats()->vs_draws || !memcmp(a, b, sizeof a)); /* mientras compila se ve igual (si terminó en este cuadro, abajo) */
        usleep(20000);
    }
    cuadro(8, b);
    unsigned n0 = gpu_stats()->vs_draws, w0 = gpu_stats()->vs_wait;
    busy0 = gpu_stats()->ns_busy;
    uint64_t gpu = cuadro(8, b), busy_g = gpu_stats()->ns_busy - busy0;
    CHECK(gpu_stats()->vs_draws - n0 == 8 && gpu_stats()->vs_wait == w0);
    int dif = 0;
    for (int i = 0; i < W * H; i++) for (int s = 0; s < 32; s += 8) dif += abs((int)(a[i] >> s & 255) - (int)(b[i] >> s & 255)) > 1;
    CHECK(dif == 0);
    CHECK(sw_pk_reused() > 0 && gpu_stats()->vk_reused > 0);
    borrar_solo_z();
    otra_medida();
    encima();
    fijos();
    { /* el juego cambia los vértices en medio del cuadro: no se usan los viejos */
        unsigned r0 = sw_pk_reused();
        float *q = (float *)(void *)(ram + VB);
        for (int vuelta = 0; vuelta < 2; vuelta++) {
            for (int i = 0; i < (GX + 1) * (GY + 1); i++) q[i * 8 + 4] = 1.0f - q[i * 8 + 4];
            sw_set_vs_gpu(vuelta == 1);
            cuadro(3, vuelta ? b : a);
            for (int i = 0; i < (GX + 1) * (GY + 1); i++) q[i * 8 + 4] = 1.0f - q[i * 8 + 4];
        }
        CHECK(sw_pk_reused() == r0 + 2);
        dif = 0;
        for (int i = 0; i < W * H; i++) for (int z = 0; z < 32; z += 8) dif += abs((int)(a[i] >> z & 255) - (int)(b[i] >> z & 255)) > 1;
        CHECK(dif == 0);
        /* y dentro del mismo cuadro */
        r0 = sw_pk_reused();
        g_cambia = true;
        sw_set_vs_gpu(false), cuadro(4, a);
        sw_set_vs_gpu(true), cuadro(4, b);
        CHECK(sw_pk_reused() == r0);
        dif = 0;
        for (int i = 0; i < W * H; i++) for (int z = 0; z < 32; z += 8) dif += abs((int)(a[i] >> z & 255) - (int)(b[i] >> z & 255)) > 1;
        CHECK(dif == 0);
        g_cambia = false;
    }
    { /* v0.22.2: dos pasadas como Halo 2: la profundidad se escribe dibujando en
       * otro destino y en la pantalla solo pasa lo que tiene la misma (EQUAL) */
        uint32_t *pant = (uint32_t *)(void *)(ram + FA);
        static const uint32_t z0[][2] = {{0x198, 1}, {0x214, 0x02800000}, {0x394, 0}, {0x398, 0x4B7FFFFF}, {0x30C, 1}, {0x354, 0x203}, {0x35C, 1},
            {0x210, 0x03000000}, {0x1D8C, 0xFFFFFF00}, {0x1D98, (W - 1) << 16}, {0x1D9C, (H - 1) << 16}, {0x1D94, 3}};
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
        for (unsigned i = 0; i < sizeof z0 / sizeof z0[0]; i++) sw_method(z0[i][0], z0[i][1]);
        int z_lit = 0, z_ref = 0;
        for (int pasada = 0; pasada < 3; pasada++) { /* 2: lo mismo sin profundidad, la referencia */
            if (pasada == 2) {
                gpu_flush_surface(FA);
                for (int i = 0; i < W * H; i++) z_lit += (pant[i] & 0xFFFFFF) != 0x203040;
                gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF203040u, 0xF);
                sw_method(0x30C, 0);
            }
            if (pasada == 1) sw_method(0x210, FA), sw_method(0x354, 0x202), sw_method(0x35C, 0);
            sw_method(0x17FC, 5);
            for (int y = 0; y < GY; y++) for (int x = 0; x < GX; x++) {
                unsigned q = (unsigned)(y * (GX + 1) + x), r = q + 1, c = q + GX + 1, d = c + 1;
                sw_method(0x1800, q | r << 16), sw_method(0x1800, c | r << 16), sw_method(0x1800, d | c << 16);
            }
            sw_method(0x17FC, 0);
        }
        gpu_flush_surface(FA);
        gpu_end_frame();
        sw_frame_end();
        for (int i = 0; i < W * H; i++) z_ref += (pant[i] & 0xFFFFFF) != 0x203040;
        printf("dos pasadas con la misma profundidad: %d píxeles de %d\n", z_lit, z_ref);
        CHECK(z_ref > W * H / 2 && z_lit == z_ref);
    }
    capa_video();
    bordes(false);
    bordes(true);
    pantalla16();
    suavizado();
    doble_ancho();
    suelta_textura();
    { /* v0.20.39: una superficie de 8 bits (B8) y leerla como Y8, A8Y8...: el
       * azul de lo mismo dibujado en 32 bits. Con los vértices en la CPU y en la GPU */
        enum { RW = 600 }; /* menos ancha que la pantalla */
        const uint32_t B8 = 0x03200000u, *pant = (uint32_t *)(void *)(ram + FA);
        static uint32_t ref[W * H];
        for (int pasada = 0; pasada < 6; pasada++) {
            const bool g8 = pasada == 3, r16 = pasada > 3; /* G8B8; R5G6B5 y X1R5G5B5 lineales */
            sw_set_vs_gpu(pasada > 1);
            sw_method(0x210, pasada ? B8 : FA), sw_method(0x208, !pasada ? 0x128 : r16 ? 0x121 + (pasada == 5) * 2 : g8 ? 0x12A : 0x129);
            sw_method(0x20C, (r16 ? RW : W) * (!pasada ? 4 : g8 || r16 ? 2 : 1) | W * 4 << 16);
            sw_method(0x200, (r16 ? RW : W) << 16);
            if (!pasada) gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF5A5A5Au, 0xF);
            else if (r16) gpu_clear_color(B8, RW * 4, H, 0, 0, RW, H, 0xFF5A5A5Au, 0xFu | 0x60u);
            else gpu_clear_color(B8, W * 4, H, 0, 0, W, H, 0xFF005A5Au, 0xFu | (g8 ? 0x40u : 0x20u));
            sw_method(0x17FC, 5);
            for (int y = 0; y < GY; y++) for (int x = 0; x < GX; x++) {
                unsigned q = (unsigned)(y * (GX + 1) + x), r = q + 1, c = q + GX + 1, d = c + 1;
                sw_method(0x1800, q | r << 16), sw_method(0x1800, c | r << 16), sw_method(0x1800, d | c << 16);
            }
            sw_method(0x17FC, 0);
            if (pasada) {
                gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
                g_fmt = r16 ? (pasada == 5 ? 0x11 : 0x1C) : g8 ? 0x17 : 0x13;
                g_rw = r16 ? RW : 0;
                sw_method(0x200, W << 16);
                quad(FA, B8, 0, 0, r16 ? RW : W, H, 0, false);
                g_rw = 0;
                g_fmt = 0;
            }
            gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
            if (!pasada) {
                memcpy(ref, pant, sizeof ref);
                continue;
            }
            int mal = 0, luz = 0;
            for (int i = 0; i < W * H; i++) {
                const uint32_t az = ref[i] & 255, ve = ref[i] >> 8 & 255, es = r16 ? ref[i] : az << 16 | (g8 ? ve : az) << 8 | az;
                if (r16 && i % W >= RW) continue;
                luz += az != 0x5A;
                for (int k = 0; k < 24; k += 8) mal += abs((int)(es >> k & 255) - (int)(pant[i] >> k & 255)) > 1;
            }
            CHECK(!mal && luz > W * H / 2);
            if (mal) printf("  pasada %d: %d mal\n", pasada, mal);
        }
        sw_method(0x210, FA), sw_method(0x208, 0x128), sw_method(0x20C, W * 4 | W * 4 << 16);
        { /* el juego suelta la superficie y pone otra cosa ahí: vale la RAM */
            uint16_t *q = (uint16_t *)(void *)(ram + B8);
            for (int i = 0; i < RW * H; i++) q[i] = 0x07E0;
            gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
            g_fmt = 0x11, g_rw = RW, g_ram16 = true;
            quad(FA, B8, 0, 0, RW, H, 0, false);
            gpu_flush_surface(FA), gpu_end_frame(), sw_frame_end();
            g_fmt = 0, g_rw = 0, g_ram16 = false; /* el hilo de la GPU ya la leyó */
            int ve = 0;
            for (int i = 0; i < W * H; i++) ve += i % W < RW && (pant[i] & 0xFFFFFF) == 0x00FF00;
            CHECK(ve == RW * H);
        }
        printf("superficies de 8 y de 16 bits: bien si no hay fallas\n");
    }
    { /* v0.22.4: la pantalla como textura (el menú de Halo 2, el resplandor):
       * lo que tiene ahora, no el primer cuadro que se dibujó en esa dirección */
        const uint32_t FB = 0x02400000u, FC = 0x02800000u, *pant = (uint32_t *)(void *)(ram + FA);
        gpu_clear_color(FB, W * 4, H, 0, 0, W, H, 0xFFFF0000u, 0xF);
        quad(FB, 0, 0, 0, 10, 10, 0, false);
        gpu_flush_surface_async(FB), gpu_end_frame(); /* aquí se sabe que es la pantalla */
        gpu_clear_color(FB, W * 4, H, 0, 0, W, H, 0xFF00FF00u, 0xF);
        quad(FC, FB, 0, 0, W, H, 0, false); /* el menú la copia a otro lado... */
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        quad(FA, FC, 0, 0, W, H, 0, false); /* ... y de ahí sale */
        gpu_flush_surface(FA), gpu_end_frame();
        int verde = 0;
        for (int i = 0; i < W * H; i++) verde += (pant[i] & 0xFFFFFF) == 0x00FF00;
        printf("la pantalla como textura: %d píxeles de %d (el primero %06X)\n", verde, W * H, pant[W * H / 2] & 0xFFFFFF);
        CHECK(verde == W * H);
    }
    { /* v0.22.5: fuera de la textura, el color de borde del juego (la sombra de
       * los personajes de Halo 2: blanco afuera, o el suelo se oscurece) */
        const uint32_t FD = 0x03400000u, *pant = (uint32_t *)(void *)(ram + FA);
        for (int i = 0; i < W * H; i++) ((uint32_t *)(void *)(ram + FD))[i] = 0xFF0000FFu;
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        g_corre = -320, g_borde = 0x00FFFFFFu;
        quad(FA, FD, 0, 0, W, H, 0, false);
        g_corre = 0, g_borde = 0;
        gpu_flush_surface(FA), gpu_end_frame();
        printf("borde: afuera %06X, adentro %06X\n", pant[W * 200 + 100] & 0xFFFFFF, pant[W * 200 + 500] & 0xFFFFFF);
        CHECK((pant[W * 200 + 100] & 0xFFFFFF) == 0xFFFFFF && (pant[W * 200 + 500] & 0xFFFFFF) == 0x0000FF);
    }
    { /* v0.22.6: w-buffer: ordena por w aunque z diga lo mismo, y el arma en
       * primera persona (SET_CLIP_MIN más cerca) va delante del escenario */
        const uint32_t ZW = 0x03800000u;
        uint32_t *rep = (uint32_t *)(void *)(ram + 0x03900000u);
        static const struct { float w, clip; unsigned px; } T[] = {{2000, 256, 10000}, {2001, 256, 0}, {1999, 256, 10000},
            {300, 256, 10000}, {900, 38.4f, 10000}, {901, 38.4f, 0}, {100, 38.4f, 10000}, {300, 256, 0}};
        quad(FA, 0, 0, 0, 1, 1, ZW, false);
        gpu_clear_zeta(ZW, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 1, NULL);
        for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
            rep[i * 4 + 3] = 0x01000000;
            g_w = T[i].w, g_clip = T[i].clip;
            gpu_query_reset();
            quad(FA, 0, 100, 100, 200, 200, ZW, true);
            gpu_query_report(0x03900000u + i * 16, 1);
        }
        g_w = 0;
        for (int i = 0; i < 6; i++) gpu_flush_surface(FA), gpu_end_frame();
        gpu_flush_all();
        printf("w-buffer:");
        for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
            printf(" %g/%g=%u", T[i].w, T[i].clip, rep[i * 4 + 2]);
            CHECK(!rep[i * 4 + 3] && rep[i * 4 + 2] == T[i].px);
        }
        printf("\n");
    }
    { /* v0.22.7: el informe llega apenas la gráfica termina el cuadro, sin que
       * haga falta otro (Halo 2 lo lee dos cuadros después y si no está, lo tira) */
        uint32_t *rep = (uint32_t *)(void *)(ram + 0x03A00000u);
        rep[3] = 0x01000000;
        gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
        gpu_query_reset();
        quad(FA, 0, 10, 10, 14, 14, 0, true);
        gpu_query_report(0x03A00000u, 5);
        gpu_flush_surface_async(FA), gpu_end_frame();
        int ms = 0;
        while (__atomic_load_n(&rep[3], __ATOMIC_ACQUIRE) && ms < 1000) usleep(1000), ms++;
        printf("informe sin otro cuadro: %u en %d ms\n", rep[2], ms);
        CHECK(ms < 200 && rep[2] == 16);
    }
    { /* v0.22.4: las pruebas de visibilidad cuentan de verdad */
        const uint32_t ZA = 0x02C00000u, R = 0x03000000u;
        uint32_t *rep = (uint32_t *)(void *)(ram + R);
        for (int i = 0; i < 3; i++) rep[i * 4 + 3] = 0x01000000;
        for (int k = 0; k < 3; k++) { /* 0: a la vista, 1: tapada, 2: media tapada */
            gpu_clear_color(FA, W * 4, H, 0, 0, W, H, 0xFF000000u, 0xF);
            quad(FA, 0, 0, 0, 1, 1, ZA, false);
            gpu_clear_zeta(ZA, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 1, NULL);
            if (k) gpu_clear_zeta(ZA, W * 4, H, 0, 0, k == 1 ? W : 150, H, 0, 2, 1, NULL);
            gpu_query_reset();
            quad(FA, 0, 100, 100, 200, 200, ZA, true);
            CHECK(gpu_query_report(R + (uint32_t)k * 16, 77));
        }
        for (int i = 0; i < 6; i++) gpu_flush_surface(FA), gpu_end_frame();
        gpu_flush_all();
        printf("visibilidad: %u a la vista, %u tapada, %u a medias (listas %d)\n", rep[2], rep[6], rep[10], !rep[3] + !rep[7] + !rep[11]);
        CHECK(!rep[3] && !rep[7] && !rep[11] && rep[0] == 77);
        CHECK(rep[2] == 10000 && rep[6] == 0 && rep[10] == 5000);
    }
    unsigned progs = gpu_stats()->vs_progs;
    relieves();
    mapas();
    en_uso();
    repetidas();
    quietas();
    { /* v0.20.22: la línea de resumen.txt */
        char t[512];
        gpu_perf_text(t, sizeof(t));
        se_lee();
    profundidad();
    profundidad_w();
        gpu_perf_text(t, sizeof(t));
        printf("%s\n", t);
        CHECK(!strncmp(t, "La gráfica: ", 12) || !t[0]);
    }
    caida();
    carga();
    printf("8 mallas de %d vértices: hilo del juego %.2f ms -> %.2f ms; hilo de la GPU %.2f -> %.2f ms\n", (GX + 1) * (GY + 1), cpu / 1e6, gpu / 1e6, busy_c / 1e6, busy_g / 1e6);
    CHECK(progs == 1 && gpu_stats()->vs_known >= (unsigned)(argc > 1));
    gpu_exit();
    printf(fails ? "%d fallas\n" : "todo bien\n", fails);
    return fails != 0;
}
