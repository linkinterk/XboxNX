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
static void tex_decode(const void *ctx, int face, uint32_t *out)
{
    uint32_t pa;
    (void)face;
    memcpy(&pa, ctx, 4), memcpy(out, ram + pa, W * H * 4);
}
static uint32_t g_borde;
static float g_w, g_clip;
static int g_corre;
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
        o[12] = (float)(X[i] + g_corre), o[13] = (float)Y[i], o[15] = 1;
    }
    d.prim = 8, d.nverts = 4, d.verts = v, d.color_pa = dst, d.pitch = W * 4, d.fmt = 8, d.w = W, d.h = H, d.x1 = W, d.y1 = H;
    d.zmax = 16777215.0f, d.cmask = 0x01010101, d.cctl = 1;
    if (zeta) d.zeta_pa = zeta, d.zpitch = W * 4, d.zfmt = 2, d.dtest = true, d.dfunc = 0x203;
    d.c_icw[0] = tex_pa ? 0x08200000 : 0x04200000, d.a_icw[0] = tex_pa ? 0x18300000 : 0x14300000;
    d.c_ocw[0] = d.a_ocw[0] = 0xC0, d.fcw0 = 0x0C, d.fcw1 = 0x1C00;
    d.query = query;
    if (g_w > 0) {
        d.wbuf = true, d.clip_min = g_clip, d.dmask = true;
        for (int i = 0; i < 4; i++) v[i * GPU_VERT_FLOATS + 3] = g_w;
    }
    if (tex_pa) {
        GpuTex *t = &d.tex[0];
        t->on = t->linear = true, t->mode = 1, t->addr = tex_pa, t->fmt = 0x12, t->w = W, t->h = H, t->au = t->av = 3;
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

/* con un argumento: el programa ya quedó guardado por la corrida anterior */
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
        CHECK(!memcmp(a, b, sizeof a)); /* mientras compila se ve igual */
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
        gpu_clear_zeta(ZW, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 1);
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
            gpu_clear_zeta(ZA, W * 4, H, 0, 0, W, H, 0xFFFFFF00u, 2, 1);
            if (k) gpu_clear_zeta(ZA, W * 4, H, 0, 0, k == 1 ? W : 150, H, 0, 2, 1);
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
    printf("8 mallas de %d vértices: hilo del juego %.2f ms -> %.2f ms; hilo de la GPU %.2f -> %.2f ms\n", (GX + 1) * (GY + 1), cpu / 1e6, gpu / 1e6, busy_c / 1e6, busy_g / 1e6);
    CHECK(gpu_stats()->vs_progs == 1 && gpu_stats()->vs_known == (argc > 1));
    gpu_exit();
    printf(fails ? "%d fallas\n" : "todo bien\n", fails);
    return fails != 0;
}
