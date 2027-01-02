/*
 * XboxNX — los fondos de las pantallas (ver fondo.h)
 */
#include "fondo.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "gfx.h"
#include "ui.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_GIF
#define STBI_MAX_DIMENSIONS 12000
#pragma GCC diagnostic ignored "-Wunused-function" /* lo de stb que no se usa: avisa al final del archivo */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "stb_image.h"
#pragma GCC diagnostic pop

#define W UI_W
#define H UI_H
#define BYTES ((size_t)W * H * 4)
#define HZ FONDO_HORIZONTE

/* Lo que no se mueve se calcula una vez: [0] para la biblioteca, [1] más oscuro */
static uint32_t *g_base[2];
static Fondo g_cual = FONDO_N;
static uint32_t *g_img; /* la del usuario, ya a la medida */

static uint32_t azar(uint32_t *s) { return *s = *s * 1103515245u + 12345u, *s >> 8; }

static uint8_t a8(float v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* De un degradado oscuro se ven las franjas: con medio paso de ruido, no. */
static void punto(uint32_t *p, float r, float g, float b, uint32_t *s)
{
    const float n = (float)(azar(s) & 255) / 255.0f;
    *p = RGBA(a8(r + n), a8(g + n), a8(b + n), 255);
}

static float mezcla(float a, float b, float t) { return a + (b - a) * t; }

static void base_ondas(uint32_t *o)
{
    uint32_t s = 7;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            /* casi negro, con una luz verde que sube desde abajo a la izquierda y otra azul a la derecha */
            const float dx = (float)(x - 180) / 900.0f, dy = (float)(y - 760) / 620.0f;
            const float ex = (float)(x - 1240) / 800.0f, ey = (float)(y - 40) / 560.0f;
            float a = 1.0f - sqrtf(dx * dx + dy * dy), b = 1.0f - sqrtf(ex * ex + ey * ey);
            a = a < 0 ? 0 : a * a, b = b < 0 ? 0 : b * b;
            punto(&o[y * W + x], 15 + 8 * a + 6 * b, 17 + 42 * a + 16 * b, 18 + 20 * a + 30 * b, &s);
        }
    }
}

static void mancha(uint32_t *o, int cx, int cy, float r, const float c[3], float fuerza)
{
    for (int y = (int)((float)cy - r); y <= (int)((float)cy + r); y++) {
        for (int x = (int)((float)cx - r); x <= (int)((float)cx + r); x++) {
            if ((unsigned)x >= W || (unsigned)y >= H) {
                continue;
            }
            const float d = sqrtf((float)((x - cx) * (x - cx) + (y - cy) * (y - cy))) / r;
            if (d >= 1) {
                continue;
            }
            const float k = (1 - d) * (1 - d) * fuerza;
            uint32_t *p = &o[y * W + x];
            *p = RGBA(a8((float)(*p & 255) + c[0] * k), a8((float)(*p >> 8 & 255) + c[1] * k), a8((float)(*p >> 16 & 255) + c[2] * k), 255);
        }
    }
}

static void estrellas(uint32_t *o, int n, int y0, int y1, uint32_t s)
{
    static const float blanca[3] = {255, 250, 255};
    for (int i = 0; i < n; i++) {
        const int x = (int)(azar(&s) % W);
        const int y = y0 + (int)(azar(&s) % (unsigned)(y1 - y0)) * (int)(azar(&s) % 100) / 100;
        mancha(o, x, y, i % 8 ? 1.7f : 2.6f, blanca, 0.35f + (float)(azar(&s) % 100) / 130.0f);
    }
}

/* Cuánto se ve el piso de neón a esa altura (%): detrás del título, casi nada */
static int suelo(int y) { return y < 470 ? 100 : y > 520 ? 20 : 100 - (y - 470) * 80 / 50; }

static void base_neon(uint32_t *o)
{
    uint32_t s = 7;
    for (int y = 0; y < H; y++) {
        const float t = y < HZ ? (float)y / HZ : (float)(y - HZ) / (H - HZ);
        const float luz = y < HZ ? (float)(y - HZ + 90) / 90.0f : 1.0f - (float)(y - HZ) / 40.0f, k = luz < 0 ? 0 : luz * luz;
        for (int x = 0; x < W; x++) {
            if (y < HZ) {
                punto(&o[y * W + x], mezcla(10, 58, t) + 120 * k, mezcla(6, 18, t) + 34 * k, mezcla(30, 102, t) + 58 * k, &s);
            } else {
                punto(&o[y * W + x], mezcla(27, 8, t) + 16 * k, mezcla(11, 5, t) + 70 * k, mezcla(58, 21, t) + 80 * k, &s);
            }
        }
    }
    estrellas(o, 150, 92, HZ - 70, 77);
    /* el sol, con sus franjas */
    const int cx = W / 2, cy = HZ + 6, r = 212;
    for (int y = cy - r; y < HZ; y++) {
        const float t = (float)(y - (cy - r)) / (float)r;
        const int franja = t > 0.42f ? (int)(t * (float)r) % 21 : 99;
        if (franja < (int)(t * 12)) {
            continue;
        }
        const float m = sqrtf((float)(r * r - (y - cy) * (y - cy)));
        for (int x = cx - (int)m - 1; x <= cx + (int)m + 1; x++) {
            float cov = m - fabsf((float)(x - cx)) + 0.5f;
            cov = (cov < 0 ? 0 : cov > 1 ? 1 : cov) * 0.9f;
            uint32_t *p = &o[y * W + x];
            *p = RGBA(a8(mezcla((float)(*p & 255), 255, cov)), a8(mezcla((float)(*p >> 8 & 255), mezcla(196, 60, t), cov)),
                      a8(mezcla((float)(*p >> 16 & 255), mezcla(92, 160, t), cov)), 255);
        }
    }
    /* las líneas que se alejan */
    for (int y = HZ; y < H; y++) {
        const int lejos = y - HZ;
        const float a = (float)((26 + lejos / 5) * suelo(y)) / 25500.0f;
        for (int k = -40; k <= 40; k++) {
            const float x = (float)W / 2 + (float)k * (26.0f + (float)lejos * 0.9f);
            for (int q = 0; q < 2; q++) { /* repartida en dos puntos: sin escalones */
                const int xi = (int)floorf(x) + q;
                const float c = a * (q ? x - floorf(x) : 1 - x + floorf(x));
                if ((unsigned)xi < W) {
                    uint32_t *p = &o[y * W + xi];
                    *p = RGBA(a8(mezcla((float)(*p & 255), 77, c)), a8(mezcla((float)(*p >> 8 & 255), 227, c)), a8(mezcla((float)(*p >> 16 & 255), 245, c)), 255);
                }
            }
        }
    }
}

static void base_aurora(uint32_t *o)
{
    uint32_t s = 11;
    for (int y = 0; y < H; y++) {
        const float t = (float)y / H;
        for (int x = 0; x < W; x++) {
            punto(&o[y * W + x], mezcla(4, 10, t), mezcla(8, 34, t), mezcla(24, 46, t), &s);
        }
    }
    estrellas(o, 190, 4, 520, 5);
    /* dos cerros, el de atrás más claro */
    for (int capa = 0; capa < 2; capa++) {
        for (int x = 0; x < W; x++) {
            const float u = (float)x;
            const float alto = capa ? 78 + 34 * sinf(u * 0.0061f + 1.1f) + 17 * sinf(u * 0.017f) + 5 * sinf(u * 0.061f)
                                    : 128 + 40 * sinf(u * 0.0043f + 4.0f) + 22 * sinf(u * 0.0113f + 2.0f) + 6 * sinf(u * 0.043f);
            for (int y = H - (int)alto; y < H; y++) {
                o[y * W + x] = capa ? HEX(0x04090E) : HEX(0x081620);
            }
        }
    }
}

/* ---- lo que se mueve ---- */

/* Una cinta de luz que se suma al fondo: en cada columna (de dos puntos de ancho)
 * empieza en y0 y se va apagando en largo filas, hacia abajo o hacia arriba. */
#define MW (W / 2)
#define MH (H / 2)
typedef struct Cinta {
    int16_t y0[MW];
    uint8_t fuerza[MW];
    int largo;
    bool sube;
    uint16_t luz[3][MH]; /* por distancia al borde, en 1/16 de paso */
} Cinta;

static void cintas(uint32_t *px, int stride, const Cinta *c, int n)
{
    static const uint8_t trama[4] = {1, 9, 13, 5};
    int ya = MH, yb = 0;
    for (int i = 0; i < n; i++) {
        for (int x = 0; x < MW; x += 4) {
            const int a = c[i].sube ? c[i].y0[x] - c[i].largo : c[i].y0[x], b = a + c[i].largo;
            ya = a < ya ? a : ya;
            yb = b > yb ? b : yb;
        }
    }
    ya = ya < 2 ? 0 : ya - 2, yb = yb > MH - 2 ? MH : yb + 2;
    for (int y = ya; y < yb; y++) {
        uint32_t suma[MW][3];
        memset(suma, 0, sizeof(suma));
        for (int i = 0; i < n; i++) {
            const Cinta *k = &c[i];
            for (int x = 0; x < MW; x++) {
                const int d = k->sube ? k->y0[x] - y : y - k->y0[x];
                if ((unsigned)d < (unsigned)k->largo) {
                    const uint32_t f = k->fuerza[x];
                    suma[x][0] += k->luz[0][d] * f >> 8, suma[x][1] += k->luz[1][d] * f >> 8, suma[x][2] += k->luz[2][d] * f >> 8;
                }
            }
        }
        for (int q = 0; q < 2; q++) {
            uint32_t *p = px + (size_t)(y * 2 + q) * (size_t)stride;
            for (int x = 0; x < W; x++) {
                const uint32_t *u = suma[x >> 1];
                if (!(u[0] | u[1] | u[2])) {
                    continue;
                }
                const uint32_t t = trama[q * 2 + (x & 1)];
                uint32_t r = (p[x] & 255) + ((u[0] + t) >> 4), g = (p[x] >> 8 & 255) + ((u[1] + t) >> 4), b = (p[x] >> 16 & 255) + ((u[2] + t) >> 4);
                p[x] = RGBA(r > 255 ? 255 : r, g > 255 ? 255 : g, b > 255 ? 255 : b, 255);
            }
        }
    }
}

static Cinta g_c[3];

static void mueve_ondas(uint32_t *px, int stride, float t)
{
    static const float color[3][3] = {{46, 125, 50}, {34, 104, 92}, {88, 160, 84}};
    static const float pos[3] = {214, 246, 272}, k1[3] = {0.0094f, 0.0121f, 0.0078f}, k2[3] = {0.021f, 0.017f, 0.026f}, v[3] = {0.24f, -0.31f, 0.39f};
    for (int i = 0; i < 3; i++) {
        Cinta *c = &g_c[i];
        c->largo = 104, c->sube = false;
        for (int d = 0; d < c->largo; d++) {
            const float u = 1.0f - (float)d / (float)c->largo, a = 0.27f * u * u + (d < 1 ? 0.22f : 0);
            for (int q = 0; q < 3; q++) {
                c->luz[q][d] = (uint16_t)(color[i][q] * a * 16);
            }
        }
        for (int x = 0; x < MW; x++) {
            const float u = (float)x;
            c->y0[x] = (int16_t)(pos[i] + 24 * sinf(u * k1[i] + t * v[i] + (float)i * 2) + 9 * sinf(u * k2[i] - t * v[i] * 1.7f));
            c->fuerza[x] = (uint8_t)(190 + 60 * sinf(u * 0.006f + t * 0.5f + (float)i));
        }
    }
    cintas(px, stride, g_c, 3);
}

static void mueve_aurora(uint32_t *px, int stride, float t)
{
    static const float pos[3] = {196, 232, 168}, k1[3] = {0.0082f, 0.0064f, 0.0105f}, v[3] = {0.16f, -0.12f, 0.21f};
    for (int i = 0; i < 3; i++) {
        Cinta *c = &g_c[i];
        c->largo = 136 - 14 * i, c->sube = true;
        for (int d = 0; d < c->largo; d++) { /* verde abajo, violeta arriba; el borde de abajo, suave */
            const float u = (float)d / (float)c->largo, a = (d < 7 ? (float)(d + 1) / 8 : 1) * (1 - u) * (1 - u) * 0.62f;
            c->luz[0][d] = (uint16_t)(mezcla(40, 150, u) * a * 16);
            c->luz[1][d] = (uint16_t)(mezcla(235, 60, u) * a * 16);
            c->luz[2][d] = (uint16_t)(mezcla(150, 235, u) * a * 16);
        }
        for (int x = 0; x < MW; x++) {
            const float u = (float)x, f = (float)i * 2.3f;
            c->y0[x] = (int16_t)(pos[i] + 26 * sinf(u * k1[i] + t * v[i] + f) + 9 * sinf(u * 0.023f - t * 0.27f + f));
            /* los pliegues de la cortina */
            const float a = sinf(u * 0.009f - t * 0.19f + f), b = sinf(u * 0.071f + t * 0.55f + 3 * sinf(u * 0.011f + f)), g = a * 0.5f + 0.5f;
            c->fuerza[x] = a8(255 * g * g * (0.72f + 0.28f * b));
        }
    }
    cintas(px, stride, g_c, 3);
}

static void mueve_neon(float t)
{
    /* el piso viene hacia uno */
    const float paso = t * 0.55f - floorf(t * 0.55f);
    for (int i = 0; i < 22; i++) {
        const float z = (float)i + 1.0f - paso;
        const int y = HZ + (int)(390.0f / (z * 1.05f));
        if (y > HZ + 1 && y < H) {
            const float cerca = z > 18 ? (22 - z) / 4 : 1;
            gfx_rect(0, y, W, y > 560 ? 2 : 1, WITH_ALPHA(HEX(0x4DE3F5), (unsigned)((float)(90 * suelo(y) / 100) * (cerca < 0 ? 0 : cerca))));
        }
    }
    gfx_rect(0, HZ, W, 2, WITH_ALPHA(HEX(0xFFB0E0), 200));
    uint32_t s = 4242;
    for (int i = 0; i < 26; i++) { /* estrellas que parpadean */
        const int x = (int)(azar(&s) % W), y = 96 + (int)(azar(&s) % (HZ - 190));
        if ((x - W / 2) * (x - W / 2) + (y - HZ) * (y - HZ) < 222 * 222) {
            continue; /* delante del sol, no */
        }
        const float f = sinf(t * (1.1f + (float)(i % 7) * 0.23f) + (float)i * 1.7f);
        if (f > 0) {
            const unsigned a = (unsigned)(f * f * 190);
            gfx_circle(x, y, 2, WITH_ALPHA(HEX(0xFFFFFF), a));
            gfx_rect(x - 5, y, 11, 1, WITH_ALPHA(HEX(0xFFFFFF), a / 3));
            gfx_rect(x, y - 5, 1, 11, WITH_ALPHA(HEX(0xFFFFFF), a / 3));
        }
    }
    /* una fugaz cada nueve segundos, cada vez por otro lado */
    const float ciclo = t / 9.0f, f = (ciclo - floorf(ciclo)) * 9.0f;
    if (f < 0.9f) {
        uint32_t q = (uint32_t)ciclo * 7919u + 17u;
        const float x0 = (float)(120 + azar(&q) % 800), y0 = (float)(96 + azar(&q) % 60), e = f / 0.9f;
        for (int i = 0; i < 90; i++) {
            const float u = e - (float)i * 0.0032f;
            if (u > 0) {
                const float brillo = (1 - (float)i / 90) * (e > 0.7f ? (1 - e) / 0.3f : 1);
                gfx_circle((int)(x0 + u * 380), (int)(y0 + u * 128), i < 4 ? 2 : 1, WITH_ALPHA(HEX(0xFFFFFF), (unsigned)(brillo * 210)));
            }
        }
    }
}

/* ---- la imagen del usuario ---- */

bool fondo_nombre(const char *n)
{
    const char *p = strrchr(n, '.');
    return n[0] != '.' && p && (!strcasecmp(p, ".jpg") || !strcasecmp(p, ".jpeg") || !strcasecmp(p, ".png") || !strcasecmp(p, ".bmp"));
}

/* Cómo estaba girado el teléfono (Exif), de 1 a 8: lo que guarda es la foto acostada y este número */
static int exif_giro(const uint8_t *b, size_t n)
{
    for (size_t i = 2; i + 10 < n && b[0] == 0xFF && b[1] == 0xD8 && b[i] == 0xFF && b[i + 1] != 0xDA;) {
        const size_t l = (size_t)b[i + 2] << 8 | b[i + 3];
        if (b[i + 1] == 0xE1 && l >= 16 && i + 2 + l <= n && !memcmp(b + i + 4, "Exif\0\0", 6)) {
            const uint8_t *t = b + i + 10;
            const size_t m = l - 8;
            const bool le = t[0] == 'I';
#define E16(o) (le ? (unsigned)(t[o] | t[(o) + 1] << 8) : (unsigned)(t[o] << 8 | t[(o) + 1]))
#define E32(o) (le ? (uint32_t)E16(o) | (uint32_t)E16((o) + 2) << 16 : (uint32_t)E16(o) << 16 | (uint32_t)E16((o) + 2))
            const size_t d = m >= 8 ? E32(4) : m;
            const unsigned c = d + 2 <= m ? E16(d) : 0;
            for (unsigned k = 0; k < c && d + 2 + 12 * ((size_t)k + 1) <= m; k++) {
                const size_t e = d + 2 + 12 * (size_t)k;
                if (E16(e) == 0x112) {
                    const unsigned g = E16(e + 8);
                    return g >= 1 && g <= 8 ? (int)g : 1;
                }
            }
#undef E16
#undef E32
            return 1;
        }
        i += 2 + l;
    }
    return 1;
}

bool fondo_lee(const uint8_t *archivo, size_t n)
{
    int w, h, c;
    if (!n || n > 64u << 20 || !stbi_info_from_memory(archivo, (int)n, &w, &h, &c) || w < 8 || h < 8 || (uint64_t)w * (uint64_t)h > 80000000u) {
        return false;
    }
    uint8_t *px = stbi_load_from_memory(archivo, (int)n, &w, &h, &c, 3);
    uint32_t *o = px ? malloc(BYTES) : NULL;
    if (!o) {
        stbi_image_free(px);
        return false;
    }
    const int giro = exif_giro(archivo, n);
    const int vw = giro >= 5 ? h : w, vh = giro >= 5 ? w : h; /* derecha */
    /* que llene la pantalla; lo que sobre, fuera por igual de los dos lados */
    const float e = (float)vw / W < (float)vh / H ? (float)vw / W : (float)vh / H;
    const float ox = ((float)vw - e * W) / 2, oy = ((float)vh - e * H) / 2;
    const int m = e > 4 ? 4 : e > 1 ? (int)ceilf(e) : 1; /* de una foto grande, el promedio de m x m puntos */
    for (int y = 0; y < H; y++) {
        /* arriba y abajo, donde están los letreros, más oscuro */
        const float borde = y < 110 ? 1 - (float)y / 110 : y > H - 110 ? 1 - (float)(H - y) / 110 : 0, luz = 0.74f - 0.34f * borde;
        for (int x = 0; x < W; x++) {
            float s[3] = {0, 0, 0};
            for (int j = 0; j < m * m; j++) {
                float fx = ox + ((float)x + ((float)(j % m) + 0.5f) / (float)m) * e - 0.5f, fy = oy + ((float)y + ((float)(j / m) + 0.5f) / (float)m) * e - 0.5f;
                fx = fx < 0 ? 0 : fx > (float)vw - 1 ? (float)vw - 1 : fx, fy = fy < 0 ? 0 : fy > (float)vh - 1 ? (float)vh - 1 : fy;
                const int ix = (int)fx, iy = (int)fy;
                const float ax = fx - (float)ix, ay = fy - (float)iy;
                for (int q = 0; q < 4; q++) {
                    int ux = ix + (q & 1), uy = iy + (q >> 1), t;
                    ux = ux >= vw ? vw - 1 : ux, uy = uy >= vh ? vh - 1 : uy;
                    switch (giro) { /* del derecho a como está en el archivo */
                    case 2: ux = w - 1 - ux; break;
                    case 3: ux = w - 1 - ux, uy = h - 1 - uy; break;
                    case 4: uy = h - 1 - uy; break;
                    case 5: t = ux, ux = uy, uy = t; break;
                    case 6: t = ux, ux = uy, uy = h - 1 - t; break;
                    case 7: t = ux, ux = w - 1 - uy, uy = h - 1 - t; break;
                    case 8: t = ux, ux = w - 1 - uy, uy = t; break;
                    default: break;
                    }
                    const float k = (q & 1 ? ax : 1 - ax) * (q >> 1 ? ay : 1 - ay);
                    const uint8_t *p = px + ((size_t)uy * (size_t)w + (size_t)ux) * 3;
                    s[0] += k * p[0], s[1] += k * p[1], s[2] += k * p[2];
                }
            }
            const float k = luz / (float)(m * m);
            o[y * W + x] = RGBA(a8(s[0] * k + 0.5f), a8(s[1] * k + 0.5f), a8(s[2] * k + 0.5f), 255);
        }
    }
    stbi_image_free(px);
    free(g_img);
    g_img = o;
    if (g_cual == FONDO_IMAGEN) {
        g_cual = FONDO_N;
    }
    return true;
}

bool fondo_hay(void) { return g_img != NULL; }

#define MARCA 0x32444E46u /* "FND2" */

bool fondo_abre(const char *ruta, const char *cache)
{
    struct stat st;
    if (stat(ruta, &st) != 0 || st.st_size <= 0 || st.st_size > 64 << 20) {
        return false;
    }
    uint32_t nom = 2166136261u;
    for (const char *p = ruta; *p; p++) {
        nom = (nom ^ (uint8_t)*p) * 16777619u;
    }
    const uint32_t cab[4] = {MARCA, nom, (uint32_t)st.st_size, (uint32_t)st.st_mtime};
    FILE *f = cache ? fopen(cache, "rb") : NULL;
    if (f) {
        uint32_t c[4];
        uint32_t *o = malloc(BYTES);
        bool ok = o && fread(c, 1, sizeof(c), f) == sizeof(c) && !memcmp(c, cab, sizeof(c)) && fread(o, 1, BYTES, f) == BYTES;
        fclose(f);
        if (ok) {
            free(g_img);
            g_img = o;
            g_cual = g_cual == FONDO_IMAGEN ? FONDO_N : g_cual;
            return true;
        }
        free(o);
    }
    f = fopen(ruta, "rb");
    uint8_t *b = f ? malloc((size_t)st.st_size) : NULL;
    bool ok = b && fread(b, 1, (size_t)st.st_size, f) == (size_t)st.st_size && fondo_lee(b, (size_t)st.st_size);
    free(b);
    if (f) {
        fclose(f);
    }
    if (ok && cache && (f = fopen(cache, "wb"))) {
        bool bien = fwrite(cab, 1, sizeof(cab), f) == sizeof(cab) && fwrite(g_img, 1, BYTES, f) == BYTES;
        bien = fclose(f) == 0 && bien;
        if (!bien) {
            remove(cache);
        }
    }
    return ok;
}

/* ---- */

static void prepara(Fondo f)
{
    g_cual = FONDO_N;
    for (int i = 0; i < 2; i++) {
        if (!g_base[i] && !(g_base[i] = malloc(BYTES))) {
            return;
        }
    }
    switch (f) {
    case FONDO_ONDAS: base_ondas(g_base[0]); break;
    case FONDO_NEON: base_neon(g_base[0]); break;
    case FONDO_AURORA: base_aurora(g_base[0]); break;
    default: memcpy(g_base[0], g_img, BYTES); break;
    }
    const uint32_t k = f == FONDO_ONDAS ? 210 : 95; /* de 256 */
    for (size_t i = 0; i < (size_t)W * H; i++) {
        const uint32_t p = g_base[0][i];
        g_base[1][i] = ((p & 0xFF00FF) * k >> 8 & 0xFF00FF) | ((p & 0xFF00) * k >> 8 & 0xFF00) | 0xFF000000u;
    }
    g_cual = f;
}

void fondo_dibuja(Fondo f, uint32_t ms, bool aparte, uint32_t liso)
{
    const Gfx *g = gfx_get();
    if (f >= FONDO_N || (f == FONDO_IMAGEN && !g_img)) {
        f = FONDO_LISO;
    }
    if (f != FONDO_LISO && f != g_cual) {
        prepara(f);
    }
    if (f == FONDO_LISO || g_cual != f || g->w != W || g->h != H) {
        gfx_clear(liso);
        return;
    }
    for (int y = 0; y < H; y++) {
        memcpy(g->px + (size_t)y * (size_t)g->stride, g_base[aparte] + (size_t)y * W, W * 4);
    }
    if (aparte) {
        return;
    }
    const float t = (float)(ms % 3600000u) / 1000.0f + 4.0f;
    if (f == FONDO_ONDAS) {
        mueve_ondas(g->px, g->stride, t);
    } else if (f == FONDO_AURORA) {
        mueve_aurora(g->px, g->stride, t);
    } else if (f == FONDO_NEON) {
        mueve_neon(t);
    }
}
