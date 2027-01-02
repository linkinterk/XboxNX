/*
 * XboxNX — v0.20.66: las rutinas de source/cpu_rut.inc.
 *
 * Funciones de cuentas (vectores, matrices, medio-flotantes) que un juego llama
 * millones de veces por segundo, hechas de una vez para el ARM64: el JIT las
 * reconoce por su huella (cpu.c, k_vec) y, en vez de traducir sus instrucciones,
 * llama a estas. Dan el mismo resultado bit por bit que el x87 a 53 bits con
 * redondeo al más cercano: las cuentas van en double y se pasan a float donde el
 * original lo hace (el producto de dos float cabe exacto en un double, así que
 * fma(a, b, c) es lo mismo que multiplicar y sumar por separado).
 *
 * No se compila con el emulador: tools/rutinas.sh lo compila aparte, con casi
 * todos los registros prohibidos (los del JIT), y guarda el código máquina en
 * source/cpu_rut.inc; así el JIT no tiene que guardar nada para llamarlas.
 *
 * Entran w0 y w1 (direcciones del Xbox, o un float en bits; x1 a veces es de aquí). Devuelven 0 si la
 * hicieron; otra cosa: no tocaron nada y hay que seguir por el camino de siempre
 * (una página sin acceso directo, dos zonas encimadas). Las que dan un número lo
 * dejan en x0 como bits de double, con ~0 para "no".
 */
#include <arm_neon.h>
#include <stdint.h>

register uint8_t *F __asm__("x27");  /* la memoria del Xbox */
register const uint8_t *S __asm__("x28"); /* vm->fslow */
typedef uint32_t u32;
typedef uint64_t u64;

#define P(a) ((float *)(F + (u32)(a)))
#define LEE(a) (S[(u32)(a) >> 12] & 4u)  /* VM_FS_RD2: esta página o la que sigue */
#define ESC(a) (S[(u32)(a) >> 12] & 12u) /* leer y escribir */
#define ENCIMA(a, b, n) ((u32)((a) - (b) + (n) - 1u) < 2u * (n) - 1u)
#define NO (~0ull)
#define SEC(n) __attribute__((section(".text.r" #n), used))

static inline u64 bits(double d) { return vget_lane_u64(vreinterpret_u64_f64(vdup_n_f64(d)), 0); }
static inline float32x2_t v2(const float *p) { return vld1_f32(p); }
static inline float64x2_t d2(const float *p) { return vcvt_f64_f32(vld1_f32(p)); }
static inline float64x2_t ma2(float64x2_t s, float64x2_t m, double k) { return vfmaq_n_f64(s, m, k); }
static inline double ma(double s, double a, double b) { return __builtin_fma(a, b, s); }
static inline float raiz_inv(u32 x, u32 tabla); /* abajo */

/* 0: v[3] *= m[9] (fila por matriz) */
SEC(0) u32 r_mulv3(u32 v, u32 m)
{
    if (ESC(v) | LEE(m)) {
        return 1;
    }
    float *V = P(v), *M = P(m);
    double a = V[0], b = V[1], c = V[2];
    float64x2_t s = vmulq_n_f64(d2(M), a);
    double z = (double)M[2] * a;
    s = ma2(s, d2(M + 3), b), z = ma(z, M[5], b);
    s = ma2(s, d2(M + 6), c), z = ma(z, M[8], c);
    vst1_f32(V, vcvt_f32_f64(s));
    V[2] = (float)z;
    return 0;
}
/* 1: v[3] = v * m[9] + m[9..11] */
SEC(1) u32 r_mulv43(u32 v, u32 m)
{
    if (ESC(v) | LEE(m)) {
        return 1;
    }
    float *V = P(v), *M = P(m);
    double a = V[0], b = V[1], c = V[2];
    float64x2_t s = vmulq_n_f64(d2(M), a);
    double z = (double)M[2] * a;
    s = ma2(s, d2(M + 3), b), z = ma(z, M[5], b);
    s = ma2(s, d2(M + 6), c), z = ma(z, M[8], c);
    s = vaddq_f64(s, d2(M + 9)), z = z + (double)M[11];
    vst1_f32(V, vcvt_f32_f64(s));
    V[2] = (float)z;
    return 0;
}
/* 2: v[3] *= k. Una sola cuenta que se guarda en float: hacerla en float da lo mismo */
SEC(2) u32 r_escala(u32 v, u32 k)
{
    if (ESC(v)) {
        return 1;
    }
    float *V = P(v);
    float32x2_t f = vreinterpret_f32_u32(vdup_n_u32(k));
    float32x2_t a = vmul_f32(v2(V), f);
    float z = V[2] * vget_lane_f32(f, 0);
    vst1_f32(V, a);
    V[2] = z;
    return 0;
}
/* 3 y 4: v[3] += w, v[3] -= w */
SEC(3) u32 r_suma(u32 v, u32 w)
{
    if (ESC(v) | LEE(w)) {
        return 1;
    }
    float *V = P(v), *W = P(w);
    float32x2_t a = vadd_f32(v2(V), v2(W));
    float z = V[2] + W[2];
    vst1_f32(V, a);
    V[2] = z;
    return 0;
}
SEC(4) u32 r_resta(u32 v, u32 w)
{
    if (ESC(v) | LEE(w)) {
        return 1;
    }
    float *V = P(v), *W = P(w);
    float32x2_t a = vsub_f32(v2(V), v2(W));
    float z = V[2] - W[2];
    vst1_f32(V, a);
    V[2] = z;
    return 0;
}
/* 5: a[9] = a * b */
SEC(5) u32 r_mul33(u32 a, u32 b)
{
    if ((ESC(a) | LEE(b)) || ENCIMA(a, b, 36u)) {
        return 1;
    }
    float *A = P(a), *B = P(b);
    float64x2_t b0 = d2(B), b1 = d2(B + 3), b2 = d2(B + 6);
    double c0 = B[2], c1 = B[5], c2 = B[8];
#pragma GCC unroll 3
    for (int k = 0; k < 3; k++, A += 3) {
        double x = A[0], y = A[1], w = A[2];
        float64x2_t s = vmulq_n_f64(b0, x);
        double z = c0 * x;
        s = ma2(s, b1, y), z = ma(z, c1, y);
        s = ma2(s, b2, w), z = ma(z, c2, w);
        vst1_f32(A, vcvt_f32_f64(s));
        A[2] = (float)z;
    }
    return 0;
}
/* 6 y 7: copiar 48 y 36 bytes */
SEC(6) u32 r_copia48(u32 a, u32 b)
{
    if ((ESC(a) | LEE(b)) || ENCIMA(a, b, 48u)) {
        return 1;
    }
    float32x4_t x = vld1q_f32(P(b)), y = vld1q_f32(P(b) + 4), z = vld1q_f32(P(b) + 8);
    vst1q_f32(P(a), x), vst1q_f32(P(a) + 4, y), vst1q_f32(P(a) + 8, z);
    return 0;
}
SEC(7) u32 r_copia36(u32 a, u32 b)
{
    if ((ESC(a) | LEE(b)) || ENCIMA(a, b, 36u)) {
        return 1;
    }
    float32x4_t x = vld1q_f32(P(b)), y = vld1q_f32(P(b) + 4);
    float z = P(b)[8];
    vst1q_f32(P(a), x), vst1q_f32(P(a) + 4, y);
    P(a)[8] = z;
    return 0;
}
/* 1 / sqrt(x) aproximado: una tabla de 256 y una vuelta de Newton */
static inline u32 raiz_tabla(u32 x, u32 tabla)
{
    return (((0xBE7FFFFFu - x) >> 1) & 0xFF800000u) | (u32)F[tabla + (x >> 16 & 0xFFu)] << 15;
}
static inline float raiz_inv(u32 x, u32 tabla)
{
    double y = vget_lane_f32(vreinterpret_f32_u32(vdup_n_u32(raiz_tabla(x, tabla))), 0);
    double X = vget_lane_f32(vreinterpret_f32_u32(vdup_n_u32(x)), 0);
    double h = X * 0.5 * y, t = y * 1.5;
    h = h * y;
    h = h * y;
    return (float)(t - h);
}
static inline u32 fbits(float f) { return vget_lane_u32(vreinterpret_u32_f32(vdup_n_f32(f)), 0); }
/* 8: el largo de v[3], con esa raíz (w1: la tabla) */
SEC(8) u64 r_largo(u32 v, u32 tabla)
{
    if (LEE(v) | LEE(tabla)) {
        return NO;
    }
    const float *V = P(v);
    double x = V[0], y = V[1], z = V[2];
    float l = (float)ma(ma(z * z, y, y), x, x);
    if (l == 0) {
        return 0;
    }
    return bits((double)raiz_inv(fbits(l), tabla) * (double)l);
}
/* 9: v[3] normalizado (con sqrt de verdad); w1 = 1: si el largo es 0, por 0 */
SEC(9) u32 r_normaliza(u32 v, u32 cero)
{
    if (ESC(v)) {
        return 1;
    }
    float *V = P(v);
    double x = V[0], y = V[1], z = V[2];
    double l = __builtin_sqrt(ma(ma(z * z, y, y), x, x));
    float k = cero && l == 0 ? 0.0f : (float)(1.0 / l);
    vst1_f32(V, vmul_n_f32(v2(V), k));
    V[2] = V[2] * k;
    return 0;
}
/* 10: 1 / sqrt aproximado; w0 = el float */
SEC(10) u64 r_raiz(u32 x, u32 tabla)
{
    if (LEE(tabla)) {
        return NO;
    }
    return bits(raiz_inv(x, tabla));
}
/* 11: solo la tabla, sin la vuelta de Newton; 0 da 0 */
SEC(11) u64 r_raiz0(u32 x, u32 tabla)
{
    if (LEE(tabla)) {
        return NO;
    }
    if ((x << 1) == 0) {
        return 0;
    }
    return bits(vget_lane_f32(vreinterpret_f32_u32(vdup_n_u32(raiz_tabla(x, tabla))), 0));
}
/* 12: float (w1) a medio-flotante en [w0], con el redondeo de ese juego */
SEC(12) u32 r_f2h(u32 p, u32 f)
{
    if (ESC(p)) {
        return 1;
    }
    int32_t e = (int32_t)(f >> 23 & 0xFFu) - 127;
    u32 m = ((f & 0x7FFFFFu) + 0x1000u) >> 13, s = f >> 16 & 0x8000u;
    if (e > 15) {
        m += 0x7C00u;
    } else if (e <= -15) {
        u32 k = (u32)(-14 - e);
        m = (m + 0x400u) >> (k > 31u ? 31u : k);
    } else {
        m += (u32)(e + 15) << 10;
    }
    *(uint16_t *)P(p) = (uint16_t)(s + m);
    return 0;
}
/* 13: el medio-flotante de [w0] a float (st0) */
SEC(13) u64 r_h2f(u32 p, u32 nada)
{
    (void)nada;
    if (LEE(p)) {
        return NO;
    }
    double d;
    __asm__("ldr %h0, [%1]\n\tfcvt %d0, %h0" : "=w"(d) : "r"(P(p)) : "memory");
    return bits(d);
}
/* 14: m[9] = su inversa */
SEC(14) u32 r_inv33(u32 a, u32 nada)
{
    (void)nada;
    if (ESC(a)) {
        return 1;
    }
    float *M = P(a);
    double m0 = M[0], m1 = M[1], m2 = M[2], m3 = M[3], m4 = M[4], m5 = M[5], m6 = M[6], m7 = M[7], m8 = M[8];
    double c0 = m4 * m8 - m7 * m5, c1 = m6 * m5 - m3 * m8, c2 = m7 * m3 - m6 * m4;
    double det = c2 * m2 + c1 * m1 + c0 * m0, i = 1.0 / det;
    double f = (float)i, c2f = (float)c2;
    M[0] = (float)(i * c0);
    M[3] = (float)(f * c1);
    M[6] = (float)(f * c2f);
    M[1] = (float)((m7 * m2 - m1 * m8) * f);
    M[4] = (float)((m0 * m8 - m6 * m2) * f);
    M[7] = (float)((m6 * m1 - m7 * m0) * f);
    M[2] = (float)((m1 * m5 - m2 * m4) * f);
    M[5] = (float)((m3 * m2 - m0 * m5) * f);
    M[8] = (float)((m4 * m0 - m3 * m1) * f);
    return 0;
}
/* 15 y 16: copiar una matriz fija; la bandera que va detrás dice si ya está hecha */
SEC(15) u32 r_fija36(u32 a, u32 b)
{
    if ((ESC(a) | LEE(b)) || !(F[b + 36u] & 1u) || ENCIMA(a, b, 36u)) {
        return 1;
    }
    float32x4_t x = vld1q_f32(P(b)), y = vld1q_f32(P(b) + 4);
    float z = P(b)[8];
    vst1q_f32(P(a), x), vst1q_f32(P(a) + 4, y);
    P(a)[8] = z;
    return 0;
}
SEC(16) u32 r_fija48(u32 a, u32 b)
{
    if ((ESC(a) | LEE(b)) || !(F[b + 48u] & 1u) || ENCIMA(a, b, 48u)) {
        return 1;
    }
    float32x4_t x = vld1q_f32(P(b)), y = vld1q_f32(P(b) + 4), z = vld1q_f32(P(b) + 8);
    vst1q_f32(P(a), x), vst1q_f32(P(a) + 4, y), vst1q_f32(P(a) + 8, z);
    return 0;
}
/* 17: floor(double) de la biblioteca de C; w0: dónde está el double */
SEC(17) u64 r_piso(u32 p, u32 nada)
{
    (void)nada;
    if (LEE(p)) {
        return NO;
    }
    u64 u = *(u64 *)(F + p);
    if ((u >> 52 & 0x7FFu) == 0x7FFu) {
        return NO; /* infinito o NaN: tiene su manejo de errores */
    }
    __asm__("fmov d0, %0\n\tfrintm d0, d0\n\tfmov %0, d0" : "+r"(u) : : "v0");
    return u;
}

/* 18: dynamic_cast de C++ (__RTDynamicCast: objeto, desvío, tipo de origen, tipo
 * buscado, ¿referencia?). Un juego en C++ lo pide sin parar y la respuesta depende
 * solo de la clase del objeto: se busca una vez (comparando nombres, como el
 * original) y queda en memo. Las clases con herencia virtual, y lo que acaba en una
 * excepción, por el original. */
typedef struct {
    u32 vt, src, dst, des, sale, hay; /* hay: 1, sale = lo que se suma al objeto; 2, no es */
} Memo;
#define LEE1(a) (S[(u32)(a) >> 12] & 1u) /* VM_FS_RD: esta página */
#define R4(a) ({ u32 a_ = (a); if (LEE1(a_) | LEE1(a_ + 3)) return NO; *(u32 *)P(a_); })
#define IGUAL(res, x, y) do { \
    u32 x_ = (x), y_ = (y); res = 1; \
    if (x_ != y_) { \
        for (x_ += 8, y_ += 8;; x_++, y_++) { \
            if (LEE1(x_) | LEE1(y_)) return NO; \
            if (F[x_] != F[y_]) { res = 0; break; } \
            if (!F[x_]) break; \
        } \
    } } while (0)
SEC(18) u64 r_dyncast(u32 sp, Memo *memo)
{
    if (LEE(sp)) {
        return NO;
    }
    const u32 *a = (const u32 *)P(sp);
    u32 o = a[0], des = a[1], src = a[2], dst = a[3];
    if (!o) {
        return 0;
    }
    u32 vt = R4(o);
    Memo *m = &memo[(vt >> 2 ^ dst >> 3 ^ dst >> 9) & 255u];
    if (m->vt == vt && m->dst == dst && m->src == src && m->des == des && m->hay) {
        if (m->hay == 1) {
            return (u32)(o + m->sale);
        }
        return a[4] ? NO : 0;
    }
    u32 col = R4(vt - 4), off = R4(col + 4);
    if (R4(col + 8)) {
        return NO;
    }
    u32 chd = R4(col + 16), at = R4(chd + 4), n = R4(chd + 8), arr = R4(chd + 12);
    if ((at & 3u) == 3u || n > 4096u) {
        return NO; /* herencia virtual */
    }
    u32 hall = 0, ig;
    if (at & 1u) {
        for (u32 i = 0; i < n && !hall; i++) {
            u32 b = R4(arr + 4 * i);
            IGUAL(ig, R4(b), dst);
            if (!ig) {
                continue;
            }
            u32 k = R4(b + 4);
            for (u32 j = 0; j < k; j++) {
                u32 q = R4(arr + 4 * (i + 1 + j));
                IGUAL(ig, R4(q), src);
                if (!ig) {
                    continue;
                }
                if ((int32_t)R4(q + 12) >= 0) {
                    return NO;
                }
                if (R4(q + 8) == off - des) {
                    hall = b;
                    break;
                }
            }
        }
    }
    for (u32 i = 0; i < n && !hall; i++) {
        u32 b = R4(arr + 4 * i);
        IGUAL(ig, R4(b), dst);
        if (ig && !(R4(b + 20) & (at & 1u ? 3u : 1u))) {
            hall = b;
        }
    }
    u32 sale = 0;
    if (hall) {
        if ((int32_t)R4(hall + 12) >= 0) {
            return NO;
        }
        sale = R4(hall + 8) - off;
    }
    m->vt = vt, m->src = src, m->dst = dst, m->des = des, m->sale = sale, m->hay = hall ? 1 : 2;
    if (hall) {
        return (u32)(o + sale);
    }
    return a[4] ? NO : 0;
}
/* 19: buscar un nombre en una lista enlazada ({?, siguiente, letras...}); w1: dónde
 * está la primera. Da la dirección de sus letras, o 0 */
SEC(19) u64 r_nombre(u32 s, u32 cab)
{
    if (LEE1(s)) {
        return NO;
    }
    u32 n = R4(cab);
    for (;;) {
        u32 nx = R4(n + 4);
        if (!nx) {
            return 0;
        }
        if (LEE1(n + 8)) {
            return NO;
        }
        if (F[s] == F[(u32)(n + 8)]) {
            u32 ig;
            IGUAL(ig, s - 8, n);
            if (ig) {
                return (u32)(n + 8);
            }
        }
        n = nx;
    }
}
/* 20, 21 y 22 (v0.20.73): una matriz de 4x4 por otra; en la pila: a dónde, a y b.
 * 20: la del x87 (D3DXMatrixMultiply): (a0 b0 + a2 b2) + (a1 b1 + a3 b3), en double.
 * 21 y 22: las de SSE (en la biblioteca de Direct3D de todos los juegos), que solo cambian
 * en lo que dejan en eax (a, o a dónde): en float, sumando en orden. Encimadas a medias, no; la misma de a o de b, sí: se lee todo antes de escribir. */
SEC(20) u64 r_mul44(u32 sp, u32 nada)
{
    (void)nada;
    if (LEE(sp)) {
        return NO;
    }
    u32 o = *(u32 *)P(sp), a = *(u32 *)P(sp + 4), b = *(u32 *)P(sp + 8);
    if ((ESC(o) | LEE(a) | LEE(b)) || (o != a && ENCIMA(o, a, 64u)) || (o != b && ENCIMA(o, b, 64u))) {
        return NO;
    }
    float *A = P(a), *B = P(b), *O = P(o);
    float64x2_t b0 = d2(B), c0 = d2(B + 2), b1 = d2(B + 4), c1 = d2(B + 6), b2 = d2(B + 8), c2 = d2(B + 10), b3 = d2(B + 12), c3 = d2(B + 14);
#pragma GCC unroll 4
    for (int k = 0; k < 4; k++, A += 4, O += 4) {
        float32x4_t f = vld1q_f32(A);
        float64x2_t x = vcvt_f64_f32(vget_low_f32(f)), y = vcvt_high_f64_f32(f);
        float64x2_t p = vfmaq_laneq_f64(vmulq_laneq_f64(b0, x, 0), b2, y, 0), q = vfmaq_laneq_f64(vmulq_laneq_f64(b1, x, 1), b3, y, 1);
        float64x2_t r = vfmaq_laneq_f64(vmulq_laneq_f64(c0, x, 0), c2, y, 0), s = vfmaq_laneq_f64(vmulq_laneq_f64(c1, x, 1), c3, y, 1);
        vst1q_f32(O, vcvt_high_f32_f64(vcvt_f32_f64(vaddq_f64(p, q)), vaddq_f64(r, s)));
    }
    return o;
}
static inline __attribute__((always_inline)) u64 mul44s(u32 sp, int cual)
{
    if (LEE(sp)) {
        return NO;
    }
    u32 o = *(u32 *)P(sp), a = *(u32 *)P(sp + 4), b = *(u32 *)P(sp + 8);
    if ((ESC(o) | LEE(a) | LEE(b)) || ((o | a | b) & 15u) || (o != a && ENCIMA(o, a, 64u)) || (o != b && ENCIMA(o, b, 64u))) {
        return NO;
    }
    float *A = P(a), *B = P(b), *O = P(o);
    float32x4_t b0 = vld1q_f32(B), b1 = vld1q_f32(B + 4), b2 = vld1q_f32(B + 8), b3 = vld1q_f32(B + 12);
#pragma GCC unroll 4
    for (int k = 0; k < 4; k++, A += 4, O += 4) {
        float32x4_t f = vld1q_f32(A);
        float32x4_t s = vaddq_f32(vmulq_laneq_f32(b0, f, 0), vmulq_laneq_f32(b1, f, 1));
        s = vaddq_f32(s, vmulq_laneq_f32(b2, f, 2));
        vst1q_f32(O, vaddq_f32(s, vmulq_laneq_f32(b3, f, 3)));
    }
    return cual ? o : a; /* lo que deja en eax */
}
SEC(21) u64 r_mul44s(u32 sp, u32 nada) { (void)nada; return mul44s(sp, 0); }
SEC(22) u64 r_mul44o(u32 sp, u32 nada) { (void)nada; return mul44s(sp, 1); }
