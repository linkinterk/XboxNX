/* v0.20.43. Los videos de la XDK (XMV): pasar de YUV a RGB, hecho aquí.
 *
 * La biblioteca de video de la XDK convierte cada cuadro punto por punto con MMX
 * y SSE: unas 50 instrucciones cada 4 puntos, 4 millones por cuadro de 640x480.
 * En el Xbox no es nada; traducido, cerca de la mitad de lo que cuesta el video.
 * En Unreal Championship 2 la pantalla de carga es un video de esos, y le quita
 * el procesador al hilo que carga la partida.
 *
 * Da lo mismo que la original, bit por bit: las mismas cuentas, en float y
 * redondeando al más cercano (xmv_tests, en tests/kernel_test.c). La función se reconoce por
 * cómo empieza y por la huella de toda ella: si no es exactamente esa, no se toca. */
#include "xmv_color.h"
#include <math.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define FN_LARGO 0x1FFu
#define FN_HUELLA 0xab315980a2ef485bull /* FNV-1a de 64 bits, con las 4 direcciones propias en 0 */
static const uint8_t k_inicio[] = {0x55, 0x8B, 0xEC, 0x53, 0x56, 0x57, 0x8B, 0x75, 0x08, 0x8B, 0x7D, 0x1C};
static const uint16_t k_dirs[4] = {0x4A, 0x62, 0x9F, 0xB6}; /* mov ebx, a dónde volver */

#define K_Y 38139            /* 1.164 */
#define K_UB 66126.0f        /* 2.018 */
#define K_VR 52298.0f        /* 1.596 */
#define K_VG (-26640.0f)     /* -0.813 */
#define K_UG (-12812.0f)     /* -0.391 */

#ifdef __aarch64__
static inline uint8x8_t canal(float32x4_t a, float32x4_t b)
{
    int32x4_t x = vshrq_n_s32(vcvtnq_s32_f32(a), 15), y = vshrq_n_s32(vcvtnq_s32_f32(b), 15);
    return vqmovun_s16(vcombine_s16(vqmovn_s32(x), vqmovn_s32(y)));
}

/* 8 puntos: 4 de color, cada uno para dos */
static inline void ocho(const uint8_t *y, float32x4_t u0, float32x4_t u1, float32x4_t v0, float32x4_t v1, uint8_t *d)
{
    int16x8_t w = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(y), vdup_n_u8(16)));
    float32x4_t y0 = vcvtq_f32_s32(vmulq_n_s32(vmovl_s16(vget_low_s16(w)), K_Y));
    float32x4_t y1 = vcvtq_f32_s32(vmulq_n_s32(vmovl_s16(vget_high_s16(w)), K_Y));
    const float32x4_t ub = vdupq_n_f32(K_UB), vr = vdupq_n_f32(K_VR), vg = vdupq_n_f32(K_VG), ug = vdupq_n_f32(K_UG);
    uint8x8x4_t p;
    p.val[0] = canal(vaddq_f32(vmulq_f32(u0, ub), y0), vaddq_f32(vmulq_f32(u1, ub), y1));
    p.val[1] = canal(vaddq_f32(vaddq_f32(y0, vmulq_f32(v0, vg)), vmulq_f32(u0, ug)), vaddq_f32(vaddq_f32(y1, vmulq_f32(v1, vg)), vmulq_f32(u1, ug)));
    p.val[2] = canal(vaddq_f32(vmulq_f32(v0, vr), y0), vaddq_f32(vmulq_f32(v1, vr), y1));
    p.val[3] = vdup_n_u8(0xFF);
    vst4_u8(d, p);
}

void xmv_color_renglones(const uint8_t *y0, const uint8_t *y1, const uint8_t *u, const uint8_t *v, uint32_t *d0, uint32_t *d1)
{
    int16x8_t us = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(u), vdup_n_u8(128)));
    int16x8_t vs = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(v), vdup_n_u8(128)));
    float32x4_t ul = vcvtq_f32_s32(vmovl_s16(vget_low_s16(us))), uh = vcvtq_f32_s32(vmovl_s16(vget_high_s16(us)));
    float32x4_t vl = vcvtq_f32_s32(vmovl_s16(vget_low_s16(vs))), vh = vcvtq_f32_s32(vmovl_s16(vget_high_s16(vs)));
    float32x4_t u4[4] = {vzip1q_f32(ul, ul), vzip2q_f32(ul, ul), vzip1q_f32(uh, uh), vzip2q_f32(uh, uh)};
    float32x4_t v4[4] = {vzip1q_f32(vl, vl), vzip2q_f32(vl, vl), vzip1q_f32(vh, vh), vzip2q_f32(vh, vh)};
    ocho(y0, u4[0], u4[1], v4[0], v4[1], (uint8_t *)d0);
    ocho(y0 + 8, u4[2], u4[3], v4[2], v4[3], (uint8_t *)(d0 + 8));
    ocho(y1, u4[0], u4[1], v4[0], v4[1], (uint8_t *)d1);
    ocho(y1 + 8, u4[2], u4[3], v4[2], v4[3], (uint8_t *)(d1 + 8));
}
#else
static uint32_t canal(float f)
{
    long x = lrintf(f) >> 15;
    return (uint32_t)(x < 0 ? 0 : x > 255 ? 255 : x);
}

static uint32_t punto(int y, int u, int v)
{
    volatile float fy = (float)((y - 16) * K_Y), fu = (float)(u - 128), fv = (float)(v - 128);
    volatile float ub = fu * K_UB, vr = fv * K_VR, vg = fv * K_VG, ug = fu * K_UG;
    volatile float b = ub + fy, r = vr + fy, g = fy + vg;
    g = g + ug;
    return 0xFF000000u | canal(r) << 16 | canal(g) << 8 | canal(b);
}

void xmv_color_renglones(const uint8_t *y0, const uint8_t *y1, const uint8_t *u, const uint8_t *v, uint32_t *d0, uint32_t *d1)
{
    for (int i = 0; i < 16; i++) {
        d0[i] = punto(y0[i], u[i / 2], v[i / 2]);
        d1[i] = punto(y1[i], u[i / 2], v[i / 2]);
    }
}
#endif

/* n bytes del juego: donde están, o una copia si caen en dos páginas. */
static const uint8_t *leer(Vm *vm, uint32_t va, uint8_t *copia, uint32_t n)
{
    const uint8_t *p;
    if ((va & (VM_PAGE - 1)) <= VM_PAGE - n && (p = vm_host(vm, va))) {
        return p;
    }
    if (!vm_read(vm, va, copia, n)) {
        memset(copia, 0, n);
    }
    return copia;
}

void xmv_color_bloque(Vm *vm, const uint32_t a[7])
{
    for (uint32_t r = 0; r < 8; r++) {
        uint8_t cy0[16], cy1[16], cu[8], cv[8];
        uint32_t d0[16], d1[16];
        xmv_color_renglones(leer(vm, a[0] + 2 * r * a[3], cy0, 16), leer(vm, a[0] + (2 * r + 1) * a[3], cy1, 16),
                            leer(vm, a[1] + r * a[4], cu, 8), leer(vm, a[2] + r * a[4], cv, 8), d0, d1);
        vm_write(vm, a[5] + 2 * r * a[6], d0, sizeof(d0));
        vm_write(vm, a[5] + (2 * r + 1) * a[6], d1, sizeof(d1));
    }
}

static uint64_t huella(const uint8_t *b, uint32_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0, d = 0; i < n; i++) {
        while (d < 4 && i >= k_dirs[d] + 4u) {
            d++;
        }
        h = (h ^ (d < 4 && i >= k_dirs[d] ? 0 : b[i])) * 0x100000001b3ull;
    }
    return h;
}

uint32_t xmv_color_poner(Vm *vm, uint32_t base, uint32_t span)
{
    static uint8_t b[VM_PAGE + FN_LARGO];
    for (uint32_t pg = base & ~(VM_PAGE - 1); pg - base < span || pg < base; pg += VM_PAGE) {
        if (!vm_host(vm, pg) || !vm_read(vm, pg, b, VM_PAGE)) {
            continue;
        }
        uint32_t n = VM_PAGE;
        if (vm_host(vm, pg + VM_PAGE) && vm_read(vm, pg + VM_PAGE, b + n, FN_LARGO - 1)) {
            n += FN_LARGO - 1;
        }
        for (uint32_t i = 0; i + FN_LARGO <= n; i++) {
            const uint8_t *h = memchr(b + i, k_inicio[0], n - FN_LARGO + 1 - i);
            if (!h) {
                break;
            }
            i = (uint32_t)(h - b);
            if (!memcmp(h, k_inicio, sizeof(k_inicio)) && huella(h, FN_LARGO) == FN_HUELLA) {
                static const uint8_t gancho[4] = {0xCD, 0x3F, XMV_COLOR_ORD & 0xFF, XMV_COLOR_ORD >> 8};
                return vm_write(vm, pg + i, gancho, sizeof(gancho)) ? pg + i : 0;
            }
        }
    }
    return 0;
}
