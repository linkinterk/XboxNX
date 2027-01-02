/* XboxNX — v0.20.74: las texturas HD (source/hd.c): el BC7 y sus niveles, los PNG de ida y
 * vuelta, el agrandado, y el hilo entero con una carpeta de mentira.
 * Uso: hd_test carpeta [entrada.png salida.png]  (con dos archivos: agranda uno, para verlo) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hd.h"
#include "prof.h"

static unsigned g_mal;
#define CHECK(c) do { if (!(c)) { printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); g_mal++; } } while (0)
static uint32_t rnd(void)
{
    static uint64_t s = 88172645463325252ull;
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return (uint32_t)(s >> 16);
}

static uint32_t sacab(const uint8_t *b, unsigned *at, unsigned n)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++, (*at)++) {
        v |= (uint32_t)(b[*at >> 3] >> (*at & 7) & 1) << i;
    }
    return v;
}
static void ver_bloque(const uint8_t *b, uint32_t o[16]) /* el modo 6, según la especificación */
{
    static const uint8_t w[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    unsigned at = 0;
    uint32_t e[2][4], p[2];
    CHECK(sacab(b, &at, 7) == 64);
    for (int k = 0; k < 4; k++) {
        e[0][k] = sacab(b, &at, 7), e[1][k] = sacab(b, &at, 7);
    }
    p[0] = sacab(b, &at, 1), p[1] = sacab(b, &at, 1);
    for (int n = 0; n < 16; n++) {
        const uint32_t i = w[sacab(b, &at, n ? 4 : 3)];
        uint32_t c[4];
        for (int k = 0; k < 4; k++) {
            c[k] = ((e[0][k] << 1 | p[0]) * (64 - i) + (e[1][k] << 1 | p[1]) * i + 32) >> 6;
        }
        o[n] = c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
    }
    CHECK(at == 128);
}
static double error(const uint32_t *a, const uint32_t *b, unsigned n)
{
    double e = 0;
    for (unsigned i = 0; i < n * 4; i++) {
        const int d = (int)(a[i / 4] >> (i % 4 * 8) & 255) - (int)(b[i / 4] >> (i % 4 * 8) & 255);
        e += d * d;
    }
    return sqrt(e / (n * 4));
}

static uint8_t *lee(const char *n, size_t *l)
{
    FILE *f = fopen(n, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END), *l = (size_t)ftell(f), fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*l + 1);
    *l = fread(b, 1, *l, f);
    fclose(f);
    return b;
}
static bool pon(const char *n, const void *b, size_t l)
{
    FILE *f = fopen(n, "wb");
    const bool ok = f && fwrite(b, 1, l, f) == l;
    if (f) {
        fclose(f);
    }
    return ok;
}

static bool espera(HdTex *t)
{
    for (int i = 0; i < 5000; i++) {
        if (hd_lista(t)) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "build-test/hd";
    if (argc > 3) {
        size_t l;
        uint32_t w, h;
        uint8_t *b = lee(argv[2], &l);
        uint32_t *px = b ? hd_png_lee(b, l, &w, &h) : NULL;
        if (!px) {
            printf("no se puede leer %s\n", argv[2]);
            return 1;
        }
        const int veces = argc > 4 ? atoi(argv[4]) : 1;
        for (int k = 0; k < veces; k++) {
            uint32_t *o = malloc((size_t)w * h * 16);
            const uint64_t t0 = prof_now_ns();
            hd_agranda(px, w, h, 3, o);
            uint32_t m;
            size_t s;
            const uint64_t t1 = prof_now_ns();
            uint8_t *c = hd_bc7(o, w * 2, h * 2, &m, &s);
            printf("%ux%u: agrandar %.1f ms, comprimir %.1f ms\n", w, h, (double)(t1 - t0) / 1e6, (double)(prof_now_ns() - t1) / 1e6);
            w *= 2, h *= 2;
            for (uint32_t y = 0, n = 0; y + 3 < h; y += 4) { /* como se verá: comprimida */
                for (uint32_t x = 0; x + 3 < w; x += 4, n++) {
                    uint32_t q[16];
                    ver_bloque(c + 16 * n, q);
                    for (int i = 0; i < 16; i++) {
                        o[(y + (uint32_t)i / 4) * w + x + (uint32_t)i % 4] = q[i];
                    }
                }
            }
            free(c), free(px);
            px = o;
        }
        uint8_t *o = hd_png_hace(px, w, h, &l);
        return pon(argv[3], o, l) ? 0 : 1;
    }

    /* BC7: lisos exactos (o casi), degradados, transparencia y ruido */
    double peor = 0;
    for (int n = 0; n < 20000; n++) {
        uint32_t px[16], q[16];
        uint8_t b[16];
        const uint32_t a = rnd(), c = rnd();
        const int tipo = n % 5;
        for (int i = 0; i < 16; i++) {
            uint32_t v = 0;
            for (int k = 0; k < 32; k += 8) {
                const int x = (int)(a >> k & 255), y = (int)(c >> k & 255), t = tipo == 2 ? i % 4 * 5 : i;
                int z = tipo == 0 ? x : tipo == 4 ? (i & 1 ? x : y) : x + (y - x) * t / 15;
                z += tipo == 3 ? (int)(rnd() % 9) - 4 : 0;
                z = k == 24 && (n & 1) ? 255 : z < 0 ? 0 : z > 255 ? 255 : z;
                v |= (uint32_t)z << k;
            }
            px[i] = v;
        }
        hd_bc7_bloque(px, b);
        ver_bloque(b, q);
        const double e = error(px, q, 16);
        peor = tipo != 3 && e > peor ? e : peor;
        CHECK(e < (tipo == 3 ? 6.0 : 2.0));
        for (int i = 0; i < 16 && (n & 1); i++) {
            CHECK(q[i] >> 24 == 255); /* lo opaco, opaco */
        }
    }
    printf("BC7: 20000 bloques, el peor de los lisos y degradados a %.2f de 255\n", peor);

    /* agrandar: liso sigue liso, un borde recto no hace ondas, y lo que se repite empalma */
    static uint32_t px[64 * 64], o[128 * 128];
    for (int i = 0; i < 64 * 64; i++) {
        px[i] = 0x80402010u;
    }
    hd_agranda(px, 64, 64, 3, o);
    bool ok = true;
    unsigned fuera = 0;
    for (int i = 0; i < 128 * 128; i++) {
        ok = ok && o[i] == 0x80402010u;
    }
    CHECK(ok);
    for (int i = 0; i < 64 * 64; i++) {
        px[i] = (i % 64 + i / 64 / 2) % 64 < 32 ? 0xFF202020u : 0xFFE0E0E0u;
    }
    hd_agranda(px, 64, 64, 3, o);
    for (int i = 0; i < 128 * 128; i++) {
        const int v = (int)(o[i] & 255);
        fuera += v < 0x1C || v > 0xE4; /* el grano, en alguna esquina */
        ok = ok && v >= 0x10 && v <= 0xF0 && o[i] >> 24 == 255;
    }
    CHECK(ok && fuera < 64);
    for (int i = 0; i < 64 * 64; i++) { /* corrida media vuelta, sale corrida */
        const int x = i % 64, y = i / 64;
        px[i] = 0xFF000000u | (uint32_t)(128 + 100 * sin(x * 6.2831853 / 64) * cos(y * 6.2831853 / 64)) * 0x010101u;
    }
    hd_agranda(px, 64, 64, 3, o);
    static uint32_t p2[64 * 64], o2[128 * 128];
    for (int i = 0; i < 64 * 64; i++) {
        p2[i] = px[(i / 64 + 32) % 64 * 64 + (i % 64 + 32) % 64];
    }
    hd_agranda(p2, 64, 64, 3, o2);
    for (int i = 0; i < 128 * 128; i++) {
        ok = ok && abs((int)(o2[i] & 255) - (int)(o[(i / 128 + 64) % 128 * 128 + (i % 128 + 64) % 128] & 255)) <= 2;
    }
    CHECK(ok);

    /* PNG */
    for (int n = 0; n < 30; n++) {
        const uint32_t w = 1 + rnd() % 200, h = 1 + rnd() % 200;
        uint32_t *a = malloc(w * h * 4), W = 0, Hh = 0;
        for (uint32_t i = 0; i < w * h; i++) {
            a[i] = rnd();
        }
        size_t l;
        uint8_t *b = hd_png_hace(a, w, h, &l);
        uint32_t *c = hd_png_lee(b, l, &W, &Hh);
        CHECK(c && W == w && Hh == h && !memcmp(a, c, w * h * 4));
        free(c);
        for (int k = 0; k < 40; k++) { /* dañado: no se cae */
            b[rnd() % l] ^= (uint8_t)rnd();
            free(hd_png_lee(b, rnd() % 4 ? l : rnd() % l, &W, &Hh));
        }
        free(a), free(b);
    }
    const char *ej[] = {"rgb", "rgba", "gris", "paleta"}; /* hechos con otro programa (tests/hd_test.py) */
    for (int k = 0; k < 4; k++) {
        char n[300];
        size_t l, lc;
        uint32_t w = 0, h = 0;
        snprintf(n, sizeof n, "%s/ej_%s.png", dir, ej[k]);
        uint8_t *b = lee(n, &l);
        snprintf(n, sizeof n, "%s/ej_%s.bin", dir, ej[k]);
        uint8_t *c = lee(n, &lc);
        if (!b || !c) {
            continue;
        }
        uint32_t *q = hd_png_lee(b, l, &w, &h);
        CHECK(q && (size_t)w * h * 4 == lc && !memcmp(q, c, lc));
        printf("PNG %s: %ux%u\n", ej[k], w, h);
        free(b), free(c), free(q);
    }

    /* todo junto: agrandada, guardada, y del paquete */
    char n[400];
    HdTex t;
    mkdir(dir, 0777);
    snprintf(n, sizeof n, "%s/1234ABCD/originales/ABCDEF0123456789.png", dir), remove(n);
    snprintf(n, sizeof n, "%s/1234ABCD/hd/ABCDEF0123456789_4x.png", dir), remove(n);
    hd_modo(HD_GUARDA);
    CHECK(!hd_hueco(8, 8)); /* sin juego, nada */
    hd_juego(0x1234ABCD, dir);
    uint32_t *q = hd_hueco(64, 32);
    CHECK(q);
    for (int i = 0; i < 64 * 32; i++) {
        q[i] = 0xFF000000u | (uint32_t)i * 2654435761u >> 9;
    }
    memcpy(px, q, 64 * 32 * 4);
    hd_manda(0xABCDEF0123456789ull, 64, 32, q, 3);
    CHECK(espera(&t) && t.key == 0xABCDEF0123456789ull && t.w == 256 && t.h == 128 && t.mips == 9 && !t.paquete);
    free(t.data);
    snprintf(n, sizeof n, "%s/1234ABCD/originales/ABCDEF0123456789.png", dir);
    size_t l;
    uint32_t w, h;
    uint8_t *b = lee(n, &l);
    uint32_t *c = b ? hd_png_lee(b, l, &w, &h) : NULL;
    CHECK(c && w == 64 && h == 32 && !memcmp(c, px, 64 * 32 * 4));
    free(c);
    snprintf(n, sizeof n, "%s/1234ABCD/hd/ABCDEF0123456789_4x.png", dir);
    CHECK(b && pon(n, b, l));
    free(b);
    hd_juego(0x1234ABCD, dir); /* el paquete se mira al empezar */
    q = hd_hueco(8, 8);
    CHECK(q);
    memset(q, 255, 8 * 8 * 4);
    hd_manda(0xABCDEF0123456789ull, 8, 8, q, 0);
    CHECK(espera(&t) && t.paquete && t.w == 64 && t.h == 32);
    uint32_t bl[16], or[16];
    ver_bloque(t.data, bl);
    for (int i = 0; i < 16; i++) {
        or[i] = px[i / 4 * 64 + i % 4];
    }
    CHECK(error(bl, or, 16) < 60);
    free(t.data);
    /* toda con la misma transparencia: se guarda opaca, y la del paquete la recupera */
    snprintf(n, sizeof n, "%s/1234ABCD/originales/0000000000000077.png", dir), remove(n);
    q = hd_hueco(16, 16);
    for (int i = 0; i < 256; i++) {
        q[i] = (uint32_t)i;
    }
    hd_manda(0x77, 16, 16, q, 0);
    CHECK(espera(&t) && !t.paquete && t.w == 64);
    ver_bloque(t.data, bl);
    CHECK(bl[0] >> 24 <= 1);
    free(t.data);
    b = lee(n, &l);
    c = b ? hd_png_lee(b, l, &w, &h) : NULL;
    CHECK(c && w == 16 && c[200] == (0xFF000000u | 200));
    free(b), free(c);
    for (int k = 0; k < 200; k++) { /* muchas de golpe, y el juego que se cierra en medio */
        q = hd_hueco(32, 32);
        if (!q) {
            break;
        }
        memset(q, k, 32 * 32 * 4);
        hd_manda((uint64_t)k + 1, 32, 32, q, 0);
    }
    hd_juego(0, dir);
    CHECK(!hd_lista(&t) && !hd_hueco(8, 8));
    { /* v0.20.75: con trabajo de sobra, lo ahorrado de una vez y después un sexto del tiempo */
        HdGasto g = {0, 0};
        uint64_t ahora = 5000000000ull, hecho = 0, sin = 0;
        const uint64_t cada = 78000000u, ini = ahora;
        while (ahora - ini < 120000000000ull) {
            ahora += cada, hecho += cada;
            const uint64_t d = hd_reposo(&g, ahora, cada);
            sin += !d && ahora - ini < 4000000000ull;
            ahora += d;
        }
        CHECK(sin >= 38 && hecho < 24500000000ull && hecho > 20000000000ull);
        ahora += 60000000000ull; /* quieto un minuto: otra vez los 3 segundos, no más */
        CHECK(!hd_reposo(&g, ahora, 3000000000ull) && hd_reposo(&g, ahora, cada) == cada * 6);
    }
    HdStats s;
    hd_stats(&s);
    hd_exit();
    printf("%s\n", g_mal ? "MAL" : "texturas HD: todo bien");
    return g_mal != 0;
}
