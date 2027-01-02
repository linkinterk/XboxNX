/* XboxNX — texturas HD (ver hd.h). */
#include "hd.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "prof.h"

#pragma GCC optimize("O3")

#ifdef __SWITCH__
#include <switch.h>
typedef Mutex HMutex;
typedef CondVar HCond;
#define hm_init(m) mutexInit(m)
#define hm_lock(m) mutexLock(m)
#define hm_unlock(m) mutexUnlock(m)
#define hc_init(c) condvarInit(c)
#define hc_wait(c, m) condvarWait(c, m)
#define hc_signal(c) condvarWakeOne(c)
#else
#include <pthread.h>
typedef pthread_mutex_t HMutex;
typedef pthread_cond_t HCond;
#define hm_init(m) pthread_mutex_init(m, NULL)
#define hm_lock(m) pthread_mutex_lock(m)
#define hm_unlock(m) pthread_mutex_unlock(m)
#define hc_init(c) pthread_cond_init(c, NULL)
#define hc_wait(c, m) pthread_cond_wait(c, m)
#define hc_signal(c) pthread_cond_signal(c)
#endif

#define HD_CARPETA "sdmc:/switch/XboxNX/texturas"
#define HD_MAX 1024u /* más grandes no: la memoria de la gráfica es la del juego */

/* ------------------------------------------------------------ agrandar
 *
 * Cada punto nuevo sale de los 12 de alrededor, con un filtro que se estira a lo
 * largo del borde que pasa por ahí y se angosta a lo ancho: los bordes salen lisos y
 * no en escalera ni borrosos. La idea es la de EASU (FidelityFX FSR 1 de AMD, MIT),
 * hecha aquí para el procesador y para texturas que se repiten. Después, un realce
 * que no se pasa del más claro ni del más oscuro de sus vecinos. */
typedef float Px __attribute__((vector_size(16))); /* azul, verde, rojo, transparencia */
typedef int32_t Ix __attribute__((vector_size(16)));
enum { AZ, VE, RO, AL };

static inline Px px_de(uint32_t v) { return (Px){(float)(v & 255), (float)(v >> 8 & 255), (float)(v >> 16 & 255), (float)(v >> 24)}; }
static inline Px menor(Px a, Px b)
{
    const Ix m = a < b;
    return (Px)((m & (Ix)a) | (~m & (Ix)b));
}
static inline Px mayor(Px a, Px b)
{
    const Ix m = a > b;
    return (Px)((m & (Ix)a) | (~m & (Ix)b));
}
static inline Px todos(float v) { return (Px){v, v, v, v}; }
static inline uint32_t px_a(Px p)
{
    const Ix v = __builtin_convertvector(menor(mayor(p, todos(0)), todos(255)) + 0.5f, Ix);
    return (uint32_t)v[AL] << 24 | (uint32_t)v[RO] << 16 | (uint32_t)v[VE] << 8 | (uint32_t)v[AZ];
}

static inline int vuelta(int v, int n, bool rep)
{
    if (rep) {
        v %= n;
        return v < 0 ? v + n : v;
    }
    return v < 0 ? 0 : v >= n ? n - 1 : v;
}

typedef struct {
    float dx, dy, len, rug; /* la pendiente en cada punto, cuánto parece un borde, y cuánto de rugoso es ahí */
} Pend;

/* -1..1, siempre el mismo para el mismo punto */
static inline float ruido(uint32_t x, uint32_t y)
{
    uint32_t h = x * 0x9E3779B1u ^ y * 0x85EBCA77u;
    h = (h ^ h >> 15) * 0x2C1B3C6Du;
    h = (h ^ h >> 12) * 0x297A2D39u;
    return (float)(int32_t)(h ^ h >> 15) * (1.0f / 2147483648.0f);
}

void hd_agranda(const uint32_t *px, uint32_t w, uint32_t h, unsigned rep, uint32_t *out)
{
    const int W = (int)w, H = (int)h, PW = W + 6; /* con 3 puntos de más por lado: sin mirar los bordes */
    Px *p = malloc(sizeof(Px) * (size_t)PW * (size_t)(H + 6));
    Pend *g = malloc(sizeof(Pend) * (size_t)PW * (size_t)(H + 6));
    Px *o = malloc(sizeof(Px) * (size_t)(2 * W + 2) * (size_t)(2 * H + 2));
    float *ru = calloc((size_t)PW * (size_t)(H + 6), sizeof(float));
    if (!p || !g || !o || !ru) {
        free(p), free(g), free(o), free(ru);
        for (int y = 0; y < 2 * H; y++) { /* sin memoria: repetido */
            for (int x = 0; x < 2 * W; x++) {
                out[y * 2 * W + x] = px[y / 2 * W + x / 2];
            }
        }
        return;
    }
    for (int y = -3; y < H + 3; y++) {
        for (int x = -3; x < W + 3; x++) {
            p[(y + 3) * PW + x + 3] = px_de(px[vuelta(y, H, rep & 2u) * W + vuelta(x, W, rep & 1u)]);
        }
    }
    /* la pendiente: con la luz (y la transparencia: el filo de una reja también es un borde) */
    for (int y = 1; y < H + 5; y++) {
        for (int x = 1; x < PW - 1; x++) {
            const Px *c = &p[y * PW + x];
#define LUZ(q) ((*(q))[RO] * 0.5f + (*(q))[VE] + (*(q))[AZ] * 0.25f + (*(q))[AL] * 0.5f)
            const float l = LUZ(c - 1), r = LUZ(c + 1), u = LUZ(c - PW), d = LUZ(c + PW), m = LUZ(c);
#undef LUZ
            const float dx = r - l, dy = d - u;
            /* 1: un escalón limpio; cerca de 0: una raya fina o ruido */
            float mx = fmaxf(fabsf(r - m), fabsf(m - l)), my = fmaxf(fabsf(d - m), fabsf(m - u));
            float sx = mx > 0 ? fabsf(dx) / mx : 0, sy = my > 0 ? fabsf(dy) / my : 0;
            sx = sx > 1 ? 1 : sx, sy = sy > 1 ? 1 : sy;
            /* el ruido de un concreto o de la tela no es un borde: si lo siguiera, saldrían manchas de acuarela */
            float f = (sqrtf(dx * dx + dy * dy) - 40.0f) * (1.0f / 90.0f);
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            g[y * PW + x] = (Pend){dx, dy, (sx * sx + sy * sy) * f, fabsf(l + r + u + d - 4 * m) * 0.25f};
        }
    }
    /* lo rugoso: que lo sea para todos lados. Junto a un borde, en alguna de las filas o de
     * las columnas de 3 hay un punto liso, y los menores dan cero. */
    for (int y = 2; y < H + 4; y++) {
        for (int x = 2; x < PW - 2; x++) {
            float fi = 0, co = 0;
            for (int k = -1; k < 2; k++) {
                const Pend *q = &g[(y + k) * PW + x], *c = &g[y * PW + x + k];
                fi += fminf(q[-1].rug, fminf(q[0].rug, q[1].rug));
                co += fminf(c[-PW].rug, fminf(c[0].rug, c[PW].rug));
            }
            ru[y * PW + x] = fmaxf(fminf(fminf(fi, co) * 0.8f, 26.0f) - 2.2f, 0.0f); /* un degradado no es rugoso */
        }
    }
    for (int Y = -1; Y < 2 * H + 1; Y++) {
        /* el punto nuevo cae a 1/4 o a 3/4 entre dos de los viejos */
        const float fy = (Y & 1) ? 0.25f : 0.75f;
        const int y0 = ((Y + 1) >> 1) - 1;
        for (int X = -1; X < 2 * W + 1; X++) {
            const float fx = (X & 1) ? 0.25f : 0.75f;
            const int x0 = ((X + 1) >> 1) - 1;
            const Px *c = &p[(y0 + 3) * PW + x0 + 3];
            const Pend *e = &g[(y0 + 3) * PW + x0 + 3];
            const float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
            float dx = e[0].dx * w00 + e[1].dx * w10 + e[PW].dx * w01 + e[PW + 1].dx * w11;
            float dy = e[0].dy * w00 + e[1].dy * w10 + e[PW].dy * w01 + e[PW + 1].dy * w11;
            float len = e[0].len * w00 + e[1].len * w10 + e[PW].len * w01 + e[PW + 1].len * w11;
            float d2 = dx * dx + dy * dy;
            if (d2 < 16.0f) { /* liso: sin dirección */
                dx = 1, dy = 0, len = 0;
            } else {
                const float k = 1.0f / sqrtf(d2);
                dx *= k, dy *= k;
            }
            len *= 0.5f;
            len *= len;
            const float ax = fabsf(dx), ay = fabsf(dy);
            const float st = 1.0f / (ax > ay ? ax : ay);     /* de 1 (recto) a 1.41 (en diagonal) */
            const float ex = 1.0f + (st - 1.0f) * len, ey = 1.0f - 0.5f * len; /* a lo ancho y a lo largo del borde */
            const float lob = 0.5f - 0.29f * len;            /* menos ondas cuanto más borde */
            const float clp = 1.0f / lob;
            /* los 12 pesos, de a 4 */
            static const Px k_x[3] = {{0, 1, -1, 0}, {1, 2, -1, 0}, {1, 2, 0, 1}}, k_y[3] = {{-1, -1, 0, 0}, {0, 0, 1, 1}, {1, 1, 2, 2}};
            Px pw[3], sw = {0, 0, 0, 0};
            for (int t = 0; t < 3; t++) {
                const Px ox = k_x[t] - fx, oy = k_y[t] - fy;
                const Px vx = (ox * dx + oy * dy) * ex, vy = (oy * dx - ox * dy) * ey;
                const Px q = menor(vx * vx + vy * vy, todos(clp));
                Px wb = 0.4f * q - 1.0f, wa = lob * q - 1.0f;
                wb = 1.5625f * wb * wb - 0.5625f;
                pw[t] = wb * wa * wa;
                sw += pw[t];
            }
            const float su = sw[0] + sw[1] + sw[2] + sw[3], inv = su > 1e-4f || su < -1e-4f ? 1.0f / su : 0.0f;
            const Px *u = c - PW, *d = c + PW, *dd = d + PW;
            Px s = u[0] * pw[0][0] + u[1] * pw[0][1] + c[-1] * pw[0][2] + c[0] * pw[0][3] + c[1] * pw[1][0] + c[2] * pw[1][1] +
                   d[-1] * pw[1][2] + d[0] * pw[1][3] + d[1] * pw[2][0] + d[2] * pw[2][1] + dd[0] * pw[2][2] + dd[1] * pw[2][3];
            /* sin pasarse de los cuatro de al lado */
            s = menor(mayor(s * inv, menor(menor(c[0], c[1]), menor(d[0], d[1]))), mayor(mayor(c[0], c[1]), mayor(d[0], d[1])));
            /* en lo rugoso, un grano tan fuerte como el que ya tiene: el detalle que falta a este tamaño */
            const float *z = &ru[(y0 + 3) * PW + x0 + 3];
            const float rg = (z[0] * w00 + z[1] * w10 + z[PW] * w01 + z[PW + 1] * w11) * (0.8f - 0.8f * len); /* en un borde de verdad, nada */
            if (rg > 0) {
                const uint32_t gx = (uint32_t)vuelta(X, 2 * W, true), gy = (uint32_t)vuelta(Y, 2 * H, true);
                const float n = (ruido(gx, gy) * 0.75f + ruido(gx >> 1, (gy >> 1) + 7919u) * 0.45f) * rg;
                s += (Px){n, n, n, 0};
            }
            o[(Y + 1) * (2 * W + 2) + X + 1] = s;
        }
    }
    /* el realce */
    const int OW = 2 * W + 2;
    for (int y = 0; y < 2 * H; y++) {
        for (int x = 0; x < 2 * W; x++) {
            const Px *c = &o[(y + 1) * OW + x + 1], l = c[-1], r = c[1], u = c[-OW], d = c[OW];
            const Px lo = menor(*c, menor(menor(l, r), menor(u, d))), hi = mayor(*c, mayor(mayor(l, r), mayor(u, d)));
            /* fuerte donde hay lugar, nada donde ya hay un contraste grande (como CAS, MIT) */
            float amp = hi[VE] > 1 ? fminf(lo[VE], 255.0f - hi[VE]) / hi[VE] : 0;
            amp = sqrtf(amp < 0 ? 0 : amp > 1 ? 1 : amp) * 0.17f;
            Px q = menor(mayor((*c - (l + r + u + d) * amp) * (1.0f / (1.0f - 4.0f * amp)), lo), hi);
            q[AL] = (*c)[AL];
            out[y * 2 * W + x] = px_a(q);
        }
    }
    free(p), free(g), free(o), free(ru);
}

/* ------------------------------------------------------------ BC7, modo 6
 *
 * 16 bytes cada 4x4: dos colores de 7 bits más uno común, y cada punto, uno de 16
 * pasos entre los dos. Es el modo de los degradados y de la transparencia; los otros
 * siete ganan poco en texturas agrandadas, y buscarlos cuesta cien veces más. */
static const uint8_t k_peso[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

/* una punta (0..255, cada canal) a 7 bits + p; da también cómo queda */
static void punta(Px e, bool opaco, uint8_t q[4], unsigned *p, int r[4])
{
    float mejor = 1e30f;
    for (unsigned b = opaco ? 1 : 0; b < 2; b++) {
        const Px t = menor(mayor((e - (float)b) * 0.5f + 0.5f, todos(0)), todos(127));
        const Ix i = __builtin_convertvector(t, Ix), v = i * 2 + (int)b;
        const Px d = __builtin_convertvector(v, Px) - e, d2 = d * d;
        const float err = d2[0] + d2[1] + d2[2] + d2[3];
        if (err < mejor) {
            mejor = err, *p = b;
            for (int k = 0; k < 4; k++) {
                q[k] = (uint8_t)i[k], r[k] = v[k];
            }
        }
    }
}

static uint32_t elige(const Ix v[16], const int a[4], const int b[4], uint8_t idx[16])
{
    Ix pal[16], A, D;
    for (int k = 0; k < 4; k++) {
        A[k] = a[k], D[k] = b[k] - a[k];
    }
    const Px Af = __builtin_convertvector(A, Px), Df = __builtin_convertvector(D, Px), d2 = Df * Df;
    const float dd = d2[0] + d2[1] + d2[2] + d2[3], inv = dd > 0 ? 15.0f / dd : 0;
    for (int i = 0; i < 16; i++) {
        pal[i] = (A * 64 + D * k_peso[i] + 32) >> 6;
    }
    Ix err = {0, 0, 0, 0};
    for (int n = 0; n < 16; n++) {
        const Px t = (__builtin_convertvector(v[n], Px) - Af) * Df;
        const float p = (t[0] + t[1] + t[2] + t[3]) * inv + 0.5f;
        const int i = p <= 0 ? 0 : p >= 15 ? 15 : (int)p;
        const Ix e = v[n] - pal[i];
        err += e * e;
        idx[n] = (uint8_t)i;
    }
    return (uint32_t)(err[0] + err[1] + err[2] + err[3]);
}

static inline float suma(Px p) { return p[0] + p[1] + p[2] + p[3]; }

void hd_bc7_bloque(const uint32_t px[16], uint8_t out[16])
{
    Ix v[16]; /* rojo, verde, azul, transparencia */
    Px f[16], m = {0, 0, 0, 0}, mn = todos(255), mx = todos(0);
    for (int n = 0; n < 16; n++) {
        v[n] = (Ix){(int)(px[n] >> 16 & 255), (int)(px[n] >> 8 & 255), (int)(px[n] & 255), (int)(px[n] >> 24)};
        f[n] = __builtin_convertvector(v[n], Px);
        mn = menor(mn, f[n]), mx = mayor(mx, f[n]);
        m += f[n];
    }
    m *= 1.0f / 16;
    const bool opaco = mn[3] == 255;
    /* el eje: la dirección en que más cambian (potencias sobre la covarianza) */
    Px cv[4] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}, ej = mx - mn;
    for (int n = 0; n < 16; n++) {
        const Px d = f[n] - m;
        cv[0] += d * d[0], cv[1] += d * d[1], cv[2] += d * d[2], cv[3] += d * d[3];
    }
    /* el signo de cada canal, por el que más cambia */
    int gr = 0;
    for (int k = 1; k < 4; k++) {
        gr = ej[k] > ej[gr] ? k : gr;
    }
    for (int k = 0; k < 4; k++) {
        ej[k] = cv[gr][k] < 0 ? -ej[k] : ej[k];
    }
    for (int it = 0; it < 4; it++) {
        const Px t = cv[0] * ej[0] + cv[1] * ej[1] + cv[2] * ej[2] + cv[3] * ej[3], a = mayor(t, -t);
        const float s = fmaxf(fmaxf(a[0], a[1]), fmaxf(a[2], a[3]));
        if (s < 1e-6f) {
            break;
        }
        ej = t * (1.0f / s);
    }
    const float ee = suma(ej * ej);
    float lo = 1e30f, hi = -1e30f;
    for (int n = 0; n < 16; n++) {
        const float t = suma((f[n] - m) * ej);
        lo = t < lo ? t : lo, hi = t > hi ? t : hi;
    }
    const Px cero = todos(0), lleno = todos(255);
    Px e0 = m, e1 = m;
    if (ee > 0) {
        e0 = menor(mayor(m + ej * (lo / ee), cero), lleno), e1 = menor(mayor(m + ej * (hi / ee), cero), lleno);
    }
    uint8_t qa[4], qb[4], idx[16], ma[4], mb[4], mi[16];
    unsigned pa = 0, pb = 0, mpa = 0, mpb = 0;
    uint32_t mejor = ~0u;
    for (int vez = 0; vez < 2; vez++) {
        int ra[4] = {0}, rb[4] = {0};
        punta(e0, opaco, qa, &pa, ra);
        punta(e1, opaco, qb, &pb, rb);
        const uint32_t err = elige(v, ra, rb, idx);
        if (err < mejor) {
            mejor = err, mpa = pa, mpb = pb;
            memcpy(ma, qa, 4), memcpy(mb, qb, 4), memcpy(mi, idx, 16);
        }
        if (vez || err < 32) { /* ya está a menos de un paso */
            break;
        }
        /* las puntas que mejor van con esos pasos (mínimos cuadrados) */
        float aa = 0, ab = 0, bb = 0;
        Px xa = cero, xb = cero;
        for (int n = 0; n < 16; n++) {
            const float b = (float)k_peso[idx[n]] / 64.0f, a = 1 - b;
            aa += a * a, ab += a * b, bb += b * b;
            xa += f[n] * a, xb += f[n] * b;
        }
        const float det = aa * bb - ab * ab;
        if (det < 1e-3f) {
            break;
        }
        e0 = menor(mayor((xa * bb - xb * ab) * (1.0f / det), cero), lleno);
        e1 = menor(mayor((xb * aa - xa * ab) * (1.0f / det), cero), lleno);
    }
    if (mi[0] & 8) { /* el paso del primero va sin su bit alto: las puntas, al revés */
        uint8_t t[4];
        memcpy(t, ma, 4), memcpy(ma, mb, 4), memcpy(mb, t, 4);
        const unsigned q = mpa;
        mpa = mpb, mpb = q;
        for (int n = 0; n < 16; n++) {
            mi[n] = (uint8_t)(15 - mi[n]);
        }
    }
    uint64_t lw = 1u << 6, hw = mpb; /* 64 y 64 bits: modo, puntas y p; el otro p y los pasos */
    for (int k = 0; k < 4; k++) {
        lw |= (uint64_t)ma[k] << (7 + 14 * k) | (uint64_t)mb[k] << (14 + 14 * k);
    }
    lw |= (uint64_t)mpa << 63;
    hw |= (uint64_t)mi[0] << 1;
    for (int n = 1; n < 16; n++) {
        hw |= (uint64_t)mi[n] << (4 * n);
    }
    memcpy(out, &lw, 8), memcpy(out + 8, &hw, 8);
}

/* el nivel siguiente: el promedio de cada 2x2 (el color, pesado por la transparencia:
 * lo que hay detrás de lo transparente no se asoma por el borde) */
static void mitad(const uint32_t *px, uint32_t w, uint32_t h, uint32_t *o, uint32_t ow, uint32_t oh)
{
    for (uint32_t y = 0; y < oh; y++) {
        const uint32_t y0 = y * 2 < h ? y * 2 : h - 1, y1 = y0 + 1 < h ? y0 + 1 : y0;
        for (uint32_t x = 0; x < ow; x++) {
            const uint32_t x0 = x * 2 < w ? x * 2 : w - 1, x1 = x0 + 1 < w ? x0 + 1 : x0;
            const uint32_t q[4] = {px[y0 * w + x0], px[y0 * w + x1], px[y1 * w + x0], px[y1 * w + x1]};
            uint32_t a = 0, s[3] = {0, 0, 0}, l[3] = {0, 0, 0};
            for (int k = 0; k < 4; k++) {
                const uint32_t al = q[k] >> 24;
                a += al;
                for (int c = 0; c < 3; c++) {
                    const uint32_t v = q[k] >> (8 * c) & 255u;
                    s[c] += v * al, l[c] += v;
                }
            }
            uint32_t r = (a + 2) / 4 << 24;
            for (int c = 0; c < 3; c++) {
                r |= (a ? (s[c] + a / 2) / a : (l[c] + 2) / 4) << (8 * c);
            }
            o[y * ow + x] = r;
        }
    }
}

uint8_t *hd_bc7(const uint32_t *px, uint32_t w, uint32_t h, uint32_t *mips, size_t *size)
{
    size_t n = 0, at = 0;
    uint32_t lv = 0;
    for (uint32_t a = w, b = h;; a = a > 1 ? a / 2 : 1, b = b > 1 ? b / 2 : 1) {
        n += (size_t)((a + 3) / 4) * ((b + 3) / 4) * 16;
        lv++;
        if (a == 1 && b == 1) {
            break;
        }
    }
    uint8_t *o = malloc(n);
    uint32_t *t = malloc((size_t)(w > 1 ? w / 2 : 1) * (h > 1 ? h / 2 : 1) * 4 + 4);
    uint32_t *t2 = malloc((size_t)(w > 1 ? w / 2 : 1) * (h > 1 ? h / 2 : 1) * 4 + 4);
    if (!o || !t || !t2) {
        free(o), free(t), free(t2);
        return NULL;
    }
    const uint32_t *p = px;
    uint32_t a = w, b = h;
    for (uint32_t l = 0; l < lv; l++) {
        for (uint32_t y = 0; y < b; y += 4) {
            for (uint32_t x = 0; x < a; x += 4) {
                uint32_t q[16];
                for (uint32_t k = 0; k < 16; k++) {
                    const uint32_t yy = y + k / 4 < b ? y + k / 4 : b - 1, xx = x + k % 4 < a ? x + k % 4 : a - 1;
                    q[k] = p[yy * a + xx];
                }
                hd_bc7_bloque(q, o + at);
                at += 16;
            }
        }
        if (l + 1 < lv) {
            const uint32_t na = a > 1 ? a / 2 : 1, nb = b > 1 ? b / 2 : 1;
            uint32_t *d = p == t ? t2 : t;
            mitad(p, a, b, d, na, nb);
            p = d, a = na, b = nb;
        }
    }
    free(t), free(t2);
    *mips = lv, *size = n;
    return o;
}

/* ------------------------------------------------------------ PNG */

typedef struct {
    const uint8_t *p, *fin;
    uint64_t b;
    unsigned n, pasado;
    bool mal;
} Bits;

static uint32_t saca(Bits *s, unsigned n)
{
    while (s->n < n) {
        uint64_t v = 0;
        if (s->p < s->fin) {
            v = *s->p++;
        } else if (++s->pasado > 8) { /* se acabó: los últimos bits pueden pedir un poco más */
            s->mal = true;
        }
        s->b |= v << s->n;
        s->n += 8;
    }
    const uint32_t v = (uint32_t)(s->b & ((1ull << n) - 1));
    s->b >>= n, s->n -= n;
    return v;
}

typedef struct {
    uint16_t cuenta[16], sim[288];
} Huf;
static bool huf(Huf *h, const uint8_t *len, unsigned n)
{
    uint16_t at[16];
    memset(h, 0, sizeof *h);
    for (unsigned i = 0; i < n; i++) {
        h->cuenta[len[i]]++;
    }
    h->cuenta[0] = 0;
    int queda = 1;
    for (int i = 1; i < 16; i++) {
        queda = queda * 2 - h->cuenta[i];
        if (queda < 0) {
            return false;
        }
    }
    at[1] = 0;
    for (int i = 1; i < 15; i++) {
        at[i + 1] = (uint16_t)(at[i] + h->cuenta[i]);
    }
    for (unsigned i = 0; i < n; i++) {
        if (len[i]) {
            h->sim[at[len[i]]++] = (uint16_t)i;
        }
    }
    return true;
}
static int simbolo(Bits *s, const Huf *h)
{
    int c = 0, primero = 0, at = 0;
    for (int l = 1; l < 16; l++) {
        c |= (int)saca(s, 1);
        const int n = h->cuenta[l];
        if (c - n < primero) {
            return h->sim[at + c - primero];
        }
        at += n, primero = (primero + n) << 1, c <<= 1;
        if (s->mal) {
            return -1;
        }
    }
    return -1;
}

static bool infla(const uint8_t *p, size_t n, uint8_t *o, size_t cap)
{
    static const uint16_t lb[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258},
                          db[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t le[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0},
                         de[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    if (n < 6 || (p[0] & 15) != 8) {
        return false;
    }
    Bits s = {p + 2, p + n, 0, 0, 0, false};
    size_t at = 0;
    for (bool ult = false; !ult;) {
        ult = saca(&s, 1);
        const uint32_t tipo = saca(&s, 2);
        if (s.mal || tipo == 3) {
            return false;
        }
        if (!tipo) {
            saca(&s, s.n & 7);
            const uint32_t l = saca(&s, 16), c = saca(&s, 16);
            if ((l ^ c) != 0xFFFFu || l > cap - at) {
                return false;
            }
            for (uint32_t i = 0; i < l; i++) {
                o[at++] = (uint8_t)saca(&s, 8);
            }
            if (s.mal) {
                return false;
            }
            continue;
        }
        Huf L, D;
        uint8_t len[320];
        if (tipo == 1) {
            for (int i = 0; i < 288; i++) {
                len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            }
            huf(&L, len, 288);
            memset(len, 5, 30);
            huf(&D, len, 30);
        } else {
            static const uint8_t ord[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            const unsigned nl = saca(&s, 5) + 257, nd = saca(&s, 5) + 1, nc = saca(&s, 4) + 4;
            memset(len, 0, sizeof len);
            for (unsigned i = 0; i < nc; i++) {
                len[ord[i]] = (uint8_t)saca(&s, 3);
            }
            if (s.mal || nl > 286 || nd > 30 || !huf(&L, len, 19)) {
                return false;
            }
            memset(len, 0, sizeof len);
            for (unsigned i = 0; i < nl + nd;) {
                const int c = simbolo(&s, &L);
                if (c < 0) {
                    return false;
                }
                if (c < 16) {
                    len[i++] = (uint8_t)c;
                    continue;
                }
                const uint8_t v = c == 16 ? (i ? len[i - 1] : 0) : 0;
                unsigned r = c == 16 ? 3 + saca(&s, 2) : c == 17 ? 3 + saca(&s, 3) : 11 + saca(&s, 7);
                if (i + r > nl + nd) {
                    return false;
                }
                while (r--) {
                    len[i++] = v;
                }
            }
            uint8_t dl[32];
            memcpy(dl, len + nl, nd);
            if (!huf(&L, len, nl) || !huf(&D, dl, nd)) {
                return false;
            }
        }
        for (;;) {
            int c = simbolo(&s, &L);
            if (c < 0 || s.mal) {
                return false;
            }
            if (c < 256) {
                if (at >= cap) {
                    return false;
                }
                o[at++] = (uint8_t)c;
                continue;
            }
            if (c == 256) {
                break;
            }
            c -= 257;
            if (c >= 29) {
                return false;
            }
            size_t l = lb[c] + saca(&s, le[c]);
            const int d = simbolo(&s, &D);
            if (d < 0 || d >= 30) {
                return false;
            }
            const size_t dist = db[d] + saca(&s, de[d]);
            if (dist > at || l > cap - at) {
                return false;
            }
            for (; l; l--, at++) {
                o[at] = o[at - dist];
            }
        }
    }
    return at == cap;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static const uint8_t k_png[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};

/* De 8 bits, sin entrelazar: gris, con o sin transparencia, RGB, RGBA y de paleta */
uint32_t *hd_png_lee(const uint8_t *b, size_t n, uint32_t *w, uint32_t *h)
{
    if (n < 45 || memcmp(b, k_png, 8) || be32(b + 8) != 13 || memcmp(b + 12, "IHDR", 4)) {
        return NULL;
    }
    const uint32_t W = be32(b + 16), H = be32(b + 20);
    const uint8_t prof = b[24], tipo = b[25];
    const unsigned c = tipo == 0 || tipo == 3 ? 1 : tipo == 2 ? 3 : tipo == 4 ? 2 : tipo == 6 ? 4 : 0;
    if (!W || !H || W > 8192 || H > 8192 || prof != 8 || !c || b[26] || b[27] || b[28]) {
        return NULL;
    }
    uint8_t pal[256][4];
    for (int i = 0; i < 256; i++) {
        pal[i][0] = pal[i][1] = pal[i][2] = (uint8_t)i, pal[i][3] = 255;
    }
    uint8_t *z = malloc(n);
    size_t zn = 0, cap = (size_t)H * ((size_t)W * c + 1);
    for (size_t at = 33; z && at + 12 <= n;) {
        const uint32_t l = be32(b + at);
        const uint8_t *q = b + at + 8;
        if (l > n - at - 12) {
            break;
        }
        if (!memcmp(b + at + 4, "IDAT", 4)) {
            memcpy(z + zn, q, l);
            zn += l;
        } else if (!memcmp(b + at + 4, "PLTE", 4)) {
            for (uint32_t i = 0; i < l / 3 && i < 256; i++) {
                memcpy(pal[i], q + 3 * i, 3);
            }
        } else if (!memcmp(b + at + 4, "tRNS", 4) && tipo == 3) {
            for (uint32_t i = 0; i < l && i < 256; i++) {
                pal[i][3] = q[i];
            }
        }
        at += (size_t)l + 12;
    }
    uint8_t *o = z ? malloc(cap) : NULL;
    uint32_t *px = o ? malloc((size_t)W * H * 4) : NULL;
    if (!px || !infla(z, zn, o, cap)) {
        free(z), free(o), free(px);
        return NULL;
    }
    free(z);
    const size_t fila = (size_t)W * c;
    for (uint32_t y = 0; y < H; y++) {
        uint8_t *r = o + y * (fila + 1) + 1;
        const uint8_t f = r[-1], *u = y ? r - fila - 1 : NULL;
        if (f > 4) {
            free(o), free(px);
            return NULL;
        }
        for (size_t i = 0; f && i < fila; i++) {
            const int a = i >= c ? r[i - c] : 0, up = u ? u[i] : 0, e = u && i >= c ? u[i - c] : 0;
            int v = f == 1 ? a : f == 2 ? up : f == 3 ? (a + up) / 2 : 0;
            if (f == 4) {
                const int p = a + up - e, pa = abs(p - a), pb = abs(p - up), pc = abs(p - e);
                v = pa <= pb && pa <= pc ? a : pb <= pc ? up : e;
            }
            r[i] = (uint8_t)(r[i] + v);
        }
        for (uint32_t x = 0; x < W; x++) {
            const uint8_t *q = r + (size_t)x * c;
            uint32_t R, G, B, A = 255;
            if (c >= 3) {
                R = q[0], G = q[1], B = q[2], A = c == 4 ? q[3] : 255;
            } else if (tipo == 3) {
                R = pal[q[0]][0], G = pal[q[0]][1], B = pal[q[0]][2], A = pal[q[0]][3];
            } else {
                R = G = B = q[0], A = c == 2 ? q[1] : 255;
            }
            px[(size_t)y * W + x] = A << 24 | R << 16 | G << 8 | B;
        }
    }
    free(o);
    *w = W, *h = H;
    return px;
}

static uint32_t crc(uint32_t c, const uint8_t *p, size_t n)
{
    static uint32_t t[256];
    if (!t[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) {
                v = v & 1 ? 0xEDB88320u ^ v >> 1 : v >> 1;
            }
            t[i] = v;
        }
    }
    for (c = ~c; n--; p++) {
        c = t[(c ^ *p) & 255] ^ c >> 8;
    }
    return ~c;
}
static uint8_t *w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
    return p + 4;
}

/* RGBA sin comprimir (en bloques guardados): se hace al vuelo y cualquiera lo abre */
uint8_t *hd_png_hace(const uint32_t *px, uint32_t w, uint32_t h, size_t *n)
{
    const size_t fila = (size_t)w * 4 + 1, crudo = fila * h, nb = (crudo + 65534) / 65535, z = 2 + nb * 5 + crudo + 4;
    uint8_t *o = malloc(8 + 25 + 12 + z + 12), *p = o;
    if (!o) {
        return NULL;
    }
    memcpy(p, k_png, 8);
    p = w32(p + 8, 13);
    memcpy(p, "IHDR", 4);
    w32(p + 4, w), w32(p + 8, h);
    p[12] = 8, p[13] = 6, p[14] = p[15] = p[16] = 0;
    p = w32(p + 17, crc(0, p, 17));
    p = w32(p, (uint32_t)z);
    uint8_t *ini = p;
    memcpy(p, "IDAT", 4);
    p += 4;
    *p++ = 0x78, *p++ = 1;
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < crudo; at++) {
        if (at % 65535 == 0) {
            const size_t l = crudo - at < 65535 ? crudo - at : 65535;
            *p++ = at + l == crudo;
            *p++ = (uint8_t)l, *p++ = (uint8_t)(l >> 8), *p++ = (uint8_t)~l, *p++ = (uint8_t)(~l >> 8);
        }
        const size_t c = at % fila;
        uint8_t v = 0;
        if (c) {
            const uint32_t q = px[at / fila * w + (c - 1) / 4];
            const unsigned k = (unsigned)((c - 1) & 3);
            v = (uint8_t)(k == 3 ? q >> 24 : q >> (16 - 8 * k));
        }
        *p++ = v;
        a = (a + v) % 65521, b = (b + a) % 65521;
    }
    p = w32(p, b << 16 | a);
    p = w32(p, crc(0, ini, (size_t)(p - ini)));
    p = w32(p, 0);
    memcpy(p, "IEND", 4);
    p = w32(p + 4, crc(0, p, 4));
    *n = (size_t)(p - o);
    return o;
}

/* ------------------------------------------------------------ el hilo */

#define COLA 12 /* v0.20.75: eran 32; más no, que para cuando les toque ya no se ven */
#define COLA_BYTES (24u << 20)
#define LISTAS 16

typedef struct {
    uint64_t key;
    uint32_t w, h, *px;
    unsigned rep, vez; /* vez: el juego de cuando se pidió */
} Pedido;

static struct {
    bool init, on, quit;
    HMutex m;
    HCond hay;
    unsigned modo, vez;
    uint32_t titulo;
    char dir[256];
    uint64_t *pack; /* las huellas del paquete, en orden */
    char (*nombre)[40];
    unsigned npack;
    Pedido cola[COLA];
    unsigned qa, qn;
    size_t qbytes;
    HdTex lista[LISTAS];
    unsigned la, ln;
    HdStats st;
#ifdef __SWITCH__
    Thread thr;
#else
    pthread_t thr;
#endif
} H;

static uint8_t *archivo(const char *n, size_t *len)
{
    FILE *f = fopen(n, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long l = ftell(f);
    uint8_t *b = l > 0 && l < (64l << 20) ? malloc((size_t)l) : NULL;
    fseek(f, 0, SEEK_SET);
    if (b && fread(b, 1, (size_t)l, f) != (size_t)l) {
        free(b), b = NULL;
    }
    fclose(f);
    *len = (size_t)l;
    return b;
}

static int por_huella(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* los nombres de hd/: la huella, 16 letras en hexadecimal, y lo que sea detrás (los
 * programas de agrandar le agregan cosas al nombre) */
typedef struct {
    uint64_t key;
    char nombre[40];
} Cada;
static void paquete_lee(void)
{
    char d[300];
    snprintf(d, sizeof d, "%s/hd", H.dir);
    DIR *dir = opendir(d);
    Cada *c = NULL;
    unsigned n = 0, cap = 0;
    for (struct dirent *e; dir && (e = readdir(dir)) != NULL;) {
        const size_t l = strlen(e->d_name);
        char k[17] = {0}, *fin;
        if (l < 20 || l >= sizeof c->nombre || (strcmp(e->d_name + l - 4, ".png") && strcmp(e->d_name + l - 4, ".PNG"))) {
            continue;
        }
        memcpy(k, e->d_name, 16);
        const uint64_t v = strtoull(k, &fin, 16);
        if (fin != k + 16) {
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            Cada *q = realloc(c, cap * sizeof *c);
            if (!q) {
                break;
            }
            c = q;
        }
        c[n].key = v;
        memcpy(c[n++].nombre, e->d_name, l + 1);
    }
    if (dir) {
        closedir(dir);
    }
    if (n) {
        qsort(c, n, sizeof *c, por_huella);
    }
    free(H.pack), free(H.nombre);
    H.pack = n ? malloc(n * sizeof *H.pack) : NULL;
    H.nombre = n ? malloc(n * sizeof *H.nombre) : NULL;
    H.npack = H.pack && H.nombre ? n : 0;
    for (unsigned i = 0; i < H.npack; i++) {
        H.pack[i] = c[i].key;
        memcpy(H.nombre[i], c[i].nombre, sizeof c[i].nombre);
    }
    free(c);
    H.st.en_paquete = H.npack;
}

/* La transparencia, si es la misma en toda la textura (-1: no). Muchas traen ahí un cero
 * que el juego no usa: guardada así, la imagen se ve vacía y los programas la borran.
 * Esas se guardan opacas, y a la del paquete se le pone la que tenía. */
static int alfa_fija(const Pedido *q)
{
    const uint32_t a = q->px[0] >> 24;
    for (uint32_t i = 1; i < q->w * q->h; i++) {
        if (q->px[i] >> 24 != a) {
            return -1;
        }
    }
    return (int)a;
}

static uint32_t *del_paquete(const Pedido *q, uint32_t *w, uint32_t *h)
{
    const uint64_t *k = H.npack ? bsearch(&q->key, H.pack, H.npack, sizeof *H.pack, por_huella) : NULL;
    if (!k) {
        return NULL;
    }
    char n[320];
    size_t l;
    snprintf(n, sizeof n, "%s/hd/%s", H.dir, H.nombre[k - H.pack]);
    uint8_t *b = archivo(n, &l);
    uint32_t *px = b ? hd_png_lee(b, l, w, h) : NULL;
    free(b);
    while (px && (*w > HD_MAX || *h > HD_MAX)) {
        const uint32_t a = *w > 1 ? *w / 2 : 1, c = *h > 1 ? *h / 2 : 1;
        uint32_t *o = malloc((size_t)a * c * 4);
        if (o) {
            mitad(px, *w, *h, o, a, c);
        }
        free(px);
        px = o, *w = a, *h = c;
    }
    const int al = px ? alfa_fija(q) : -1;
    for (size_t i = 0; al >= 0 && i < (size_t)*w * *h; i++) {
        px[i] = (px[i] & 0xFFFFFFu) | (uint32_t)al << 24;
    }
    return px;
}

static void guarda(const Pedido *q)
{
    char n[320];
    struct stat s;
    snprintf(n, sizeof n, "%s/originales/%016llX.png", H.dir, (unsigned long long)q->key);
    if (!stat(n, &s)) {
        return;
    }
    size_t l;
    const uint32_t *px = q->px;
    uint32_t *op = alfa_fija(q) >= 0 && q->px[0] >> 24 != 255 ? malloc((size_t)q->w * q->h * 4) : NULL;
    for (uint32_t i = 0; op && i < q->w * q->h; i++) {
        op[i] = q->px[i] | 0xFF000000u;
    }
    px = op ? op : px;
    uint8_t *b = hd_png_hace(px, q->w, q->h, &l);
    free(op);
    FILE *f = b ? fopen(n, "wb") : NULL;
    if (f) {
        const bool bien = fwrite(b, 1, l, f) == l;
        fclose(f);
        if (bien) {
            H.st.guardadas++;
        } else {
            remove(n); /* la SD, llena */
        }
    }
    free(b);
}

static void hace(Pedido *q, unsigned modo)
{
    HdTex t = {q->key, 0, 0, 0, NULL, 0, false};
    uint32_t w = q->w, h = q->h;
    uint32_t *px = del_paquete(q, &w, &h);
    if (px) {
        t.paquete = true;
    } else {
        if (modo == HD_GUARDA) {
            guarda(q);
        }
        /* las chicas, al cuádruple; las demás, al doble */
        w = q->w, h = q->h;
        px = q->px, q->px = NULL;
        for (int k = 0; k < 2 && px && w * 2 <= HD_MAX && h * 2 <= HD_MAX && (!k || (q->w <= 128 && q->h <= 128)); k++) {
            uint32_t *o = malloc((size_t)w * h * 16);
            if (o) {
                hd_agranda(px, w, h, q->rep, o);
                w *= 2, h *= 2;
            }
            free(px);
            px = o;
        }
    }
    if (px) {
        t.data = hd_bc7(px, w, h, &t.mips, &t.size);
        t.w = w, t.h = h;
        free(px);
        if (q->rep & 4u) { /* el juego no usa los niveles: solo el primero */
            t.mips = 1, t.size = (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
        }
    }
    hm_lock(&H.m);
    if (t.data && q->vez == H.vez && H.ln < LISTAS) {
        H.lista[(H.la + H.ln) % LISTAS] = t;
        __atomic_store_n(&H.ln, H.ln + 1, __ATOMIC_RELEASE);
        t.data = NULL;
        H.st.hechas++, H.st.paquete += t.paquete;
    }
    hm_unlock(&H.m);
    free(t.data);
}

/* v0.20.75: cuánto trabaja. GTA: San Andreas carga texturas nuevas mientras uno se mueve,
 * y el hilo se llevaba dos tercios de un núcleo sin parar: más calor y más ventilador
 * para lo que se ve medio segundo. Ahora, un sexto de un núcleo, con hasta 3 segundos
 * ahorrados para llegar a un lugar nuevo. Da cuánto hay que esperar. */
uint64_t hd_reposo(HdGasto *g, uint64_t ahora, uint64_t gasto)
{
    const int64_t tope = 3000000000ll;
    if (!g->t) {
        g->tiene = tope;
    } else {
        g->tiene += (int64_t)(ahora - g->t) / 6;
        g->tiene = g->tiene > tope ? tope : g->tiene;
    }
    g->t = ahora;
    g->tiene -= (int64_t)gasto;
    return g->tiene < 0 ? (uint64_t)-g->tiene * 6 : 0;
}

static void descansa(uint64_t ns)
{
#ifdef __SWITCH__
    while (ns && !__atomic_load_n(&H.quit, __ATOMIC_ACQUIRE)) { /* de a poco: al salir no se espera */
        const uint64_t n = ns < 20000000u ? ns : 20000000u;
        svcSleepThread((s64)n);
        ns -= n;
    }
#else
    (void)ns; /* en las pruebas, todo lo rápido que pueda */
#endif
}

static void bucle(void)
{
    HdGasto gasto = {0, 0};
    hm_lock(&H.m);
    while (!H.quit) {
        if (!H.qn || H.ln >= LISTAS) {
            hc_wait(&H.hay, &H.m);
            continue;
        }
        Pedido q = H.cola[H.qa];
        H.qa = (H.qa + 1) % COLA, H.qn--;
        H.qbytes -= (size_t)q.w * q.h * 4;
        const unsigned modo = H.modo;
        const bool vale = q.vez == H.vez && modo;
        hm_unlock(&H.m);
        const uint64_t t0 = prof_now_ns();
        if (vale) {
            hace(&q, modo);
        }
        free(q.px);
        const uint64_t t1 = prof_now_ns();
        descansa(hd_reposo(&gasto, t1, t1 - t0));
        hm_lock(&H.m);
        H.st.ns += t1 - t0;
    }
    hm_unlock(&H.m);
}

#ifdef __SWITCH__
static void entrada(void *a) { (void)a; bucle(); }
#else
static void *entrada(void *a) { (void)a; bucle(); return NULL; }
#endif

static void prepara(void)
{
    if (!H.init) {
        H.init = true;
        hm_init(&H.m);
        hc_init(&H.hay);
    }
}

static bool arranca(void)
{
    if (H.on) {
        return true;
    }
#ifdef __SWITCH__
    /* el que menos prisa tiene: solo lo que les sobre a los núcleos 1 y 2 */
    H.on = R_SUCCEEDED(threadCreate(&H.thr, entrada, NULL, NULL, 0x20000, 0x3B, 2));
    if (H.on) {
        svcSetThreadCoreMask(H.thr.handle, 2, 6);
        if (R_FAILED(threadStart(&H.thr))) {
            threadClose(&H.thr);
            H.on = false;
        }
    }
#else
    H.on = pthread_create(&H.thr, NULL, entrada, NULL) == 0;
#endif
    return H.on;
}

static void vacia(void) /* con el candado */
{
    while (H.qn) {
        free(H.cola[H.qa].px);
        H.qa = (H.qa + 1) % COLA, H.qn--;
    }
    while (H.ln) {
        free(H.lista[H.la].data);
        H.la = (H.la + 1) % LISTAS;
        __atomic_store_n(&H.ln, H.ln - 1, __ATOMIC_RELEASE);
    }
    H.qbytes = 0;
    H.vez++;
}

static void carpetas(void)
{
    char n[300];
    if (H.modo != HD_GUARDA || !H.titulo) {
        return;
    }
    char base[256];
    snprintf(base, sizeof base, "%s", H.dir);
    char *c = strrchr(base, '/');
    if (c) {
        *c = 0;
        mkdir(base, 0777);
    }
    mkdir(H.dir, 0777);
    snprintf(n, sizeof n, "%s/originales", H.dir);
    mkdir(n, 0777);
    snprintf(n, sizeof n, "%s/hd", H.dir);
    mkdir(n, 0777);
}

void hd_modo(unsigned modo)
{
    prepara();
    hm_lock(&H.m);
    __atomic_store_n(&H.modo, modo < HD_N ? modo : (unsigned)HD_SI, __ATOMIC_RELAXED);
    if (!H.modo) {
        vacia();
    }
    carpetas();
    hm_unlock(&H.m);
}
unsigned hd_modo_actual(void)
{
    return __atomic_load_n(&H.titulo, __ATOMIC_ACQUIRE) ? __atomic_load_n(&H.modo, __ATOMIC_RELAXED) : (unsigned)HD_NO;
}

void hd_juego(uint32_t titulo, const char *carpeta)
{
    prepara();
    hm_lock(&H.m);
    vacia();
    __atomic_store_n(&H.titulo, 0, __ATOMIC_RELEASE);
    hm_unlock(&H.m);
    if (H.on) { /* que termine la que esté haciendo: usa la carpeta y el paquete */
        hd_exit();
    }
    memset(&H.st, 0, sizeof H.st);
    snprintf(H.dir, sizeof H.dir, "%s/%08X", carpeta ? carpeta : HD_CARPETA, (unsigned)titulo);
    free(H.pack), free(H.nombre);
    H.pack = NULL, H.nombre = NULL, H.npack = 0;
    if (titulo) {
        paquete_lee();
        __atomic_store_n(&H.titulo, titulo, __ATOMIC_RELEASE);
        carpetas();
    }
}

void hd_exit(void)
{
    if (!H.on) {
        return;
    }
    hm_lock(&H.m);
    H.quit = true;
    hm_unlock(&H.m);
    hc_signal(&H.hay);
#ifdef __SWITCH__
    threadWaitForExit(&H.thr);
    threadClose(&H.thr);
#else
    pthread_join(H.thr, NULL);
#endif
    H.on = false, H.quit = false;
    hm_lock(&H.m);
    vacia();
    hm_unlock(&H.m);
}

uint32_t *hd_hueco(uint32_t w, uint32_t h)
{
    if (!hd_modo_actual()) {
        return NULL;
    }
    hm_lock(&H.m);
    const bool cabe = H.qn < COLA && H.qbytes + (size_t)w * h * 4 <= COLA_BYTES && arranca();
    hm_unlock(&H.m);
    return cabe ? malloc((size_t)w * h * 4) : NULL;
}

void hd_manda(uint64_t key, uint32_t w, uint32_t h, uint32_t *px, unsigned rep)
{
    hm_lock(&H.m);
    if (H.qn < COLA) {
        H.cola[(H.qa + H.qn++) % COLA] = (Pedido){key, w, h, px, rep, H.vez};
        H.qbytes += (size_t)w * h * 4;
        px = NULL;
    }
    hm_unlock(&H.m);
    hc_signal(&H.hay);
    free(px);
}

bool hd_lista(HdTex *t)
{
    if (!H.init || !__atomic_load_n(&H.ln, __ATOMIC_ACQUIRE)) {
        return false;
    }
    hm_lock(&H.m);
    const bool hay = H.ln != 0;
    if (hay) {
        *t = H.lista[H.la];
        H.la = (H.la + 1) % LISTAS;
        __atomic_store_n(&H.ln, H.ln - 1, __ATOMIC_RELEASE);
    }
    hm_unlock(&H.m);
    hc_signal(&H.hay); /* puede que esperara lugar */
    return hay;
}

void hd_stats(HdStats *s)
{
    prepara();
    hm_lock(&H.m);
    *s = H.st;
    s->en_cola = H.qn;
    hm_unlock(&H.m);
}
