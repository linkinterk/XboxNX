/*
 * XboxNX — dibujo del NV2A por software (etapa 4b). Ver nv2a_sw.h.
 *
 * Los nombres y valores de los métodos de Kelvin siguen la documentación
 * pública del NV2A (nouveau, xemu). Las coordenadas de salida del vertex
 * program ya están en píxeles de la superficie (el XDK agrega la
 * transformación del viewport con c[-38] y c[-37]); oPos.w es la w del
 * espacio de recorte, para interpolar con perspectiva.
 */
#include "nv2a_sw.h"
#include "hash64.h"
#include "prof.h"
#include "vsh_glsl.h"
#include "vsh_xform.h"

/* lo que más tiempo gasta del emulador: con -O3 ~30% más rápido */
#pragma GCC optimize("O3")

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "workers.h"
#include "gpu.h"
#include "nv2a_ffprog.h"
#include "vsh/nv2a_vsh_disassembler.h"
#include "vsh/nv2a_vsh_emulator.h"

#define MAX_VERTS (1u << 18)
#define PROG_SLOTS 136

typedef struct OutVert {
    float pos[4];        /* x, y en píxeles; z en la escala del Z; w de recorte */
    float col[2][4];     /* oD0, oD1 */
    float tex[4][4];
    float fog;
} OutVert;

static struct {
    uint8_t *ram;
    uint32_t ram_size;
    SwDmaFn dma;
    /* objetos DMA */
    uint32_t dma_a, dma_b, dma_color, dma_zeta, dma_va, dma_vb;
    bool has_color, has_zeta; /* la base de un DMA suele ser 0: toda la memoria */
    /* superficies */
    uint32_t surf_format, surf_pitch, color_off, zeta_off, clip_h, clip_v;
    uint32_t zs_clear, clear_h, clear_v;
    /* el vertex program */
    uint32_t pmem[PROG_SLOTS * 4];
    unsigned pload, pword, pstart;
    bool pdirty, pok;
    Nv2aVshProgram prog;
    uint64_t pkey; /* el hash del programa (para su vertex shader en el GPU) */
    float consts[192 * 4];
    unsigned cload, cword;
    uint32_t xform_mode;
    FfState ff; /* v0.20.9: la función fija */
    /* atributos de los vértices */
    float cur[16][4];
    uint32_t va_off[16], va_fmt[16];
    float (*in)[16][4];
    unsigned nin, cap;
    uint32_t prim;
    bool begun;
    uint32_t *inl;
    unsigned ninl, inl_cap;
    /* texturas */
    uint32_t t_off[4], t_fmt[4], t_addr[4], t_ctl0[4], t_ctl1[4], t_filter[4], t_rect[4], t_pal[4];
    uint32_t shader_prog;
    /* combiners */
    uint32_t c_icw[8], a_icw[8], c_ocw[8], a_ocw[8], factor0[8], factor1[8], cctl, fcw0, fcw1;
    uint32_t fog_color;
    /* v0.18.70 */
    uint32_t fc0, fc1, fog_en, fog_mode, fog_gen, fog_p[3], poff, poff_factor, poff_bias, control0;
    uint32_t st_en, st_mask, st_func, st_ref, st_fmask, st_fail, st_zfail, st_zpass;
    uint32_t spec_en, light_ctl, pt_params, pt_smooth, pt_size;
    /* rasterización */
    bool blend, atest, dtest, dmask, cull;
    uint32_t sfac, dfac, beq, afunc, aref, dfunc, cull_face, front_face, cmask, bcolor;
    SwStats st;
} S;

/* S.prog ya se intentó decodificar para el programa puesto (S.pok dice si
 * salió). Fuera de S: el estado capturado (sw_state_get) no cambia de forma. */
static bool g_pparsed;
/* v0.22.5: SET_TEXTURE_BORDER_COLOR de cada etapa (también fuera de S). */
static uint32_t g_tborder[4];
static uint32_t g_clip_min; /* v0.22.6: SET_CLIP_MIN (float) */
/* v0.20.14: las etapas que leen a otra etapa (relieve y reflejos): de cuál
 * (SET_SHADER_OTHER_STAGE_INPUT), cómo se vuelve vector su color
 * (SET_DOT_RGBMAPPING) y la matriz, la escala y el corrimiento de BUMPENVMAP
 * (0x1B28 + 0x40 por etapa). También fuera de S. */
static uint32_t g_stage_in, g_dotmap, g_bump[4][6];
static uint32_t g_eye[3]; /* v0.20.15: SET_EYE_VECTOR */
static uint32_t g_mode_n[32], g_fmt_n[256]; /* para diagnostico.txt */

/* v0.20.16: los materiales que usa el juego (cómo mezcla las texturas), para
 * diagnostico.txt: con esto se ve qué falta sin necesitar la RAM. */
typedef struct {
    uint64_t h;
    uint32_t n, w[80];
} Material;
static Material g_mat[512];
static bool g_mat_on;
static void material(void);
void sw_materials_track(bool on)
{
    memset(g_mat, 0, sizeof(g_mat));
    g_mat_on = on;
}

const uint32_t *sw_tex_modes(void) { return g_mode_n; }
const uint32_t *sw_tex_formats(void) { return g_fmt_n; }

/* v0.20.40: las constantes que el juego tocó desde el último dibujo que llegó a
 * la cola. Compararlas todas (3 KB) en cada dibujo era de lo que más tardaba. */
static uint8_t g_c_lo = 0, g_c_hi = 191;
static inline void c_toca(unsigned a, unsigned b)
{
    if (a < g_c_lo) g_c_lo = (uint8_t)a;
    if (b > g_c_hi) g_c_hi = (uint8_t)b;
}

static void ff_nuevo(void); /* v0.20.49: otro juego u otro estado: la función fija, de nuevo */

/* v0.20.56: SET_WINDOW_CLIP (recorta_ventana) */
static uint32_t g_vent[17]; /* 0-7: a lo ancho, 8-15: a lo alto (principio, y fin << 16, incluido), 16: el tipo */
static bool g_vent_hay;

void sw_init(uint8_t *ram, uint32_t ram_size, SwDmaFn dma)
{
    if (S.pok) {
        nv2a_vsh_program_destroy(&S.prog);
    }
    free(S.in);
    free(S.inl);
    memset(&S, 0, sizeof(S));
    g_c_lo = 0, g_c_hi = 191;
    memset(g_vent, 0, sizeof(g_vent)), g_vent_hay = false;
    ff_nuevo();
    S.ram = ram;
    S.ram_size = ram_size;
    workers_init();
    S.dma = dma;
    S.dmask = true;
    S.cmask = 0x01010101u;
    S.sfac = 1;
    S.dfac = 0;
    S.beq = 0x8006;
    S.dfunc = 0x201;
    S.afunc = 0x207;
    S.cull_face = 0x405;
    S.front_face = 0x901;
    for (int i = 0; i < 16; i++) {
        S.cur[i][3] = 1.0f;
    }
    S.pdirty = true;
}

const SwStats *sw_stats(void) { return &S.st; }

/* El estado de Kelvin (para capturar un cuadro con lo que venía de antes). */
size_t sw_state_size(void) { return sizeof(S); }
void sw_state_get(void *out) { memcpy(out, &S, sizeof(S)); }
void sw_state_set(const void *in)
{
    uint8_t *ram = S.ram;
    uint32_t ram_size = S.ram_size;
    SwDmaFn dma = S.dma;
    float(*vin)[16][4] = S.in;
    unsigned cap = S.cap, inl_cap = S.inl_cap;
    uint32_t *inl = S.inl;
    if (S.pok) {
        nv2a_vsh_program_destroy(&S.prog);
    }
    memcpy(&S, in, sizeof(S));
    g_c_lo = 0, g_c_hi = 191;
    ff_nuevo();
    S.ram = ram, S.ram_size = ram_size, S.dma = dma;
    S.in = vin, S.cap = cap, S.inl = inl, S.inl_cap = inl_cap;
    S.nin = S.ninl = 0;
    S.begun = false;
    memset(&S.prog, 0, sizeof(S.prog));
    S.pok = false;
    S.pdirty = true;
    memset(&S.st, 0, sizeof(S.st));
}

/* Saltar cuadros: sin dibujar (ni transformar vértices) hasta que se diga. */
static bool g_skip;
void sw_set_skip(bool skip) { g_skip = skip; }
bool sw_skipping(void) { return g_skip; }

/* Etapa 5: las pruebas de visibilidad (oclusión): cuántos píxeles pasaron la
 * prueba de Z desde CLEAR_REPORT_VALUE mientras ZPASS_PIXEL_COUNT_ENABLE está
 * puesto. Halo 2 las usa para las luces y sus destellos (con 0, nunca se ven). */
static bool g_zpass_on;
static uint64_t g_zpass_sw;

uint32_t sw_zpass_result(void)
{
    uint64_t n = g_zpass_sw + gpu_query_collect();
    return n > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)n;
}

static uint8_t *mem(uint32_t pa, uint32_t len)
{
    pa &= S.ram_size - 1;
    return pa + len <= S.ram_size ? S.ram + pa : NULL;
}

static float f32(uint32_t v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

/* ------------------------------------------------------------ atributos */

/* Un atributo de un arreglo: tipos del NV2A 0 UB_D3D (BGRA), 1 S1, 2 F,
 * 4 UB_OGL (RGBA), 5 S32K, 6 CMP (11:11:10 con signo). */
static void attr_conv(uint32_t fmt, const uint8_t *p, float o[4])
{
    unsigned type = fmt & 0xF, size = (fmt >> 4) & 0xF;
    o[0] = o[1] = o[2] = 0;
    o[3] = 1;
    switch (type) {
    case 0:
        if (size == 4) {
            o[0] = p[2] / 255.0f, o[1] = p[1] / 255.0f, o[2] = p[0] / 255.0f, o[3] = p[3] / 255.0f;
        } else {
            for (unsigned i = 0; i < size && i < 4; i++) {
                o[i] = p[i] / 255.0f;
            }
        }
        break;
    case 4:
        for (unsigned i = 0; i < size && i < 4; i++) {
            o[i] = p[i] / 255.0f;
        }
        break;
    case 1:
        for (unsigned i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            o[i] = (2.0f * s + 1.0f) / 65535.0f;
        }
        break;
    case 5:
        for (unsigned i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            o[i] = s;
        }
        break;
    case 2:
        for (unsigned i = 0; i < size && i < 4; i++) {
            memcpy(&o[i], p + 4 * i, 4);
        }
        break;
    case 6: {
        uint32_t w;
        memcpy(&w, p, 4);
        int32_t x = (int32_t)(w << 21) >> 21, y = (int32_t)(w << 10) >> 21, z = (int32_t)w >> 22;
        o[0] = x / 1023.0f, o[1] = y / 1023.0f, o[2] = z / 511.0f;
        break;
    }
    default:
        break;
    }
}

/* v0.18.77: un atributo de nv vértices seguidos (paso stride) a dst (paso so
 * floats): el tipo se mira una vez, no en cada vértice (attr_conv era el 17%
 * del trabajo del push buffer). Mismos valores que attr_conv. */
static float g_u8f[256];

#ifdef __aarch64__
#include <arm_neon.h>
/* v0.20.23: x / d con el redondeo exacto de la división, pero en tres cuentas
 * que no se esperan (dividir de a cuatro cuesta unos 30 ciclos en el A57): el
 * cociente por el recíproco, y su resto. Vale para todos los valores que salen
 * de estos formatos (tests/attr_test.c los prueba todos). */
static inline float32x4_t div_exacto(float32x4_t x, float32x4_t d, float32x4_t r)
{
    float32x4_t q = vmulq_f32(x, r);
    return vfmaq_f32(q, vfmsq_f32(x, q, d), r);
}

/* Los vértices v de a uno con NEON, los que se pueden leer enteros (n bytes de
 * una vez); devuelve cuántos hizo: el final, como siempre. */
static unsigned attr_conv_neon(unsigned type, unsigned size, const uint8_t *p, uint32_t stride, unsigned nv, float *dst, unsigned so)
{
    static const float k01[4] = {0, 0, 0, 1};
    static const uint32_t m_[5][4] = {{0}, {~0u, 0, 0, 0}, {~0u, ~0u, 0, 0}, {~0u, ~0u, ~0u, 0}, {~0u, ~0u, ~0u, ~0u}};
    unsigned nb = type == 2 ? size * 4 : type == 1 || type == 5 ? size * 2 : 4, rd = type == 2 ? 16 : type == 1 || type == 5 ? 8 : 4;
    if (size < 1 || size > 4 || (type > 2 && type != 4 && type != 5 && type != 6)) {
        return 0;
    }
    /* leer rd bytes en el vértice v no pasa del último byte del último vértice */
    unsigned n = nv;
    while (n && (uint64_t)(n - 1) * stride + rd > (uint64_t)(nv - 1) * stride + nb) {
        n--;
    }
    const float32x4_t z = vld1q_f32(k01);
    const uint32x4_t m = vld1q_u32(m_[size]);
#define CADA(expr) do { for (unsigned v = 0; v < n; v++, p += stride, dst += so) { vst1q_f32(dst, expr); } return n; } while (0)
    switch (type) {
    case 2:
        if (size == 4) {
            CADA(vreinterpretq_f32_u8(vld1q_u8(p)));
        }
        CADA(vbslq_f32(m, vreinterpretq_f32_u8(vld1q_u8(p)), z));
    case 5:
        CADA(vbslq_f32(m, vcvtq_f32_s32(vmovl_s16(vreinterpret_s16_u8(vld1_u8(p)))), z));
    case 1: {
        const float32x4_t d = vdupq_n_f32(65535.0f), r = vdupq_n_f32(1.0f / 65535.0f);
        CADA(vbslq_f32(m, div_exacto(vcvtq_f32_s32(vaddq_s32(vshll_n_s16(vreinterpret_s16_u8(vld1_u8(p)), 1), vdupq_n_s32(1))), d, r), z));
    }
    case 6: {
        static const int32_t sl[4] = {21, 10, 0, 0}, sr[4] = {-21, -21, -22, 0};
        static const float dv[4] = {1023.0f, 1023.0f, 511.0f, 1.0f}, rv[4] = {1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 511.0f, 1.0f};
        const int32x4_t l = vld1q_s32(sl), s = vld1q_s32(sr);
        const float32x4_t d = vld1q_f32(dv), r = vld1q_f32(rv);
        const uint32x4_t m3 = vld1q_u32(m_[3]);
        for (unsigned v = 0; v < n; v++, p += stride, dst += so) {
            int32_t w;
            memcpy(&w, p, 4);
            vst1q_f32(dst, vbslq_f32(m3, div_exacto(vcvtq_f32_s32(vshlq_s32(vshlq_s32(vdupq_n_s32(w), l), s)), d, r), z));
        }
        return n;
    }
    default: { /* 0 y 4: bytes; con tipo 0 y los cuatro, al revés (BGRA) */
        const float32x4_t d = vdupq_n_f32(255.0f), r = vdupq_n_f32(1.0f / 255.0f);
        static const uint8_t ida[8] = {0, 1, 2, 3, 0, 0, 0, 0}, bgra[8] = {2, 1, 0, 3, 0, 0, 0, 0};
        const uint8x8_t t = vld1_u8(type == 0 && size == 4 ? bgra : ida);
        for (unsigned v = 0; v < n; v++, p += stride, dst += so) {
            uint32_t w;
            memcpy(&w, p, 4);
            uint16x8_t h = vmovl_u8(vtbl1_u8(vcreate_u8(w), t));
            vst1q_f32(dst, vbslq_f32(m, div_exacto(vcvtq_f32_u32(vmovl_u16(vget_low_u16(h))), d, r), z));
        }
        return n;
    }
    }
#undef CADA
}
#endif

static void attr_conv_run(uint32_t fmt, const uint8_t *p, uint32_t stride, unsigned nv, float *dst, unsigned so)
{
    unsigned type = fmt & 0xF, size = (fmt >> 4) & 0xF;
#ifdef __aarch64__
    if (nv) {
        unsigned hechos = attr_conv_neon(type, size, p, stride, nv, dst, so);
        p += (size_t)hechos * stride, dst += (size_t)hechos * so, nv -= hechos;
        if (!nv) {
            return;
        }
    }
#endif
    if (!g_u8f[255]) {
        for (int i = 0; i < 256; i++) {
            g_u8f[i] = i / 255.0f;
        }
    }
    if (type == 0 && size == 4) { /* D3DCOLOR (BGRA) */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            dst[0] = g_u8f[p[2]], dst[1] = g_u8f[p[1]], dst[2] = g_u8f[p[0]], dst[3] = g_u8f[p[3]];
        }
        return;
    }
    if ((type == 0 || type == 4) && size >= 1 && size <= 4) { /* bytes normalizados, en orden */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = 1;
            for (unsigned i = 0; i < size; i++) {
                dst[i] = g_u8f[p[i]];
            }
        }
        return;
    }
    if (type == 2 && size >= 1 && size <= 4) { /* floats */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = 1;
            memcpy(dst, p, size * 4);
        }
        return;
    }
    if (type == 6) { /* normal comprimida 11:11:10 */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            uint32_t w;
            memcpy(&w, p, 4);
            int32_t x = (int32_t)(w << 21) >> 21, y = (int32_t)(w << 10) >> 21, z = (int32_t)w >> 22;
            dst[0] = x / 1023.0f, dst[1] = y / 1023.0f, dst[2] = z / 511.0f, dst[3] = 1.0f;
        }
        return;
    }
    if (type == 1 && size >= 1 && size <= 4) { /* shorts normalizados */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            int16_t sv[4] = {0, 0, 0, 0};
            memcpy(sv, p, size * 2u);
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = 1;
            for (unsigned i = 0; i < size; i++) {
                dst[i] = (2.0f * sv[i] + 1.0f) / 65535.0f;
            }
        }
        return;
    }
    if (type == 5 && size >= 1 && size <= 4) { /* shorts */
        for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
            int16_t sv[4] = {0, 0, 0, 0};
            memcpy(sv, p, size * 2u);
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = 1;
            for (unsigned i = 0; i < size; i++) {
                dst[i] = (float)sv[i];
            }
        }
        return;
    }
    for (unsigned v = 0; v < nv; v++, p += stride, dst += so) {
        attr_conv(fmt, p, dst);
    }
}

static unsigned attr_bytes(uint32_t fmt)
{
    unsigned type = fmt & 0xF, size = (fmt >> 4) & 0xF;
    if (!size) {
        return 0;
    }
    if (type == 6) {
        return 4;
    }
    return size * (type == 2 ? 4u : (type == 1 || type == 5) ? 2u : 1u);
}

static uint32_t *g_idx;
static unsigned g_nidx, g_idx_cap;
static void idx_materialize(void);

/* El lugar del siguiente vértice (ya con los valores actuales); NULL: no cabe.
 * Etapa 5: se llena ahí mismo, sin copias de paso. */
static float (*next_vertex(void))[4]
{
    if (g_nidx) {
        idx_materialize(); /* los índices pendientes van antes */
    }
    if (S.nin >= S.cap) {
        if (S.cap >= MAX_VERTS) {
            return NULL;
        }
        unsigned nc = S.cap ? S.cap * 2 : 1024;
        void *n = realloc(S.in, (size_t)nc * sizeof(*S.in));
        if (!n) {
            return NULL;
        }
        S.in = n;
        S.cap = nc;
    }
    float(*v)[4] = S.in[S.nin++];
    memcpy(v, S.cur, sizeof(float) * 64);
    return v;
}

static bool push_vertex(const float v[16][4])
{
    float(*d)[4] = next_vertex();
    if (!d) {
        return false;
    }
    if ((const float *)v != &S.cur[0][0]) {
        memcpy(d, v, sizeof(float) * 64);
    }
    return true;
}

/* Etapa 5: los índices de ARRAY_ELEMENT / DRAW_ARRAYS se guardan y los
 * vértices se arman al dibujar: solo los atributos que el vertex shader usa,
 * cada vértice una vez (con índices para la GPU). Si hay que hacerlo como
 * antes (la CPU), se arman todos (idx_materialize). */

static void array_vertex_fetch(uint32_t i);

/* El vértice i de los arreglos (los atributos sin arreglo: su valor actual). */
static void array_vertex(uint32_t i)
{
    if (g_skip) {
        return;
    }
    if (S.nin) { /* ya hay vértices armados (mezcla): como antes */
        array_vertex_fetch(i);
        return;
    }
    if (g_nidx >= g_idx_cap) {
        if (g_idx_cap >= MAX_VERTS) {
            return;
        }
        unsigned nc = g_idx_cap ? g_idx_cap * 2 : 4096;
        void *n = realloc(g_idx, (size_t)nc * 4);
        if (!n) {
            array_vertex_fetch(i);
            return;
        }
        g_idx = n;
        g_idx_cap = nc;
    }
    g_idx[g_nidx++] = i;
}

/* v0.18.92: un tramo de ARRAY_ELEMENT16 (dos índices por palabra) o de
 * INLINE_ARRAY de una vez (lo mismo que sw_method con cada palabra). */
void sw_array_elements16(const uint32_t *w, unsigned n)
{
    if (!S.ram || g_skip) {
        return;
    }
    ZONE_SET(Z_METH);
    if (!S.nin && g_nidx + 2u * n <= g_idx_cap) {
        uint32_t *o = g_idx + g_nidx;
        for (unsigned i = 0; i < n; i++) {
            uint32_t v = w[i];
            o[2 * i] = v & 0xFFFF;
            o[2 * i + 1] = v >> 16;
        }
        g_nidx += 2 * n;
    } else {
        for (unsigned i = 0; i < n; i++) {
            array_vertex(w[i] & 0xFFFF);
            array_vertex(w[i] >> 16);
        }
    }
    ZONE_END();
}

void sw_inline_words(const uint32_t *w, unsigned n)
{
    if (!S.ram) {
        return;
    }
    if (S.ninl + n > S.inl_cap) {
        unsigned nc = S.inl_cap ? S.inl_cap : 4096;
        while (nc < S.ninl + n && nc < (1u << 22)) {
            nc *= 2;
        }
        if (nc > S.inl_cap) {
            void *p = realloc(S.inl, nc * 4u);
            if (p) {
                S.inl = p;
                S.inl_cap = nc;
            }
        }
        if (S.ninl + n > S.inl_cap) {
            n = S.inl_cap > S.ninl ? S.inl_cap - S.ninl : 0;
        }
    }
    memcpy(S.inl + S.ninl, w, (size_t)n * 4);
    S.ninl += n;
}

static void array_vertex_fetch(uint32_t i)
{
    float(*v)[4] = next_vertex();
    if (!v) {
        return;
    }
    for (int a = 0; a < 16; a++) {
        uint32_t fmt = S.va_fmt[a];
        unsigned n = attr_bytes(fmt);
        if (!n) {
            continue;
        }
        uint32_t base = (S.va_off[a] & 0x80000000u) ? S.dma_vb : S.dma_va;
        uint32_t stride = fmt >> 8;
        const uint8_t *p = mem(base + (S.va_off[a] & 0x7FFFFFFFu) + i * stride, n);
        if (p) {
            attr_conv(fmt, p, v[a]);
        }
    }
}

static void idx_materialize(void)
{
    unsigned n = g_nidx;
    g_nidx = 0;
    for (unsigned k = 0; k < n; k++) {
        array_vertex_fetch(g_idx[k]);
    }
}

/* Los vértices de INLINE_ARRAY: los atributos con tamaño, en orden. */
static void inline_vertices(void)
{
    unsigned vbytes = 0;
    for (int a = 0; a < 16; a++) {
        vbytes += attr_bytes(S.va_fmt[a]);
    }
    if (!vbytes) {
        return;
    }
    const uint8_t *p = (const uint8_t *)S.inl;
    unsigned total = S.ninl * 4;
    for (unsigned at = 0; at + vbytes <= total; at += vbytes) {
        float v[16][4];
        memcpy(v, S.cur, sizeof(v));
        unsigned o = at;
        for (int a = 0; a < 16; a++) {
            unsigned n = attr_bytes(S.va_fmt[a]);
            if (n) {
                attr_conv(S.va_fmt[a], p + o, v[a]);
                o += n;
            }
        }
        push_vertex(v);
    }
    S.ninl = 0;
}

/* --------------------------------------------------------------- texturas */

typedef struct Tex {
    const uint8_t *base;
    uint32_t w, h, pitch, fmt;
    bool linear, normalized, bilinear;
    unsigned au, av;
    uint32_t *xm, *ym;   /* direcciones swizzle por x y por y */
    bool cube;
    uint32_t face_bytes; /* cubo: lo que ocupa cada cara con sus mipmaps */
    uint32_t bytes;      /* todo lo que ocupa (para la GPU: el hash del contenido) */
    const uint8_t *pal;  /* P8: la paleta (A8R8G8B8) */
    unsigned pal_n;
    uint32_t depth;      /* v0.20.15: textura 3D: sus capas (0: no lo es) */
    uint32_t slice;      /* y la que se lee */
    unsigned aw;
    uint8_t sgn;         /* v0.20.16: componentes con signo (1 R, 2 G, 4 B, 8 A) */
} Tex;

static unsigned sgn_comps(unsigned fmt, uint32_t filter);

/* v0.20.15: el bloque DXT (bx, by) de la capa puesta. En una textura 3D los
 * bloques van de a grupos de hasta 4 capas: el mismo bloque de cada una,
 * seguidos (como xemu, s3tc.c). Leída como plana salía hecha cuadritos (los
 * brillos del bar de Conker). */
static const uint8_t *dxt_block(const Tex *t, uint32_t bx, uint32_t by, unsigned bs)
{
    uint32_t bw = (t->w + 3) / 4, n = by * bw + bx;
    if (t->depth) {
        uint32_t g = t->slice & ~3u, sub = t->depth - g < 4 ? t->depth - g : 4;
        n = g * bw * ((t->h + 3) / 4) + n * sub + (t->slice & 3);
    }
    return t->base + n * bs;
}

/* el texel (x, y) de la capa puesta de una textura 3D con swizzle: los bits
 * de las tres coordenadas, intercalados */
static uint32_t swz3(const Tex *t, uint32_t x, uint32_t y)
{
    uint32_t a = 0, bit = 1;
    for (uint32_t i = 1; i < t->w || i < t->h || i < t->depth; i <<= 1) {
        if (i < t->w) a |= x & i ? bit : 0, bit <<= 1;
        if (i < t->h) a |= y & i ? bit : 0, bit <<= 1;
        if (i < t->depth) a |= t->slice & i ? bit : 0, bit <<= 1;
    }
    return a;
}

/* Las tablas swizzle de cada etapa de textura: cada etapa las suyas (si se
 * compartían, una textura de otro tamaño en otra etapa liberaba las de la
 * primera y esta leía memoria liberada: direcciones basura, cierre). */
static struct {
    uint32_t *x, *y;
    uint32_t w, h;
} g_swz[5]; /* [4]: el de gpu_decode (el hilo de la GPU) */

static void swz_tables_slot(int s, uint32_t w, uint32_t h, uint32_t **xm, uint32_t **ym);

/* v0.18.77: las del hilo del juego, guardadas por tamaño (antes, dos
 * texturas de distinto tamaño en la misma etapa las rehacían en cada dibujo:
 * 11% del trabajo del push buffer). Se echa la menos usada; un dibujo usa a
 * lo sumo 4, así que nunca se echa una del mismo dibujo. */
#define SWZ_CACHE 32
static struct {
    uint32_t *x, *y;
    uint32_t w, h;
    unsigned used;
} g_swzc[SWZ_CACHE];
static unsigned g_swzc_tick;

static void swz_tables(int s, uint32_t w, uint32_t h, uint32_t **xm, uint32_t **ym)
{
    if (s >= 4) {
        swz_tables_slot(s, w, h, xm, ym);
        return;
    }
    int lru = 0;
    for (int i = 0; i < SWZ_CACHE; i++) {
        if (g_swzc[i].x && g_swzc[i].w == w && g_swzc[i].h == h) {
            g_swzc[i].used = ++g_swzc_tick;
            *xm = g_swzc[i].x;
            *ym = g_swzc[i].y;
            return;
        }
        if (g_swzc[i].used < g_swzc[lru].used) {
            lru = i;
        }
    }
    /* se arma en la ranura de la etapa y se pasa al caché */
    swz_tables_slot(s, w, h, xm, ym);
    if (!*xm || !*ym) {
        return;
    }
    free(g_swzc[lru].x);
    free(g_swzc[lru].y);
    g_swzc[lru].x = g_swz[s].x;
    g_swzc[lru].y = g_swz[s].y;
    g_swzc[lru].w = w;
    g_swzc[lru].h = h;
    g_swzc[lru].used = ++g_swzc_tick;
    g_swz[s].x = g_swz[s].y = NULL; /* ahora son del caché */
    g_swz[s].w = g_swz[s].h = 0;
}

static void swz_tables_slot(int s, uint32_t w, uint32_t h, uint32_t **xm, uint32_t **ym)
{
    if (w != g_swz[s].w || h != g_swz[s].h || !g_swz[s].x || !g_swz[s].y) {
        free(g_swz[s].x);
        free(g_swz[s].y);
        uint32_t *tx = malloc(w * 4), *ty = malloc(h * 4);
        g_swz[s].x = tx;
        g_swz[s].y = ty;
        g_swz[s].w = w;
        g_swz[s].h = h;
        uint32_t mx = 0, my = 0;
        for (uint32_t i = 1, bit = 1; i < w || i < h; i <<= 1) {
            if (i < w) {
                mx |= bit;
                bit <<= 1;
            }
            if (i < h) {
                my |= bit;
                bit <<= 1;
            }
        }
        for (uint32_t x = 0; tx && x < w; x++) {
            uint32_t r = 0;
            for (uint32_t b = 1, sh = 0; b <= mx; b <<= 1) {
                if (mx & b) {
                    r |= ((x >> sh++) & 1) ? b : 0;
                }
            }
            tx[x] = r;
        }
        for (uint32_t y = 0; ty && y < h; y++) {
            uint32_t r = 0;
            for (uint32_t b = 1, sh = 0; b <= my; b <<= 1) {
                if (my & b) {
                    r |= ((y >> sh++) & 1) ? b : 0;
                }
            }
            ty[y] = r;
        }
    }
    *xm = g_swz[s].x;
    *ym = g_swz[s].y;
}

static bool fmt_linear(uint32_t f)
{
    return (f >= 0x10 && f <= 0x13) || f == 0x16 || f == 0x17 || (f >= 0x1B && f <= 0x20) || f == 0x24 || f == 0x25 || f == 0x3F ||
           f == 0x40 || f == 0x41 || (f >= 0x2E && f <= 0x31);
}

static unsigned fmt_bpp(uint32_t f)
{
    switch (f) {
    case 0x00: case 0x01: case 0x13: case 0x1B: case 0x19: case 0x1F: case 0x0B: return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1C: case 0x1D:
    case 0x1A: case 0x20: case 0x24: case 0x25: case 0x27: case 0x28: case 0x29:
    case 0x16: case 0x17: case 0x2C: case 0x2D: case 0x30: case 0x31: return 2;
    default: return 4;
    }
}

static bool tex_setup(int s, Tex *t)
{
    uint32_t fmtw = S.t_fmt[s];
    uint32_t base = (fmtw & 3) == 2 ? S.dma_b : S.dma_a;
    t->fmt = (fmtw >> 8) & 0xFF;
    t->linear = fmt_linear(t->fmt);
    if (t->linear) {
        t->w = S.t_rect[s] >> 16;
        t->h = S.t_rect[s] & 0xFFFF;
        t->pitch = S.t_ctl1[s] >> 16;
        t->normalized = false;
    } else {
        t->w = 1u << ((fmtw >> 20) & 0xF);
        t->h = 1u << ((fmtw >> 24) & 0xF);
        t->pitch = 0;
        t->normalized = true;
    }
    if (!t->w || !t->h || t->w > 4096 || t->h > 4096) {
        return false;
    }
    uint32_t bytes;
    bool dxt = t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F;
    if (dxt) {
        bytes = ((t->w + 3) / 4) * ((t->h + 3) / 4) * (t->fmt == 0x0C ? 8 : 16);
    } else if (t->linear) {
        if (t->pitch < t->w * fmt_bpp(t->fmt)) {
            return false; /* el pitch no alcanza para una fila: se leería fuera */
        }
        bytes = t->pitch * t->h;
    } else {
        bytes = t->w * t->h * fmt_bpp(t->fmt);
    }
    /* cubo: seis caras seguidas, cada una con su cadena de mipmaps,
     * alineadas a 128 bytes */
    t->cube = (fmtw >> 2) & 1;
    t->face_bytes = 0;
    t->depth = t->slice = 0;
    if (((fmtw >> 4) & 0xF) == 3 && !t->linear && !t->cube) {
        t->depth = 1u << ((fmtw >> 28) & 0xF);
        if (t->depth > 512) {
            return false;
        }
        bytes *= t->depth;
    }
    if (t->cube && !t->linear) {
        unsigned levels = (fmtw >> 16) & 0xF;
        uint32_t fb = 0, w = t->w, h = t->h;
        for (unsigned l = 0; l < (levels ? levels : 1); l++) {
            if (dxt) {
                fb += ((w + 3) / 4) * ((h + 3) / 4) * (t->fmt == 0x0C ? 8 : 16);
            } else {
                fb += w * h * fmt_bpp(t->fmt);
            }
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
        t->face_bytes = (fb + 127) & ~127u;
        bytes = t->face_bytes * 6;
    } else {
        t->cube = false;
    }
    t->bytes = bytes;
    t->base = mem(base + S.t_off[s], bytes);
    if (!t->base) {
        return false;
    }
    t->pal = NULL;
    if (t->fmt == 0x0B) {
        uint32_t pv = S.t_pal[s];
        t->pal_n = 256u >> ((pv >> 2) & 3);
        t->pal = mem(((pv & 3) ? S.dma_b : S.dma_a) + (pv & ~0x3Fu), t->pal_n * 4);
    }
    t->xm = t->ym = NULL;
    if (!t->linear && !dxt && !t->depth) {
        swz_tables(s, t->w, t->h, &t->xm, &t->ym);
        if (!t->xm || !t->ym) {
            return false;
        }
    }
    t->au = S.t_addr[s] & 0xF;
    t->av = (S.t_addr[s] >> 8) & 0xF;
    t->aw = (S.t_addr[s] >> 16) & 0xF;
    t->sgn = (uint8_t)sgn_comps(t->fmt, S.t_filter[s]);
    t->bilinear = ((S.t_filter[s] >> 24) & 0xF) == 2;
    return true;
}

static void rgb565(uint16_t p, float c[4])
{
    c[0] = (p >> 11) / 31.0f, c[1] = ((p >> 5) & 63) / 63.0f, c[2] = (p & 31) / 31.0f, c[3] = 1;
}

static void dxt_texel(const Tex *t, uint32_t x, uint32_t y, float c[4])
{
    unsigned bs = t->fmt == 0x0C ? 8 : 16;
    const uint8_t *b = dxt_block(t, x / 4, y / 4, bs);
    const uint8_t *cb = t->fmt == 0x0C ? b : b + 8;
    uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
    unsigned idx = (cb[4 + (y & 3)] >> (2 * (x & 3))) & 3;
    float a[4], bb[4];
    rgb565(c0, a);
    rgb565(c1, bb);
    float alpha = 1;
    if (idx == 0) {
        memcpy(c, a, sizeof(a));
    } else if (idx == 1) {
        memcpy(c, bb, sizeof(bb));
    } else if (c0 > c1 || t->fmt != 0x0C) {
        float f = idx == 2 ? 2.0f / 3 : 1.0f / 3;
        for (int i = 0; i < 3; i++) {
            c[i] = a[i] * f + bb[i] * (1 - f);
        }
    } else if (idx == 2) {
        for (int i = 0; i < 3; i++) {
            c[i] = (a[i] + bb[i]) / 2;
        }
    } else {
        c[0] = c[1] = c[2] = 0;
        alpha = 0;
    }
    if (t->fmt == 0x0E) {
        unsigned n = (b[(y & 3) * 2 + (x & 3) / 2] >> (4 * (x & 1))) & 0xF;
        alpha = n / 15.0f;
    } else if (t->fmt == 0x0F) {
        unsigned a0 = b[0], a1 = b[1];
        uint64_t bits = 0;
        for (int i = 0; i < 6; i++) {
            bits |= (uint64_t)b[2 + i] << (8 * i);
        }
        unsigned ai = (bits >> (3 * ((y & 3) * 4 + (x & 3)))) & 7;
        float v;
        if (ai == 0) {
            v = (float)a0;
        } else if (ai == 1) {
            v = (float)a1;
        } else if (a0 > a1) {
            v = ((8 - ai) * a0 + (ai - 1) * a1) / 7.0f;
        } else if (ai < 6) {
            v = ((6 - ai) * a0 + (ai - 1) * a1) / 5.0f;
        } else {
            v = ai == 6 ? 0 : 255;
        }
        alpha = v / 255.0f;
    }
    c[3] = alpha;
}

static void texel(const Tex *t, uint32_t x, uint32_t y, float c[4])
{
    if (t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F) {
        dxt_texel(t, x, y, c);
        return;
    }
    unsigned bpp = fmt_bpp(t->fmt);
    const uint8_t *p;
    if (t->linear) {
        if (t->fmt == 0x24 || t->fmt == 0x25) { /* YUY2 / UYVY: dos píxeles en 4 bytes */
            const uint8_t *q = t->base + y * t->pitch + (x & ~1u) * 2;
            float Y, U, V;
            if (t->fmt == 0x24) {
                Y = q[(x & 1) * 2], U = q[1], V = q[3];
            } else {
                Y = q[1 + (x & 1) * 2], U = q[0], V = q[2];
            }
            Y = (Y - 16) * 1.164f, U -= 128, V -= 128;
            c[0] = clamp01((Y + 1.596f * V) / 255);
            c[1] = clamp01((Y - 0.392f * U - 0.813f * V) / 255);
            c[2] = clamp01((Y + 2.017f * U) / 255);
            c[3] = 1;
            return;
        }
        p = t->base + y * t->pitch + x * bpp;
    } else {
        p = t->base + (t->depth ? swz3(t, x, y) : t->xm[x] | t->ym[y]) * bpp;
    }
    uint32_t v = bpp == 4 ? (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24)
                          : bpp == 2 ? (uint32_t)(p[0] | p[1] << 8) : p[0];
    switch (t->fmt) {
    case 0x00: case 0x13: c[0] = c[1] = c[2] = v / 255.0f, c[3] = 1; break;          /* Y8 */
    case 0x01: case 0x1B: c[0] = c[1] = c[2] = c[3] = v / 255.0f; break;             /* AY8 */
    case 0x19: case 0x1F: c[0] = c[1] = c[2] = 1, c[3] = v / 255.0f; break;          /* A8 */
    case 0x1A: case 0x20: c[0] = c[1] = c[2] = (v & 0xFF) / 255.0f, c[3] = (v >> 8) / 255.0f; break;
    case 0x02: case 0x10:                                                             /* A1R5G5B5 */
        c[0] = ((v >> 10) & 31) / 31.0f, c[1] = ((v >> 5) & 31) / 31.0f, c[2] = (v & 31) / 31.0f;
        c[3] = (v >> 15) ? 1.0f : 0.0f;
        break;
    case 0x03: case 0x1C:
        c[0] = ((v >> 10) & 31) / 31.0f, c[1] = ((v >> 5) & 31) / 31.0f, c[2] = (v & 31) / 31.0f, c[3] = 1;
        break;
    case 0x04: case 0x1D:
        c[0] = ((v >> 8) & 15) / 15.0f, c[1] = ((v >> 4) & 15) / 15.0f, c[2] = (v & 15) / 15.0f;
        c[3] = (v >> 12) / 15.0f;
        break;
    case 0x05: case 0x11: rgb565((uint16_t)v, c); break;
    case 0x07: case 0x1E:
        c[0] = ((v >> 16) & 255) / 255.0f, c[1] = ((v >> 8) & 255) / 255.0f, c[2] = (v & 255) / 255.0f, c[3] = 1;
        break;
    case 0x3A: case 0x3F: /* A8B8G8R8 */
        c[0] = (v & 255) / 255.0f, c[1] = ((v >> 8) & 255) / 255.0f, c[2] = ((v >> 16) & 255) / 255.0f;
        c[3] = (v >> 24) / 255.0f;
        break;
    case 0x3B: case 0x40: /* B8G8R8A8 */
        c[3] = (v & 255) / 255.0f;
        c[0] = ((v >> 8) & 255) / 255.0f, c[1] = ((v >> 16) & 255) / 255.0f, c[2] = (v >> 24) / 255.0f;
        break;
    case 0x3C: case 0x41: /* R8G8B8A8 */
        c[0] = (v >> 24) / 255.0f, c[1] = ((v >> 16) & 255) / 255.0f, c[2] = ((v >> 8) & 255) / 255.0f;
        c[3] = (v & 255) / 255.0f;
        break;
    case 0x28: case 0x17: /* G8B8: rojo como el azul y alfa como el verde (xemu) */
        c[0] = c[2] = (v & 255) / 255.0f, c[1] = c[3] = (v >> 8) / 255.0f;
        break;
    case 0x29: case 0x16: /* R8B8 */
        c[0] = c[3] = (v >> 8) / 255.0f, c[1] = c[2] = (v & 255) / 255.0f;
        break;
    case 0x27: /* R6G5B5 (L6V5U5): verde y azul con signo, en complemento a dos */
        c[0] = ((v >> 10) & 63) / 63.0f;
        c[1] = (float)((((((v >> 5) & 31) ^ 16) * 255 / 31) - 128) & 255) / 255.0f;
        c[2] = (float)((((v & 31) ^ 16) * 255 / 31 - 128) & 255) / 255.0f;
        c[3] = 1;
        break;
    case 0x0B: /* con paleta (A8R8G8B8) */
        if (t->pal) {
            const uint8_t *e = t->pal + (v < t->pal_n ? v : t->pal_n - 1) * 4;
            c[0] = e[2] / 255.0f, c[1] = e[1] / 255.0f, c[2] = e[0] / 255.0f, c[3] = e[3] / 255.0f;
        } else {
            c[0] = c[1] = c[2] = v / 255.0f, c[3] = 1;
        }
        break;
    case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31:
        /* v0.20.38: un mapa de sombras: la gráfica compara y da 1 (con luz) o 0.
         * Todavía no se compara: con luz. */
        c[0] = c[1] = c[2] = c[3] = 1;
        break;
    default: /* A8R8G8B8 y los demás de 32 bits */
        c[0] = ((v >> 16) & 255) / 255.0f, c[1] = ((v >> 8) & 255) / 255.0f, c[2] = (v & 255) / 255.0f;
        c[3] = (v >> 24) / 255.0f;
        break;
    }
}

static int32_t addr_mode(int32_t i, uint32_t n, unsigned mode)
{
    switch (mode) {
    case 1: /* WRAP */
        i %= (int32_t)n;
        return i < 0 ? i + (int32_t)n : i;
    case 2: { /* MIRROR */
        int32_t p = (int32_t)n * 2;
        i %= p;
        if (i < 0) {
            i += p;
        }
        return i >= (int32_t)n ? p - 1 - i : i;
    }
    default: /* los clamp */
        return i < 0 ? 0 : i >= (int32_t)n ? (int32_t)n - 1 : i;
    }
}

static void sample(const Tex *t, float u, float v, float c[4]);

/* v0.20.15: una textura 3D: las dos capas vecinas, mezcladas */
static void sample3(const Tex *t, float u, float v, float w, float c[4])
{
    if (!t->depth) {
        sample(t, u, v, c);
        return;
    }
    Tex q = *t;
    w = isfinite(w) ? fmaxf(fminf(w, 1e5f), -1e5f) * t->depth : 0;
    if (!t->bilinear) {
        q.slice = (uint32_t)addr_mode((int32_t)floorf(w), t->depth, t->aw);
        sample(&q, u, v, c);
        return;
    }
    w -= 0.5f;
    float fw = floorf(w), dw = w - fw, b[4];
    q.slice = (uint32_t)addr_mode((int32_t)fw, t->depth, t->aw);
    sample(&q, u, v, c);
    q.slice = (uint32_t)addr_mode((int32_t)fw + 1, t->depth, t->aw);
    sample(&q, u, v, b);
    for (int i = 0; i < 4; i++) {
        c[i] += (b[i] - c[i]) * dw;
    }
}

/* v0.20.16: SET_TEXTURE_FILTER, bits 28 a 31: los componentes que guardan
 * números con signo (-1 a 1, en complemento a dos). Leídos como si no lo
 * tuvieran, un -0.01 es 0.99: los materiales con brillo de Conker salían
 * blancos y de colores de arcoíris. */
static unsigned sgn_comps(unsigned fmt, uint32_t filter)
{
    unsigned m = (filter >> 29 & 1) | (filter >> 30 & 1) << 1 | (filter >> 31) << 2 | (filter >> 28 & 1) << 3;
    switch (fmt) {
    case 0x06: case 0x12: case 0x16: case 0x17: case 0x28: case 0x29: case 0x3A: case 0x3B: case 0x3C: case 0x3F: case 0x40: case 0x41:
        return m;
    case 0x07: case 0x1E:
        return m & 7;
    case 0x27:
        return m & 6;
    default:
        return 0;
    }
}

static void texel_s(const Tex *t, uint32_t x, uint32_t y, float c[4])
{
    texel(t, x, y, c);
    for (int i = 0; t->sgn && i < 4; i++) {
        if (t->sgn >> i & 1) {
            int b = (int)(c[i] * 255 + 0.5f);
            b = b >= 128 ? b - 256 : b;
            c[i] = b < -127 ? -1 : b / 127.0f;
        }
    }
}

static void sample(const Tex *t, float u, float v, float c[4])
{
    if (t->normalized) {
        u *= t->w;
        v *= t->h;
    }
    if (!isfinite(u) || !isfinite(v)) {
        u = v = 0;
    }
    u = fmaxf(fminf(u, 1e8f), -1e8f);
    v = fmaxf(fminf(v, 1e8f), -1e8f);
    if (!t->bilinear) {
        int32_t x = addr_mode((int32_t)floorf(u), t->w, t->au), y = addr_mode((int32_t)floorf(v), t->h, t->av);
        texel_s(t, (uint32_t)x, (uint32_t)y, c);
        return;
    }
    u -= 0.5f;
    v -= 0.5f;
    float fu = floorf(u), fv = floorf(v), du = u - fu, dv = v - fv;
    int32_t x0 = addr_mode((int32_t)fu, t->w, t->au), x1 = addr_mode((int32_t)fu + 1, t->w, t->au);
    int32_t y0 = addr_mode((int32_t)fv, t->h, t->av), y1 = addr_mode((int32_t)fv + 1, t->h, t->av);
    float a[4], b[4], d[4], e[4];
    texel_s(t, (uint32_t)x0, (uint32_t)y0, a);
    texel_s(t, (uint32_t)x1, (uint32_t)y0, b);
    texel_s(t, (uint32_t)x0, (uint32_t)y1, d);
    texel_s(t, (uint32_t)x1, (uint32_t)y1, e);
    for (int i = 0; i < 4; i++) {
        float top = a[i] + (b[i] - a[i]) * du, bot = d[i] + (e[i] - d[i]) * du;
        c[i] = top + (bot - top) * dv;
    }
}

/* -------------------------------------------------------------- combiners */

static void unpack_argb(uint32_t v, float c[4])
{
    c[0] = ((v >> 16) & 255) / 255.0f, c[1] = ((v >> 8) & 255) / 255.0f, c[2] = (v & 255) / 255.0f;
    c[3] = (v >> 24) / 255.0f;
}

static float map_in(float x, unsigned map)
{
    switch (map) {
    case 0: return x < 0 ? 0 : x;                       /* UNSIGNED_IDENTITY */
    case 1: return 1 - clamp01(x);                      /* UNSIGNED_INVERT */
    case 2: return 2 * (x < 0 ? 0 : x) - 1;             /* EXPAND_NORMAL */
    case 3: return -2 * (x < 0 ? 0 : x) + 1;            /* EXPAND_NEGATE */
    case 4: return (x < 0 ? 0 : x) - 0.5f;              /* HALFBIAS_NORMAL */
    case 5: return -(x < 0 ? 0 : x) + 0.5f;             /* HALFBIAS_NEGATE */
    case 6: return x;                                   /* SIGNED_IDENTITY */
    default: return -x;                                 /* SIGNED_NEGATE */
    }
}

/* Un registro de entrada (8 bits: registro 3:0, alfa 4, mapeo 7:5) para la
 * parte RGB (rgb = 1) o la de alfa. */
static void comb_in(float R[16][4], unsigned sel, bool rgb, float *o)
{
    const float *r = R[sel & 0xF];
    bool alpha = (sel >> 4) & 1;
    unsigned map = (sel >> 5) & 7;
    if (rgb) {
        for (int i = 0; i < 3; i++) {
            o[i] = map_in(alpha ? r[3] : r[i], map);
        }
    } else {
        o[0] = map_in(alpha ? r[3] : r[2], map);
    }
}

static float comb_op(float x, unsigned op)
{
    switch (op) {
    case 1: x -= 0.5f; break;
    case 2: x *= 2; break;
    case 3: x = (x - 0.5f) * 2; break;
    case 4: x *= 4; break;
    case 6: x *= 0.5f; break;
    default: break;
    }
    return x < -1 ? -1 : x > 1 ? 1 : x;
}

static void combine(float R[16][4], float out[4])
{
    unsigned n = S.cctl & 0xFF;
    if (n > 8) {
        n = 8;
    }
    bool per_stage = (S.cctl >> 12) & 1;
    bool mux_msb = (S.cctl >> 8) & 1;
    for (unsigned s = 0; s < n; s++) {
        unpack_argb(S.factor0[per_stage ? s : 0], R[1]);
        unpack_argb(S.factor1[per_stage ? s : 0], R[2]);
        /* RGB */
        float a[3], b[3], c[3], d[3];
        uint32_t icw = S.c_icw[s], ocw = S.c_ocw[s];
        comb_in(R, icw >> 24, true, a);
        comb_in(R, (icw >> 16) & 0xFF, true, b);
        comb_in(R, (icw >> 8) & 0xFF, true, c);
        comb_in(R, icw & 0xFF, true, d);
        float ab[3], cd[3], sum[3];
        bool abdot = (ocw >> 13) & 1, cddot = (ocw >> 12) & 1, mux = (ocw >> 14) & 1;
        unsigned op = (ocw >> 15) & 7;
        float dab = a[0] * b[0] + a[1] * b[1] + a[2] * b[2], dcd = c[0] * d[0] + c[1] * d[1] + c[2] * d[2];
        float r0a = R[12][3];
        bool sel_cd = mux_msb ? r0a >= 0.5f : ((int)(r0a * 255) & 1);
        for (int i = 0; i < 3; i++) {
            ab[i] = comb_op(abdot ? dab : a[i] * b[i], op);
            cd[i] = comb_op(cddot ? dcd : c[i] * d[i], op);
            sum[i] = comb_op(mux ? (sel_cd ? (cddot ? dcd : c[i] * d[i]) : (abdot ? dab : a[i] * b[i]))
                                 : (abdot ? dab : a[i] * b[i]) + (cddot ? dcd : c[i] * d[i]),
                             op);
        }
        /* alfa */
        float aa, ba, ca, da;
        uint32_t aicw = S.a_icw[s], aocw = S.a_ocw[s];
        comb_in(R, aicw >> 24, false, &aa);
        comb_in(R, (aicw >> 16) & 0xFF, false, &ba);
        comb_in(R, (aicw >> 8) & 0xFF, false, &ca);
        comb_in(R, aicw & 0xFF, false, &da);
        unsigned aop = (aocw >> 15) & 7;
        float aab = comb_op(aa * ba, aop), acd = comb_op(ca * da, aop);
        float asum = comb_op(((aocw >> 14) & 1) ? (sel_cd ? ca * da : aa * ba) : aa * ba + ca * da, aop);
        /* escribir (las salidas de RGB y luego las de alfa) */
        unsigned dcd_r = ocw & 0xF, dab_r = (ocw >> 4) & 0xF, dsum_r = (ocw >> 8) & 0xF;
        if (dcd_r) {
            memcpy(R[dcd_r], cd, sizeof(cd));
            if ((ocw >> 19) & 1) {
                R[dcd_r][3] = cd[2];
            }
        }
        if (dab_r) {
            memcpy(R[dab_r], ab, sizeof(ab));
            if ((ocw >> 18) & 1) {
                R[dab_r][3] = ab[2];
            }
        }
        if (dsum_r) {
            memcpy(R[dsum_r], sum, sizeof(sum));
        }
        unsigned acd_r = aocw & 0xF, aab_r = (aocw >> 4) & 0xF, asum_r = (aocw >> 8) & 0xF;
        if (acd_r) {
            R[acd_r][3] = acd;
        }
        if (aab_r) {
            R[aab_r][3] = aab;
        }
        if (asum_r) {
            R[asum_r][3] = asum;
        }
    }
    /* el combinador final: A*B + (1-A)*C + D, alfa G */
    /* v0.18.70: sus constantes C0 y C1 son las de SET_SPECULAR_FOG_FACTOR
     * (no las de la última etapa), y V1 + R0 puede llevar cada uno invertido */
    unpack_argb(S.fc0, R[1]);
    unpack_argb(S.fc1, R[2]);
    for (int i = 0; i < 3; i++) {
        float v1 = clamp01(R[5][i]), r0 = clamp01(R[12][i]);
        if (S.fcw1 & 0x40) {
            v1 = 1 - v1;
        }
        if (S.fcw1 & 0x20) {
            r0 = 1 - r0;
        }
        R[14][i] = v1 + r0; /* V1 + R0 */
    }
    float e[3], f[3];
    comb_in(R, S.fcw1 >> 24, true, e);
    comb_in(R, (S.fcw1 >> 16) & 0xFF, true, f);
    for (int i = 0; i < 3; i++) {
        R[15][i] = e[i] * f[i];
    }
    float A[3], B[3], C[3], D[3], G;
    /* en el final el mapeo solo puede invertir (bit 5) */
    comb_in(R, (S.fcw0 >> 24) & 0x3F, true, A);
    comb_in(R, (S.fcw0 >> 16) & 0x3F, true, B);
    comb_in(R, (S.fcw0 >> 8) & 0x3F, true, C);
    comb_in(R, S.fcw0 & 0x3F, true, D);
    comb_in(R, (S.fcw1 >> 8) & 0x3F, false, &G);
    for (int i = 0; i < 3; i++) {
        A[i] = clamp01(A[i]);
        out[i] = clamp01(A[i] * clamp01(B[i]) + (1 - A[i]) * clamp01(C[i]) + clamp01(D[i]));
    }
    out[3] = clamp01(G);
}

/* --------------------------------------------------------------- píxeles */

static bool cmp_func(uint32_t f, float a, float b)
{
    switch (f) {
    case 0x200: return false;
    case 0x201: return a < b;
    case 0x202: return a == b;
    case 0x203: return a <= b;
    case 0x204: return a > b;
    case 0x205: return a != b;
    case 0x206: return a >= b;
    default: return true;
    }
}

static float bfactor(uint32_t f, const float s[4], const float d[4], int i)
{
    float cc[4];
    switch (f) {
    case 0: return 0;
    case 1: return 1;
    case 0x300: return s[i];
    case 0x301: return 1 - s[i];
    case 0x302: return s[3];
    case 0x303: return 1 - s[3];
    case 0x304: return d[3];
    case 0x305: return 1 - d[3];
    case 0x306: return d[i];
    case 0x307: return 1 - d[i];
    case 0x308: return i == 3 ? 1 : fminf(s[3], 1 - d[3]);
    case 0x8001: unpack_argb(S.bcolor, cc); return cc[i];
    case 0x8002: unpack_argb(S.bcolor, cc); return 1 - cc[i];
    case 0x8003: unpack_argb(S.bcolor, cc); return cc[3];
    case 0x8004: unpack_argb(S.bcolor, cc); return 1 - cc[3];
    default: return 1;
    }
}

typedef struct Target {
    uint8_t *color;
    uint32_t pitch, bpp, fmt;
    uint8_t *zeta;
    uint32_t zpitch, zfmt;
    float zmax;
    int x0, y0, x1, y1; /* recorte */
    bool swz;           /* v0.18.65: superficie con swizzle (solo la GPU la dibuja) */
} Target;

static void read_px(const Target *t, const uint8_t *p, float d[4])
{
    if (t->bpp == 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        unpack_argb(v, d);
        if (t->fmt != 8) {
            d[3] = 1;
        }
    } else if (t->bpp == 1) { /* v0.20.39: B8 */
        d[0] = d[1] = d[2] = p[0] / 255.0f, d[3] = 1;
    } else if (t->fmt == 0xA) { /* G8B8 */
        d[0] = d[2] = p[0] / 255.0f, d[1] = p[1] / 255.0f, d[3] = 1;
    } else {
        uint16_t v;
        memcpy(&v, p, 2);
        if (t->fmt == 3) {
            rgb565(v, d);
        } else {
            d[0] = ((v >> 10) & 31) / 31.0f, d[1] = ((v >> 5) & 31) / 31.0f, d[2] = (v & 31) / 31.0f, d[3] = 1;
        }
    }
}

/* v0.20.38: el juego dibuja solo profundidad (el mapa de sombras de Mortal
 * Kombat: Shaolin Monks: 256x256 de 16 bits y el color apagado). La superficie
 * de color queda en la dirección 0, y ahí hay otra cosa (la memoria del USB). */
static bool color_apagado(void) { return !(S.cmask & 0x01010101u) || S.dma_color + S.color_off == 0; }

static void write_px(const Target *t, uint8_t *p, const float c[4])
{
    if (color_apagado()) {
        return;
    }
    if (t->bpp == 4) {
        uint32_t v = (uint32_t)(clamp01(c[3]) * 255 + 0.5f) << 24 | (uint32_t)(clamp01(c[0]) * 255 + 0.5f) << 16 |
                     (uint32_t)(clamp01(c[1]) * 255 + 0.5f) << 8 | (uint32_t)(clamp01(c[2]) * 255 + 0.5f);
        uint32_t m = (S.cmask & 0x01000000u ? 0xFF000000u : 0) | (S.cmask & 0x00010000u ? 0x00FF0000u : 0) |
                     (S.cmask & 0x00000100u ? 0x0000FF00u : 0) | (S.cmask & 0x00000001u ? 0x000000FFu : 0);
        uint32_t old;
        memcpy(&old, p, 4);
        v = (old & ~m) | (v & m);
        memcpy(p, &v, 4);
    } else if (t->bpp == 1 || t->fmt == 0xA) { /* v0.20.39: B8 y G8B8 */
        if (S.cmask & 0x00000001u) {
            p[0] = (uint8_t)(clamp01(c[2]) * 255 + 0.5f);
        }
        if (t->bpp == 2 && (S.cmask & 0x00000100u)) {
            p[1] = (uint8_t)(clamp01(c[1]) * 255 + 0.5f);
        }
    } else {
        uint16_t v;
        if (t->fmt == 3) {
            v = (uint16_t)((uint32_t)(clamp01(c[0]) * 31 + 0.5f) << 11 | (uint32_t)(clamp01(c[1]) * 63 + 0.5f) << 5 |
                           (uint32_t)(clamp01(c[2]) * 31 + 0.5f));
        } else {
            v = (uint16_t)(0x8000 | (uint32_t)(clamp01(c[0]) * 31 + 0.5f) << 10 |
                           (uint32_t)(clamp01(c[1]) * 31 + 0.5f) << 5 | (uint32_t)(clamp01(c[2]) * 31 + 0.5f));
        }
        /* v0.20.38: los canales apagados se quedan como están (antes se
         * escribían todos: ver color_apagado) */
        const bool r5 = t->fmt == 3;
        uint16_t m = (uint16_t)((S.cmask & 0x01000000u && !r5 ? 0x8000u : 0) | (S.cmask & 0x00010000u ? (r5 ? 0xF800u : 0x7C00u) : 0) |
                                (S.cmask & 0x00000100u ? (r5 ? 0x07E0u : 0x03E0u) : 0) | (S.cmask & 0x00000001u ? 0x001Fu : 0));
        uint16_t old;
        memcpy(&old, p, 2);
        v = (uint16_t)((old & ~m) | (v & m));
        memcpy(p, &v, 2);
    }
}

static unsigned g_sombras; /* fuera de S: las capturas guardan S entero */
unsigned sw_sombras(void) { return g_sombras; }

static Tex g_tex[4];
static bool g_tex_on[4];
static unsigned g_tex_mode[4];
static unsigned g_akill; /* v0.18.85: etapas con ALPHAKILLEN que leen una textura */

/* Lo que cuenta cada hilo del dibujo (se suma al final). */
typedef struct Count {
    uint64_t pixels;
    unsigned depth_fail, alpha_fail;
    uint32_t first_px;
} Count;

/* los modos del texture shader que leen la textura (no ninguno, PASS_THROUGH,
 * CLIP_PLANE, DOT_ZW ni DOT_PRODUCT) */
static bool tex_fetches(unsigned m)
{
    return m != 0 && m != 4 && m != 5 && m != 0x0A && m != 0x11;
}

/* los que leen un cubo (si la textura lo es) */
static bool mode_cube(unsigned m) { return m == 3 || m == 0x0B || m == 0x0C || m == 0x0E || m == 0x12; }

/* La etapa que lee la etapa s. */
static unsigned stage_input(int s)
{
    unsigned i = s <= 1 ? 0 : (g_stage_in >> (s == 2 ? 16 : 20)) & 15;
    return i < 3 ? i : 3;
}

static float sgn3(float x)
{
    x = floorf(x * 255 + 0.5f);
    return x >= 128 ? (x - 256) / 127 : x / 127;
}

/* El color de una etapa como vector (SET_DOT_RGBMAPPING), como xemu (psh.c). */
static void dot_vec(int s, const float c[4], float o[3])
{
    unsigned m = (g_dotmap >> (4 * (s - 1))) & 15, sg = g_tex_on[stage_input(s)] ? g_tex[stage_input(s)].sgn : 0;
    for (int i = 0; i < 3; i++) {
        float x = c[i] * 255;
        if (sg >> i & 1) {
            o[i] = c[i];
            continue;
        }
        o[i] = m == 1 ? (x - 128) / 127 : m == 2 ? (x >= 128 ? (x - 255.5f) / 127.5f : (x + 0.5f) / 127.5f) : m == 3 ? sgn3(c[i]) : c[i];
    }
    if (m == 4) { /* HILO_1 */
        float r[4];
        for (int i = 0; i < 4; i++) { /* los bits, tal cual */
            r[i] = sg >> i & 1 ? (float)((int)floorf(c[i] * 127 + 0.5f) & 255) / 255 : c[i];
        }
        c = r;
        o[0] = (floorf(c[3] * 255 + 0.5f) * 256 + floorf(c[0] * 255 + 0.5f)) / 65535;
        o[1] = (floorf(c[1] * 255 + 0.5f) * 256 + floorf(c[2] * 255 + 0.5f)) / 65535;
        o[2] = 1;
    }
}

static void cube_sample(const Tex *t, const float r[3], float o[4])
{
    if (!t->cube) {
        sample(t, r[0], r[1], o);
        return;
    }
    float rx = r[0], ry = r[1], rz = r[2], ax = fabsf(rx), ay = fabsf(ry), az = fabsf(rz);
    float sc, tcc, ma;
    unsigned face;
    if (ax >= ay && ax >= az) {
        face = rx >= 0 ? 0 : 1, ma = ax, sc = rx >= 0 ? -rz : rz, tcc = -ry;
    } else if (ay >= az) {
        face = ry >= 0 ? 2 : 3, ma = ay, sc = rx, tcc = ry >= 0 ? rz : -rz;
    } else {
        face = rz >= 0 ? 4 : 5, ma = az, sc = rz >= 0 ? rx : -rx, tcc = -ry;
    }
    if (!(ma > 0)) {
        ma = 1;
    }
    Tex f = *t;
    f.base += face * f.face_bytes;
    f.normalized = true;
    sample(&f, (sc / ma + 1) * 0.5f, (tcc / ma + 1) * 0.5f, o);
}

/* v0.20.14: una etapa que lee a otra: relieve, reflejos y lecturas
 * encadenadas, con las reglas de xemu (hw/xbox/nv2a/pgraph/glsl/psh.c). tc:
 * las coordenadas de todas; R[8..]: lo que dieron las anteriores; dt: los
 * productos punto que dejan para las que siguen. */
static void stage_indirect(int s, const float tc[4][4], float R[16][4], float dt[4])
{
    unsigned m = g_tex_mode[s];
    const float *in = R[8 + stage_input(s)], *c = tc[s];
    const Tex *t = &g_tex[s];
    float *o = R[8 + s];
    memset(o, 0, 4 * sizeof(float));
    if (m == 6 || m == 7) { /* BUMPENVMAP, con luminancia */
        unsigned sg = g_tex_on[stage_input(s)] ? g_tex[stage_input(s)].sgn : 0;
        float b = sg & 4 ? in[2] : sgn3(in[2]), g = sg & 2 ? in[1] : sgn3(in[1]);
        sample(t, c[0] + f32(g_bump[s][0]) * b + f32(g_bump[s][2]) * g, c[1] + f32(g_bump[s][1]) * b + f32(g_bump[s][3]) * g, o);
        if (m == 7) {
            float l = f32(g_bump[s][4]) * in[0] + f32(g_bump[s][5]);
            for (int i = 0; i < 4; i++) {
                o[i] *= l;
            }
        }
        return;
    }
    if (m == 0x0F || m == 0x10) { /* DPNDNT_AR, DPNDNT_GB */
        sample(t, m == 0x0F ? in[3] : in[1], m == 0x0F ? in[0] : in[2], o);
        return;
    }
    float v[3];
    dot_vec(s, in, v);
    float d = dt[s] = c[0] * v[0] + c[1] * v[1] + c[2] * v[2];
    if (m == 9) { /* DOT_ST */
        sample(t, dt[s - 1], d, o);
    } else if (m == 0x0B && s == 2) { /* DOT_RFLCT_DIFF */
        dot_vec(3, R[8 + stage_input(3)], v);
        const float n[3] = {dt[1], d, tc[3][0] * v[0] + tc[3][1] * v[1] + tc[3][2] * v[2]};
        cube_sample(t, n, o);
    } else if ((m == 0x0C || m == 0x12) && s == 3) { /* DOT_RFLCT_SPEC: el ojo, en la w de las coordenadas; _CONST: SET_EYE_VECTOR */
        const float n[3] = {dt[1], dt[2], d};
        const float e[3] = {m == 0x12 ? f32(g_eye[0]) : tc[1][3], m == 0x12 ? f32(g_eye[1]) : tc[2][3], m == 0x12 ? f32(g_eye[2]) : tc[3][3]};
        float nn = n[0] * n[0] + n[1] * n[1] + n[2] * n[2], ne = n[0] * e[0] + n[1] * e[1] + n[2] * e[2], r[3];
        for (int i = 0; i < 3; i++) {
            r[i] = nn != 0 ? 2 * n[i] * ne / nn - e[i] : -e[i];
        }
        cube_sample(t, r, o);
    } else if (m == 0x0D && s == 3) { /* DOT_STR_3D */
        sample3(t, dt[1], dt[2], d, o);
    } else if (m == 0x0E && s == 3) { /* DOT_STR_CUBE */
        const float n[3] = {dt[1], dt[2], d};
        cube_sample(t, n, o);
    }
}

static void shade(const Target *t, int x, int y, const float l[3], const OutVert *v[3], float z, Count *k)
{
    uint8_t *cp = t->color + (uint32_t)y * t->pitch + (uint32_t)x * t->bpp;
    /* profundidad */
    uint8_t *zp = NULL;
    uint32_t zv = 0;
    if (t->zeta && S.dtest) {
        zp = t->zeta + (uint32_t)y * t->zpitch + (uint32_t)x * (t->zfmt == 1 ? 2 : 4);
        float zc = !(z > 0) ? 0 : z > t->zmax ? t->zmax : z;
        uint32_t old;
        if (t->zfmt == 1) {
            uint16_t o16;
            memcpy(&o16, zp, 2);
            old = o16;
            zv = (uint32_t)zc;
        } else {
            memcpy(&old, zp, 4);
            old >>= 8;
            zv = (uint32_t)zc;
        }
        if (!cmp_func(S.dfunc, (float)zv, (float)old)) {
            k->depth_fail++;
            return;
        }
    }
    if (color_apagado() && !S.atest && !g_akill) { /* solo la profundidad: no hace falta el color */
        goto listo;
    }
    float R[16][4];
    memset(R, 0, sizeof(R));
    for (int i = 0; i < 4; i++) {
        R[4][i] = clamp01(l[0] * v[0]->col[0][i] + l[1] * v[1]->col[0][i] + l[2] * v[2]->col[0][i]);
        R[5][i] = clamp01(l[0] * v[0]->col[1][i] + l[1] * v[1]->col[1][i] + l[2] * v[2]->col[1][i]);
    }
    if (!S.spec_en) { /* v0.18.70: como en la GPU */
        R[5][0] = R[5][1] = R[5][2] = 0, R[5][3] = 1;
    } else if (!(S.light_ctl & (1u << 17))) {
        R[5][3] = 1;
    }
    unpack_argb(S.fog_color, R[3]);
    R[3][3] = 1; /* sin niebla todavía */
    float tcs[4][4], dt[4] = {0};
    for (int s = 0; s < 4; s++) {
        for (int i = 0; i < 4; i++) {
            tcs[s][i] = l[0] * v[0]->tex[s][i] + l[1] * v[1]->tex[s][i] + l[2] * v[2]->tex[s][i];
        }
    }
    for (int s = 0; s < 4; s++) {
        if (!g_tex_on[s]) {
            continue;
        }
        const float *tc = tcs[s];
        if (g_tex_mode[s] == 4) { /* PASS_THROUGH */
            for (int i = 0; i < 4; i++) {
                R[8 + s][i] = clamp01(tc[i]);
            }
            continue;
        }
        if (s && g_tex_mode[s] >= 6 && g_tex_mode[s] != 8) {
            stage_indirect(s, tcs, R, dt);
            continue;
        }
        if (!tex_fetches(g_tex_mode[s])) {
            continue;
        }
        if (g_tex_mode[s] == 3 && g_tex[s].cube) { /* CUBE_MAP: la cara del eje mayor */
            cube_sample(&g_tex[s], tc, R[8 + s]);
            continue;
        }
        float q = tc[3] != 0 ? tc[3] : 1;
        if (g_tex_mode[s] == 3) { /* como xbox.frag: un cubo sin cubo */
            q = g_tex[s].depth ? q : 1;
        }
        sample3(&g_tex[s], tc[0] / q, tc[1] / q, tc[2] / q, R[8 + s]);
    }
    for (unsigned m = g_akill; m; m &= m - 1) { /* v0.18.85: ALPHAKILLEN */
        if (R[8 + __builtin_ctz(m)][3] == 0) {
            k->alpha_fail++;
            return;
        }
    }
    R[12][3] = R[8][3]; /* r0.a empieza con la alfa de la textura 0 */
    float c[4];
    if (S.cctl & 0xFF) {
        combine(R, c);
    } else {
        for (int i = 0; i < 4; i++) {
            c[i] = g_tex_on[0] ? R[8][i] * R[4][i] : R[4][i];
        }
    }
    if (S.atest && !cmp_func(S.afunc, floorf(c[3] * 255 + 0.5f), (float)(S.aref & 0xFF))) {
        k->alpha_fail++;
        return;
    }
    if (k->first_px == 0xFFFFFFFFu) {
        k->first_px = (uint32_t)(clamp01(c[3]) * 255) << 24 | (uint32_t)(clamp01(c[0]) * 255) << 16 |
                             (uint32_t)(clamp01(c[1]) * 255) << 8 | (uint32_t)(clamp01(c[2]) * 255);
    }
    if (S.blend) {
        float d[4], o[4];
        read_px(t, cp, d);
        for (int i = 0; i < 4; i++) {
            float sf = bfactor(S.sfac, c, d, i), df = bfactor(S.dfac, c, d, i);
            float a = c[i] * sf, b = d[i] * df;
            switch (S.beq) {
            case 0x800A: o[i] = a - b; break;
            case 0x800B: o[i] = b - a; break;
            case 0x8007: o[i] = fminf(c[i], d[i]); break;
            case 0x8008: o[i] = fmaxf(c[i], d[i]); break;
            default: o[i] = a + b; break;
            }
        }
        write_px(t, cp, o);
    } else {
        write_px(t, cp, c);
    }
listo:
    if (zp && S.dmask) {
        if (t->zfmt == 1) {
            uint16_t z16 = (uint16_t)zv;
            memcpy(zp, &z16, 2);
        } else {
            uint32_t old;
            memcpy(&old, zp, 4);
            uint32_t nz = (zv << 8) | (old & 0xFF);
            memcpy(zp, &nz, 4);
        }
    }
    k->pixels++;
}

/* Los triángulos de un dibujo se preparan primero (recorte, ocultos,
 * rectángulo) y después se pintan todos juntos repartidos entre los hilos
 * de ayuda: cada hilo es dueño de las filas y % n == parte, así cada píxel
 * lo pinta siempre el mismo hilo y en el orden de los triángulos. Antes se
 * despertaba a los hilos por cada triángulo grande (caro) y los chicos iban
 * en un solo núcleo. */
typedef struct TriJob {
    OutVert v[3];
    float iw[3], inv;
    int ix0, ix1, iy0, iy1;
} TriJob;

static struct {
    TriJob *t;
    size_t n, cap;
    uint64_t area;
    const Target *tg;
    Count cnt[8];
} g_tj;

static void raster(const Target *t, const OutVert *a, const OutVert *b, const OutVert *c)
{
    float x0 = a->pos[0], y0 = a->pos[1], x1 = b->pos[0], y1 = b->pos[1], x2 = c->pos[0], y2 = c->pos[1];
    float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (!(fabsf(area) > 1e-8f) || !isfinite(area)) {
        return;
    }
    if (S.cull) {
        bool cw = area > 0; /* y hacia abajo */
        bool front = S.front_face == 0x900 ? cw : !cw;
        if (S.cull_face == 0x408 || (S.cull_face == 0x404 && front) || (S.cull_face == 0x405 && !front)) {
            S.st.last.culled++;
            return;
        }
    }
    float minx = fminf(x0, fminf(x1, x2)), maxx = fmaxf(x0, fmaxf(x1, x2));
    float miny = fminf(y0, fminf(y1, y2)), maxy = fmaxf(y0, fmaxf(y1, y2));
    minx = fmaxf(minx, -1e6f), miny = fmaxf(miny, -1e6f), maxx = fminf(maxx, 1e6f), maxy = fminf(maxy, 1e6f);
    int ix0 = (int)floorf(minx), ix1 = (int)ceilf(maxx), iy0 = (int)floorf(miny), iy1 = (int)ceilf(maxy);
    if (ix0 < t->x0) ix0 = t->x0;
    if (iy0 < t->y0) iy0 = t->y0;
    if (ix1 > t->x1) ix1 = t->x1;
    if (iy1 > t->y1) iy1 = t->y1;
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }
    if (g_tj.n == g_tj.cap) {
        size_t nc = g_tj.cap ? g_tj.cap * 2 : 1024;
        void *p = realloc(g_tj.t, nc * sizeof(TriJob));
        if (!p) {
            return;
        }
        g_tj.t = p;
        g_tj.cap = nc;
    }
    S.st.triangles++;
    TriJob *j = &g_tj.t[g_tj.n++];
    j->v[0] = *a, j->v[1] = *b, j->v[2] = *c;
    for (int i = 0; i < 3; i++) {
        float w = j->v[i].pos[3];
        j->iw[i] = (w > 1e-20f || w < -1e-20f) && isfinite(w) ? 1.0f / w : 1.0f;
    }
    j->inv = 1.0f / area;
    j->ix0 = ix0, j->ix1 = ix1, j->iy0 = iy0, j->iy1 = iy1;
    g_tj.area += (uint64_t)(ix1 - ix0) * (uint64_t)(iy1 - iy0);
}

static void raster_rows(void *arg, int part, int n);

/* Pinta los triángulos preparados del dibujo. */
static void raster_flush(const Target *t)
{
    if (!g_tj.n) {
        return;
    }
    int n = g_tj.area > 4096 ? workers_count() : 1;
    if (n > 8) {
        n = 8;
    }
    memset(g_tj.cnt, 0, sizeof(g_tj.cnt));
    for (int i = 0; i < 8; i++) {
        g_tj.cnt[i].first_px = 0xFFFFFFFFu;
    }
    g_tj.tg = t;
    if (n > 1) {
        workers_run(raster_rows, NULL);
    } else {
        raster_rows(NULL, 0, 1);
    }
    for (int i = 0; i < n; i++) {
        S.st.pixels += g_tj.cnt[i].pixels;
        S.st.last.depth_fail += g_tj.cnt[i].depth_fail;
        S.st.last.alpha_fail += g_tj.cnt[i].alpha_fail;
        if (S.st.last.first_px == 0xFFFFFFFFu && g_tj.cnt[i].first_px != 0xFFFFFFFFu) {
            S.st.last.first_px = g_tj.cnt[i].first_px;
        }
    }
    g_tj.n = 0;
    g_tj.area = 0;
}

/* Un triángulo recortado contra el plano cercano (w > 0). El vertex shader
 * del XDK ya dividió x, y, z entre w; para recortar se vuelve al espacio
 * homogéneo (x·w, y·w, z·w, w), donde todo es lineal. Sin esto, los
 * triángulos que cruzan la cámara salían como franjas estiradas. */
#define OV_FLOATS ((int)(sizeof(OutVert) / sizeof(float)))

static void ov_hom(const OutVert *v, float *h)
{
    memcpy(h, v, sizeof(OutVert));
    h[0] *= v->pos[3], h[1] *= v->pos[3], h[2] *= v->pos[3];
}

static void ov_back(const float *h, OutVert *v)
{
    memcpy(v, h, sizeof(OutVert));
    float w = h[3];
    v->pos[0] = h[0] / w, v->pos[1] = h[1] / w, v->pos[2] = h[2] / w;
}

static void tri(const Target *t, const OutVert *a, const OutVert *b, const OutVert *c)
{
    const OutVert *v[3] = {a, b, c};
    float wmax = fmaxf(fabsf(a->pos[3]), fmaxf(fabsf(b->pos[3]), fabsf(c->pos[3])));
    if (!isfinite(wmax)) {
        return;
    }
    float eps = wmax * 1e-6f;
    if (!(eps > 0)) {
        eps = 1e-30f;
    }
    int in = 0;
    for (int i = 0; i < 3; i++) {
        in += v[i]->pos[3] > eps;
    }
    if (in == 3) {
        raster(t, a, b, c);
        return;
    }
    if (in == 0) {
        return;
    }
    float hv[3][OV_FLOATS], out[4][OV_FLOATS];
    for (int i = 0; i < 3; i++) {
        ov_hom(v[i], hv[i]);
    }
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const float *p = hv[i], *q = hv[(i + 1) % 3];
        bool pin = p[3] > eps, qin = q[3] > eps;
        if (pin) {
            memcpy(out[n++], p, sizeof(out[0]));
        }
        if (pin != qin) {
            float tt = (p[3] - eps) / (p[3] - q[3]);
            for (int k = 0; k < OV_FLOATS; k++) {
                out[n][k] = p[k] + (q[k] - p[k]) * tt;
            }
            out[n][3] = eps;
            n++;
        }
    }
    OutVert o[4];
    for (int i = 0; i < n; i++) {
        ov_back(out[i], &o[i]);
    }
    for (int i = 1; i + 1 < n; i++) {
        raster(t, &o[0], &o[i], &o[i + 1]);
    }
}

/* Las filas y % n == part de todos los triángulos preparados. */
static void raster_rows(void *arg, int part, int n)
{
    (void)arg;
    if (part >= 8) {
        return;
    }
    const Target *t = g_tj.tg;
    Count *k = &g_tj.cnt[part];
    for (size_t ti = 0; ti < g_tj.n; ti++) {
        const TriJob *j = &g_tj.t[ti];
        const OutVert *a = &j->v[0], *b = &j->v[1], *c = &j->v[2];
        const OutVert *v[3] = {a, b, c};
        float x0 = a->pos[0], y0 = a->pos[1], x1 = b->pos[0], y1 = b->pos[1], x2 = c->pos[0], y2 = c->pos[1];
        const float *iw = j->iw;
        float inv = j->inv;
        int ix0 = j->ix0, ix1 = j->ix1;
        int y = j->iy0 + (((part - j->iy0) % n) + n) % n;
        for (; y < j->iy1; y += n) {
            float py = y + 0.5f;
            /* las funciones de borde son lineales en x: se avanzan sumando */
            float px = ix0 + 0.5f;
            float w0 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) * inv;
            float w1 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) * inv;
            float d0 = -(y2 - py) * inv + (y1 - py) * inv, d1 = -(y0 - py) * inv + (y2 - py) * inv;
            for (int x = ix0; x < ix1; x++, w0 += d0, w1 += d1) {
                float w2 = 1 - w0 - w1;
                if (w0 < 0 || w1 < 0 || w2 < 0) {
                    continue;
                }
                float z = w0 * a->pos[2] + w1 * b->pos[2] + w2 * c->pos[2];
                float p0 = w0 * iw[0], p1 = w1 * iw[1], p2 = w2 * iw[2], ps = p0 + p1 + p2;
                float l[3] = {w0, w1, w2};
                if (ps != 0 && isfinite(ps)) {
                    float r = 1.0f / ps;
                    l[0] = p0 * r, l[1] = p1 * r, l[2] = p2 * r;
                }
                shade(t, x, y, l, v, z, k);
            }
        }
    }
}

/* ------------------------------------------------------------- un dibujo */

/* v0.20.61: con antialiasing la superficie tiene dos muestras por píxel a lo ancho
 * (1, CENTER_CORNER_2) o dos por dos (2, SQUARE_OFFSET_4), y todo lo demás sigue
 * contando en píxeles: el tamaño, los recortes, lo que se borra y también las
 * posiciones de los vértices. Esas no se multiplicaban: Max Payne salía entero en la
 * mitad izquierda, y en la otra, lo que queda fuera de su pantalla. */
static void aa_escala(int *fx, int *fy)
{
    const unsigned aa = (S.surf_format >> 12) & 0xF;
    *fx = aa ? 2 : 1, *fy = aa == 2 ? 2 : 1;
}

/* v0.20.56: los recortes de la ventana (SET_WINDOW_CLIP): hasta 8 rectángulos, y
 * solo se dibuja dentro de alguno (o, tipo 1, fuera). Es lo que pone
 * D3DDevice_SetScissors: listas que se desplazan, mapas, pantallas partidas. D3D
 * deja el primero del tamaño del destino y los demás en cero. Aquí, lo que abarcan
 * los que tienen algo (con uno, exacto). El de tipo 1, sin hacer. */
static void recorta_ventana(int r[4])
{
    if (!g_vent_hay || (g_vent[16] & 1u)) {
        return;
    }
    int fx, fy;
    aa_escala(&fx, &fy);
    int x0 = 1 << 16, y0 = 1 << 16, x1 = 0, y1 = 0;
    for (unsigned i = 0; i < 8; i++) {
        int a = (int)(g_vent[i] & 0xFFF), b = (int)(g_vent[i] >> 16 & 0xFFF), c = (int)(g_vent[i + 8] & 0xFFF), e = (int)(g_vent[i + 8] >> 16 & 0xFFF);
        if (b > a && e > c) {
            x0 = a < x0 ? a : x0, y0 = c < y0 ? c : y0, x1 = b + 1 > x1 ? b + 1 : x1, y1 = e + 1 > y1 ? e + 1 : y1;
        }
    }
    if (!x1) {
        return; /* ninguno dice nada */
    }
    r[0] = r[0] > x0 * fx ? r[0] : x0 * fx, r[1] = r[1] > y0 * fy ? r[1] : y0 * fy;
    r[2] = r[2] < x1 * fx ? r[2] : x1 * fx, r[3] = r[3] < y1 * fy ? r[3] : y1 * fy;
}

static bool target(Target *t)
{
    memset(t, 0, sizeof(*t));
    unsigned fmt = S.surf_format & 0xF, type = (S.surf_format >> 8) & 0xF;
    t->fmt = fmt;
    t->bpp = (fmt == 1 || fmt == 2 || fmt == 3 || fmt == 0xA) ? 2 : (fmt >= 4 && fmt <= 8) ? 4 : fmt == 9 ? 1 : 0;
    t->pitch = S.surf_pitch & 0xFFFF;
    S.st.surf_format = S.surf_format, S.st.surf_pitch = S.surf_pitch, S.st.clip_h = S.clip_h, S.st.clip_v = S.clip_v;
    /* v0.18.65: con swizzle (tipo 2) el tamaño va en el formato (log2 de
     * ancho y alto) y lo dibuja la GPU en una textura normal; a la RAM se
     * pasa con swizzle (Halo 2: superficies de 64x64 que luego usa como
     * textura; antes esos dibujos se saltaban) */
    unsigned lw = (S.surf_format >> 16) & 0xFF, lh = (S.surf_format >> 24) & 0xFF;
    /* v0.20.15: y las de 16 bits (con Vulkan): las sombras de Conker */
    bool swz = type == 2 && (t->bpp == 4 || (t->bpp == 2 && gpu_vulkan())) && gpu_enabled() && lw >= 1 && lw <= 11 && lh <= 11;
    if (swz) {
        t->swz = true;
        t->pitch = (1u << lw) * t->bpp;
    }
    S.st.no_target_why = !t->bpp ? 1 : !t->pitch ? 2 : (type != 1 && !swz) ? 3 : !S.has_color ? 4 : 0;
    if (S.st.no_target_why) {
        return false;
    }
    int fx, fy;
    aa_escala(&fx, &fy);
    t->x0 = (int)(S.clip_h & 0xFFFF) * fx;
    t->y0 = (int)(S.clip_v & 0xFFFF) * fy;
    t->x1 = t->x0 + (int)(S.clip_h >> 16) * fx;
    t->y1 = t->y0 + (int)(S.clip_v >> 16) * fy;
    if (t->x1 > (int)(t->pitch / t->bpp)) {
        t->x1 = (int)(t->pitch / t->bpp);
    }
    if (t->swz && t->y1 > (1 << lh)) {
        t->y1 = 1 << lh;
    }
    if (t->x1 <= t->x0 || t->y1 <= t->y0) {
        S.st.no_target_why = 5;
        return false;
    }
    t->color = mem(S.dma_color + S.color_off, t->pitch * (uint32_t)t->y1);
    if (!t->color) {
        S.st.no_target_why = 6;
        return false;
    }
    t->zfmt = (S.surf_format >> 4) & 0xF;
    t->zpitch = S.surf_pitch >> 16;
    if (S.has_zeta && t->zpitch && (t->zfmt == 1 || t->zfmt == 2) &&
        t->zpitch >= (uint32_t)t->x1 * (t->zfmt == 1 ? 2u : 4u)) {
        t->zeta = mem(S.dma_zeta + S.zeta_off, t->zpitch * (uint32_t)t->y1);
        t->zmax = t->zfmt == 1 ? 65535.0f : 16777215.0f;
    }
    return true;
}

/* El vertex program puesto: su clave (el hash de sus palabras hasta la marca
 * de fin). Etapa 5: el juego vuelve a cargar el programa muchas veces por
 * cuadro; solo se saca la clave, y el programa se decodifica (prog_parse)
 * cuando de verdad hace falta: la primera vez que se ve, o si lo va a correr
 * la CPU. */
static bool run_program(void)
{
    if (S.pdirty) {
        if (S.pok) {
            nv2a_vsh_program_destroy(&S.prog);
            S.pok = false;
        }
        g_pparsed = false;
        unsigned start = S.pstart < PROG_SLOTS ? S.pstart : 0;
        const uint32_t *w = S.pmem + start * 4;
        unsigned n = 0, max = PROG_SLOTS - start;
        while (n + 1 < max && !(w[n * 4 + 3] & 1u)) {
            n++;
        }
        n++;
        uint64_t h = 1469598103934665603ull;
        for (unsigned i = 0; i < n * 4; i++) {
            h = (h ^ w[i]) * 1099511628211ull;
        }
        S.pkey = h | 1;
        S.pdirty = false;
    }
    return true;
}

/* v0.20.49: la función fija como vertex program (nv2a_ffprog.h), con sus propias
 * palabras y constantes. Fuera de S: las capturas guardan S entero. */
static struct {
    bool on;            /* se está dibujando con él */
    bool toca;          /* cambió algo de la función fija (o las etapas) desde el último */
    bool en_cola;       /* las últimas constantes que fueron a la cola son las suyas */
    uint8_t tex;        /* las etapas para las que se hizo */
    FfKey key;
    FfProg p;
    uint64_t pkey;      /* 0: no cabe (lo hace la CPU) */
    Nv2aVshProgram prog;
    bool pok, parsed;
    float c[192][4];
} g_ffp = {.toca = true};
static int g_ff_cpu = -1; /* XBOXNX_FF_CPU=1: como antes (pruebas) */

static void ff_nuevo(void) { g_ffp.toca = true, g_ffp.en_cola = false; }

/* Las palabras del programa puesto y cuántas instrucciones pueden ser. */
static const uint32_t *prog_words(unsigned *max)
{
    if (g_ffp.on) {
        *max = g_ffp.p.n;
        return g_ffp.p.w;
    }
    unsigned start = S.pstart < PROG_SLOTS ? S.pstart : 0;
    *max = PROG_SLOTS - start;
    return S.pmem + start * 4;
}

/* El programa decodificado en S.prog. false: no es válido. */
static bool prog_parse(void)
{
    if (!g_pparsed) {
        unsigned max;
        const uint32_t *w = prog_words(&max);
        S.pok = nv2a_vsh_parse_program(&S.prog, w, max) == NV2AVPR_SUCCESS;
        if (!S.pok) {
            S.st.vs_errors++;
        }
        g_pparsed = true;
    }
    return S.pok;
}

static void transform(const float in[16][4], OutVert *o)
{
    if ((S.xform_mode & 3) != 2) {
        FfOut f = {o->pos, o->col[0], o->col[1], {o->tex[0], o->tex[1], o->tex[2], o->tex[3]}, &o->fog};
        ff_vertex(&S.ff, S.consts + 59 * 4, S.light_ctl, S.fog_gen, in, &f);
        return;
    }
    vsh_xform(&S.prog, S.consts, in, (float *)(void *)o);
    /* v0.20.37: ya en pantalla con rhw = 0 (Shaolin Monks); v0.20.47: o con un 0 en w (Black). Igual en vsh_spv.c */
    if (!(fabsf(o->pos[3]) < 1e30f) || o->pos[3] == 0) {
        o->pos[3] = 1.0f;
    }
}

/* ---- etapa 4c: el dibujo a la GPU ---- */

/* Una cara de la textura de la etapa, a ARGB (para subirla a la GPU). */
static inline uint32_t pk8(float x) { return (uint32_t)(clamp01(x) * 255 + 0.5f); }

/* DXT1/3/5 por bloques de 4x4 (las mismas cuentas que dxt_texel, una vez por bloque) */
static void decode_dxt(const Tex *t, uint32_t *out)
{
    uint32_t bw = (t->w + 3) / 4, bh = (t->h + 3) / 4;
    unsigned bs = t->fmt == 0x0C ? 8 : 16;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *b = dxt_block(t, bx, by, bs);
            const uint8_t *cb = t->fmt == 0x0C ? b : b + 8;
            uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
            float a[4], bb[4], pal[4][4];
            rgb565(c0, a);
            rgb565(c1, bb);
            float pa[4] = {1, 1, 1, 1};
            memcpy(pal[0], a, sizeof(a));
            memcpy(pal[1], bb, sizeof(bb));
            if (c0 > c1 || t->fmt != 0x0C) {
                for (int k = 2; k < 4; k++) {
                    float f = k == 2 ? 2.0f / 3 : 1.0f / 3;
                    for (int i = 0; i < 3; i++) {
                        pal[k][i] = a[i] * f + bb[i] * (1 - f);
                    }
                }
            } else {
                for (int i = 0; i < 3; i++) {
                    pal[2][i] = (a[i] + bb[i]) / 2;
                    pal[3][i] = 0;
                }
                pa[3] = 0;
            }
            uint32_t rgb[4];
            for (int k = 0; k < 4; k++) {
                rgb[k] = pk8(pal[k][0]) << 16 | pk8(pal[k][1]) << 8 | pk8(pal[k][2]);
            }
            uint32_t a5[8] = {0};
            if (t->fmt == 0x0F) {
                unsigned a0 = b[0], a1 = b[1];
                for (unsigned ai = 0; ai < 8; ai++) {
                    float v;
                    if (ai == 0) {
                        v = (float)a0;
                    } else if (ai == 1) {
                        v = (float)a1;
                    } else if (a0 > a1) {
                        v = ((8 - ai) * a0 + (ai - 1) * a1) / 7.0f;
                    } else if (ai < 6) {
                        v = ((6 - ai) * a0 + (ai - 1) * a1) / 5.0f;
                    } else {
                        v = ai == 6 ? 0 : 255;
                    }
                    a5[ai] = pk8(v / 255.0f);
                }
            }
            uint64_t abits = 0;
            if (t->fmt == 0x0F) {
                for (int i = 0; i < 6; i++) {
                    abits |= (uint64_t)b[2 + i] << (8 * i);
                }
            }
            for (uint32_t yy = 0; yy < 4; yy++) {
                uint32_t y = by * 4 + yy;
                if (y >= t->h) {
                    break;
                }
                for (uint32_t xx = 0; xx < 4; xx++) {
                    uint32_t x = bx * 4 + xx;
                    if (x >= t->w) {
                        break;
                    }
                    unsigned idx = (cb[4 + yy] >> (2 * xx)) & 3;
                    uint32_t al;
                    if (t->fmt == 0x0E) {
                        unsigned n = (b[yy * 2 + xx / 2] >> (4 * (xx & 1))) & 0xF;
                        al = pk8(n / 15.0f);
                    } else if (t->fmt == 0x0F) {
                        al = a5[(abits >> (3 * (yy * 4 + xx))) & 7];
                    } else {
                        al = pk8(pa[idx]);
                    }
                    out[y * t->w + x] = al << 24 | rgb[idx];
                }
            }
        }
    }
}

/* Las de 16 y 32 bits más comunes sin pasar por float (tablas con las mismas
 * cuentas que texel). false: no es una de estas. */
static bool decode_fast(const Tex *t, uint32_t *out)
{
    if (t->depth) {
        return false;
    }
    static uint8_t l5[32], l6[64], l4[16];
    static bool init;
    if (!init) {
        for (int i = 0; i < 32; i++) {
            l5[i] = (uint8_t)pk8(i / 31.0f);
        }
        for (int i = 0; i < 64; i++) {
            l6[i] = (uint8_t)pk8(i / 63.0f);
        }
        for (int i = 0; i < 16; i++) {
            l4[i] = (uint8_t)pk8(i / 15.0f);
        }
        init = true;
    }
    unsigned f = t->fmt, bpp = fmt_bpp(f);
    int kind;
    switch (f) {
    case 0x02: case 0x10: kind = 1; break;   /* A1R5G5B5 */
    case 0x03: case 0x1C: kind = 2; break;   /* X1R5G5B5 */
    case 0x04: case 0x1D: kind = 3; break;   /* A4R4G4B4 */
    case 0x05: case 0x11: kind = 4; break;   /* R5G6B5 */
    case 0x07: case 0x1E: kind = 5; break;   /* X8R8G8B8 */
    case 0x06: case 0x12: kind = 6; break;   /* A8R8G8B8 */
    default: return false;
    }
    if (bpp != (kind <= 4 ? 2u : 4u)) {
        return false;
    }
    for (uint32_t y = 0; y < t->h; y++) {
        const uint8_t *row = t->linear ? t->base + y * t->pitch : NULL;
        uint32_t ym = t->linear ? 0 : t->ym[y];
        for (uint32_t x = 0; x < t->w; x++) {
            const uint8_t *p = row ? row + x * bpp : t->base + (t->xm[x] | ym) * bpp;
            uint32_t v, o;
            if (bpp == 4) {
                v = (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
                o = kind == 5 ? (v | 0xFF000000u) : v;
            } else {
                v = (uint32_t)(p[0] | p[1] << 8);
                switch (kind) {
                case 1:
                    o = (v >> 15 ? 0xFF000000u : 0) | (uint32_t)l5[(v >> 10) & 31] << 16 |
                        (uint32_t)l5[(v >> 5) & 31] << 8 | l5[v & 31];
                    break;
                case 2:
                    o = 0xFF000000u | (uint32_t)l5[(v >> 10) & 31] << 16 | (uint32_t)l5[(v >> 5) & 31] << 8 |
                        l5[v & 31];
                    break;
                case 3:
                    o = (uint32_t)l4[v >> 12] << 24 | (uint32_t)l4[(v >> 8) & 15] << 16 |
                        (uint32_t)l4[(v >> 4) & 15] << 8 | l4[v & 15];
                    break;
                default:
                    o = 0xFF000000u | (uint32_t)l5[v >> 11] << 16 | (uint32_t)l6[(v >> 5) & 63] << 8 | l5[v & 31];
                    break;
                }
            }
            *out++ = o;
        }
    }
    return true;
}

/* Para la GPU (a veces desde su hilo): con la copia de la textura del dibujo y
 * sus propias tablas swizzle (las de las etapas las cambia este hilo). */
static void gpu_decode(const void *ctx, int face, uint32_t *out)
{
    Tex t;
    memcpy(&t, ctx, sizeof(t));
    if (t.xm) {
        swz_tables(4, t.w, t.h, &t.xm, &t.ym);
        if (!t.xm || !t.ym) {
            memset(out, 0, (size_t)t.w * t.h * 4);
            return;
        }
    }
    if (t.depth) {
        t.slice = (uint32_t)face;
    }
    t.base += (uint32_t)face * t.face_bytes;
    if (t.fmt == 0x0C || t.fmt == 0x0E || t.fmt == 0x0F) {
        decode_dxt(&t, out);
        return;
    }
    if (decode_fast(&t, out)) {
        return;
    }
    for (uint32_t y = 0; y < t.h; y++) {
        for (uint32_t x = 0; x < t.w; x++) {
            float c[4];
            texel(&t, x, y, c);
            *out++ = (uint32_t)(clamp01(c[3]) * 255 + 0.5f) << 24 | (uint32_t)(clamp01(c[0]) * 255 + 0.5f) << 16 |
                     (uint32_t)(clamp01(c[1]) * 255 + 0.5f) << 8 | (uint32_t)(clamp01(c[2]) * 255 + 0.5f);
        }
    }
}

static bool g_vs_draw;
static bool g_vs_gpu = true;
static uint64_t g_vs_key;
static uint64_t g_src_key; /* de qué programa es el texto de g_vs_src */
static uint16_t g_vs_mask;
static char g_vs_src[160 * 1024];

/* Etapa 5: los vértices de los índices pendientes, solo con los atributos del
 * programa (en el orden de sus bits), cada uno una vez, y los índices que ve
 * la GPU. Falso: hacerlo como antes. */
static float *g_pk;
static size_t g_pk_cap;
static uint32_t *g_tidx;
static size_t g_tidx_cap;

static bool grow(void **p, size_t *cap, size_t need, size_t elem)
{
    if (need <= *cap) {
        return true;
    }
    size_t nc = *cap ? *cap : 4096;
    while (nc < need) {
        nc *= 2;
    }
    void *n = realloc(*p, nc * elem);
    if (!n) {
        return false;
    }
    *p = n;
    *cap = nc;
    return true;
}

/* v0.22.0: Halo 2 dibuja cada modelo en varias pasadas (luces, texturas,
 * brillos), y en cada una se volvían a convertir, copiar a la cola y subir los
 * mismos vértices. Con Vulkan se guardan en memoria del cuadro: la primera
 * pasada los arma y las demás usan los mismos, también en la GPU. Un cuadro
 * tiene su memoria hasta que la GPU lo termina (PKA_N, por turnos). */
#define PKA_N 4
static unsigned g_pka_hits;
unsigned sw_pk_reused(void) { return g_pka_hits; }
#define PKA_SIZE (12u << 20)
#define PKC_N 2048
typedef struct {
    uint64_t id;    /* 0: libre */
    uint64_t key[2], sample;
    const float *pk;
    bool fijo; /* v0.20.26: está en g_fij */
} PkEnt;
static struct {
    uint8_t *buf[PKA_N];
    size_t at;
    unsigned cur;
    bool on, used;
    uint64_t frame, serial;
    PkEnt ent[PKC_N];
} g_pka;

static uint64_t pk_mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ h >> 29;
}

/* unas muestras de los datos: si el juego los cambió en medio del cuadro */
static uint64_t pk_sample(uint64_t h, const uint8_t *p, size_t n)
{
    uint64_t v;
    if (n < 96) {
        for (size_t i = 0; i < n; i += 8) {
            v = 0;
            memcpy(&v, p + i, n - i < 8 ? n - i : 8);
            h = pk_mix(h, v);
        }
        return h;
    }
    for (int i = 0; i < 16; i++) { /* el final incluido */
        memcpy(&v, p + (n - 8) * (size_t)i / 15, 8);
        h = pk_mix(h, v);
    }
    return h;
}

/* v0.20.26: casi todo lo que se dibuja en un cuadro es el escenario, igual que en
 * el anterior, y se volvía a convertir y a subir entero: en las escenas grandes de
 * Conker, más de la mitad del hilo del push buffer y la mitad del de la GPU. Ahora
 * los modelos que salen iguales dos cuadros seguidos quedan convertidos. Cada vez
 * se miran sus muestras (pk_sample) y, cada FIJ_REV cuadros, todos sus bytes; si el
 * juego los cambió, tienen otro número y se hacen de nuevo.
 *
 * La memoria es un anillo: se reusa lo más viejo que no se haya dibujado en los
 * últimos FIJ_LIBRE cuadros (el hilo de la GPU puede ir atrás). */
#define FIJ_N 4096u /* en grupos de 4 */
#define FIJ_COLA 8192u
#define FIJ_MB 96u
#define FIJ_REV 4u
#define FIJ_LIBRE 8u
typedef struct {
    uint64_t key[2], sample, full, id;
    const float *pk;
    uint32_t frame, verif; /* el último cuadro en que se usó, y en que se miró entero */
    uint32_t q;            /* su puesto en la cola */
    uint8_t estado;        /* 0 libre, 1 visto, 2 guardado */
    bool inquieto;         /* cambió sin que las muestras lo vieran: se mira entero en cada cuadro */
} Fijo;
static struct {
    uint8_t *buf;
    size_t at;
    uint32_t frame, qh, qt;
    Fijo ent[FIJ_N];
    struct {
        uint64_t id;
        size_t at, bytes;
        uint32_t i, uso; /* de quién es, y el último cuadro que lo usó (aunque ya sea de otro) */
    } q[FIJ_COLA]; /* los guardados, por su lugar en el anillo desde at */
    unsigned hits, puestos, cambiados;
} g_fij;
unsigned sw_fijos(unsigned *puestos, unsigned *cambiados)
{
    *puestos = g_fij.puestos, *cambiados = g_fij.cambiados;
    return g_fij.hits;
}

/* el tamaño del anillo; 0: nada se guarda, como antes */
static size_t fijo_mb(void)
{
    static int mb = -1;
    if (mb < 0) {
        const char *e = getenv("XBOXNX_FIJOS"); /* pruebas */
        mb = e ? atoi(e) : (int)FIJ_MB;
    }
    return (size_t)mb << 20;
}

/* el primero de la cola, al final (sigue donde está) */
static void fijo_atras(void)
{
    uint32_t f = g_fij.qh++ & (FIJ_COLA - 1), t = g_fij.qt++ & (FIJ_COLA - 1);
    Fijo *e = &g_fij.ent[g_fij.q[f].i];
    g_fij.q[t] = g_fij.q[f];
    if (e->estado == 2 && e->id == g_fij.q[t].id) {
        e->q = t;
    }
}

/* el primero de la cola, afuera */
static void fijo_suelta(void)
{
    uint32_t f = g_fij.qh++ & (FIJ_COLA - 1);
    Fijo *e = &g_fij.ent[g_fij.q[f].i];
    if (e->estado == 2 && e->id == g_fij.q[f].id) {
        e->estado = 1;
    }
}

/* lugar para bytes en el anillo; NULL si todo está en uso */
static uint8_t *fijo_lugar(size_t bytes, size_t *donde)
{
    if (!g_fij.buf && !(g_fij.buf = malloc(fijo_mb()))) {
        return NULL;
    }
    bytes = (bytes + 63) & ~(size_t)63;
    if (bytes > fijo_mb() / 8) {
        return NULL;
    }
    /* v0.20.59: la cola llena de modelos chicos, antes que el anillo: se suelta el
     * más viejo. Hasta acá, después de guardar 8191 (diez minutos de Halo 2) no se
     * guardaba ninguno más: todo el escenario se convertía y se subía otra vez en
     * cada cuadro hasta cerrar el juego. */
    for (uint32_t van = 64; g_fij.qt - g_fij.qh >= FIJ_COLA - 1; van--) {
        uint32_t f = g_fij.qh & (FIJ_COLA - 1);
        if (!van) {
            return NULL;
        }
        if (g_fij.frame - g_fij.q[f].uso <= FIJ_LIBRE) { /* se está usando: después de él */
            g_fij.at = g_fij.q[f].at + g_fij.q[f].bytes;
            fijo_atras();
        } else {
            fijo_suelta();
        }
    }
    for (uint32_t van = 2 * (g_fij.qt - g_fij.qh) + 4; van; van--) {
        bool hay = g_fij.qt != g_fij.qh;
        uint32_t f = g_fij.qh & (FIJ_COLA - 1);
        if (g_fij.at + bytes > fijo_mb()) { /* al principio; lo que queda hasta el final sigue donde está */
            if (hay && g_fij.q[f].at >= g_fij.at) {
                fijo_atras();
            } else {
                g_fij.at = 0;
            }
            continue;
        }
        if (!hay || g_fij.q[f].at < g_fij.at || g_fij.q[f].at >= g_fij.at + bytes) {
            *donde = g_fij.at;
            g_fij.at += bytes;
            return g_fij.buf + *donde;
        }
        if (g_fij.frame - g_fij.q[f].uso <= FIJ_LIBRE) { /* se está usando: después de él */
            g_fij.at = g_fij.q[f].at + g_fij.q[f].bytes;
            fijo_atras();
            continue;
        }
        fijo_suelta();
    }
    return NULL;
}

/* el de esta clave; si no está, el que hace más que no se usa, vacío */
static Fijo *fijo_busca(const uint64_t key[2])
{
    Fijo *g = &g_fij.ent[(key[0] >> 20) % (FIJ_N / 4) * 4], *v = NULL;
    for (int i = 0; i < 4; i++) {
        if (g[i].estado && g[i].key[0] == key[0] && g[i].key[1] == key[1]) {
            return &g[i];
        }
        if (!v || (v->estado && (!g[i].estado || g_fij.frame - g[i].frame > g_fij.frame - v->frame))) {
            v = &g[i];
        }
    }
    memset(v, 0, sizeof *v);
    v->key[0] = key[0], v->key[1] = key[1];
    return v; /* estado 0: quien llama lo deja en 1 */
}

/* todos los bytes de los tramos (los atributos de un vértice van mezclados: una vez cada uno) */
static uint64_t fijo_hash(uint32_t (*t)[2], unsigned n)
{
    uint64_t h = 7;
    for (unsigned i = 1; i < n; i++) {
        for (unsigned j = i; j && t[j][0] < t[j - 1][0]; j--) {
            uint32_t a = t[j][0], b = t[j][1];
            t[j][0] = t[j - 1][0], t[j][1] = t[j - 1][1], t[j - 1][0] = a, t[j - 1][1] = b;
        }
    }
    for (unsigned i = 0; i < n;) {
        uint32_t a = t[i][0], b = t[i][1];
        while (++i < n && t[i][0] <= b) {
            b = t[i][1] > b ? t[i][1] : b;
        }
        const uint8_t *p = mem(a, b - a);
        h = p ? hash64(p, b - a, h) : h + 1;
    }
    return h;
}

/* al terminar un cuadro (hw.c, después de gpu_end_frame) */
void sw_frame_end(void)
{
    g_fij.frame++;
    if (g_pka.used || !g_pka.on) {
        g_pka.cur = (g_pka.cur + 1) % PKA_N;
        g_pka.used = false;
    }
    g_pka.at = 0;
    memset(g_pka.ent, 0, sizeof(g_pka.ent));
    /* el turno que sigue lo usó hace PKA_N cuadros: ¿la GPU ya lo terminó? */
    int behind = gpu_frames_behind();
    g_pka.on = gpu_vulkan() && behind < PKA_N - 1;
    if (g_pka.on && !g_pka.buf[g_pka.cur]) {
        g_pka.buf[g_pka.cur] = malloc(PKA_SIZE);
        g_pka.on = g_pka.buf[g_pka.cur] != NULL;
    }
}

/* las operaciones del esténcil que cuentan (sumar y restar, con tope o dando la vuelta) */
static bool cuenta_st(uint32_t op)
{
    return op == 0x1E02 || op == 0x1E03 || op == 0x8507 || op == 0x8508;
}

static bool pk_build(GpuDraw *d)
{
    unsigned prim = S.prim, n = g_nidx;
    if (prim < 1 || prim > 10 || !n) {
        return false;
    }
    uint32_t mn = 0xFFFFFFFFu, mx = 0;
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = g_idx[i];
        mn = v < mn ? v : mn;
        mx = v > mx ? v : mx;
    }
    uint32_t range = mx - mn + 1;
    bool indexed = range <= 4u * n + 256u;
    unsigned nv = indexed ? range : n;
    unsigned k = (unsigned)__builtin_popcount(g_vs_mask);
    if (!k) {
        k = 1;
    }
    PkEnt *ent = NULL;
    uint64_t key[2] = {0, 0}, sample = 0;
    Fijo *fj = NULL;
    bool nuevo = false;
    uint32_t tramo[16][2];
    unsigned nt = 0;
    d->vs_fijo = false;
    float *out = NULL;
    if (g_pka.on && indexed) {
        /* v0.20.71: los volúmenes de sombra (GTA: San Andreas) se dibujan dos veces, una
         * suma y la otra resta, cada una de su copia: si una va con los vértices de hace un
         * cuadro, la cuenta no da y queda un triángulo oscuro. Estos se miran enteros. */
        bool cuenta = S.st_en && !S.dmask && (cuenta_st(S.st_zfail) || cuenta_st(S.st_zpass));
        key[0] = pk_mix((uint64_t)g_vs_mask << 32 | nv, mn);
        key[1] = pk_mix(0x243F6A8885A308D3ull ^ nv, (uint64_t)mn << 16 | g_vs_mask) ^ cuenta;
        for (unsigned a = 0; a < 16; a++) {
            if (!(g_vs_mask & (1u << a))) {
                continue;
            }
            uint32_t fmt = S.va_fmt[a];
            unsigned nb = attr_bytes(fmt);
            uint64_t w[2];
            if (nb) {
                w[0] = (uint64_t)fmt << 32 | (((S.va_off[a] & 0x80000000u) ? S.dma_vb : S.dma_va) + (S.va_off[a] & 0x7FFFFFFFu));
                w[1] = a;
                const uint8_t *p0 = mem((uint32_t)w[0] + mn * (fmt >> 8), (range - 1) * (fmt >> 8) + nb);
                if (!p0) {
                    return false;
                }
                if (!cuenta) {
                    sample = pk_sample(sample, p0, (size_t)(range - 1) * (fmt >> 8) + nb);
                }
                tramo[nt][0] = (uint32_t)w[0] + mn * (fmt >> 8);
                tramo[nt][1] = tramo[nt][0] + (range - 1) * (fmt >> 8) + nb;
                nt++;
            } else {
                memcpy(w, S.cur[a], 16);
                key[0] = pk_mix(key[0], a + 0x100u);
            }
            for (int q = 0; q < 2; q++) {
                key[q] = pk_mix(pk_mix(key[q], w[0]), w[1]);
            }
        }
        if (cuenta) {
            sample = fijo_hash(tramo, nt);
        }
        PkEnt *e = &g_pka.ent[key[0] % PKC_N];
        size_t bytes = (size_t)nv * k * 16;
        if (e->id && e->key[0] == key[0] && e->key[1] == key[1] && e->sample == sample) {
            d->vs_pk_id = e->id;
            d->vs_fijo = e->fijo;
            out = (float *)(uintptr_t)e->pk;
            g_pka_hits++;
        } else {
            size_t donde;
            uint8_t *lugar;
            bool mirado = false;
            ent = e;
            fj = fijo_mb() ? fijo_busca(key) : NULL;
            if (fj && fj->estado == 2 && fj->sample == sample &&
                ((!fj->inquieto && g_fij.frame - fj->verif < FIJ_REV) || (mirado = fijo_hash(tramo, nt) == fj->full))) {
                if (mirado) {
                    fj->verif = g_fij.frame;
                }
                d->vs_pk_id = fj->id;
                d->vs_fijo = true;
                out = (float *)(uintptr_t)fj->pk;
                fj->frame = g_fij.q[fj->q].uso = g_fij.frame;
                g_fij.hits++;
            } else if (fj && fj->estado == 1 && fj->sample == sample && fj->frame != g_fij.frame && (lugar = fijo_lugar(bytes, &donde))) {
                /* igual que la última vez: guardarlo */
                out = (float *)(void *)lugar;
                fj->q = g_fij.qt++ & (FIJ_COLA - 1);
                g_fij.q[fj->q].at = donde, g_fij.q[fj->q].bytes = (bytes + 63) & ~(size_t)63;
                g_fij.q[fj->q].i = (uint32_t)(fj - g_fij.ent), g_fij.q[fj->q].uso = g_fij.frame;
                fj->frame = g_fij.frame;
                fj->verif = g_fij.frame - (uint32_t)(key[0] >> 40) % FIJ_REV; /* repartidos: no todos en el mismo cuadro */
                fj->full = fijo_hash(tramo, nt);
                nuevo = true;
                g_fij.puestos++;
            } else if (fj) {
                g_fij.cambiados += fj->estado == 2;
                fj->inquieto |= fj->estado == 2 && fj->sample == sample;
                fj->estado = 1;
                fj->sample = sample;
                fj->frame = g_fij.frame;
            }
            if (!out && g_pka.at + bytes <= PKA_SIZE) {
                out = (float *)(void *)(g_pka.buf[g_pka.cur] + g_pka.at);
                g_pka.at += bytes;
                g_pka.used = true;
            } else if (!out) {
                ent = NULL;
            }
        }
    }
    bool have = d->vs_pk_id != 0;
    if (!out) {
        if (!grow((void **)&g_pk, &g_pk_cap, (size_t)nv * k * 4, sizeof(float))) {
            return false;
        }
        out = g_pk;
    }
    unsigned so = k * 4, j = 0;
    if (indexed && !have) {
        /* v0.20.23: de a 64 vértices todos los atributos, para que lo que se
         * escribe siga en la caché (antes, cada atributo recorría el modelo entero) */
        struct {
            const uint8_t *p;
            uint32_t fmt, stride, at;
        } s[16];
        for (unsigned a = 0; a < 16; a++) {
            if (!(g_vs_mask & (1u << a))) {
                continue;
            }
            uint32_t fmt = S.va_fmt[a], base = ((S.va_off[a] & 0x80000000u) ? S.dma_vb : S.dma_va) + (S.va_off[a] & 0x7FFFFFFFu);
            unsigned nb = attr_bytes(fmt);
            s[j].p = NULL, s[j].fmt = a, s[j].stride = fmt >> 8, s[j].at = j * 4;
            if (nb) {
                s[j].p = mem(base + mn * (fmt >> 8), (range - 1) * (fmt >> 8) + nb);
                s[j].fmt = fmt;
                if (!s[j].p) {
                    return false;
                }
            }
            j++;
        }
        for (unsigned v0 = 0; v0 < nv; v0 += 64) {
            unsigned c = nv - v0 < 64 ? nv - v0 : 64;
            for (unsigned i = 0; i < j; i++) {
                float *dst = out + (size_t)v0 * so + s[i].at;
                if (s[i].p) {
                    /* el último tramo sabe dónde termina; los demás, que hay más detrás */
                    attr_conv_run(s[i].fmt, s[i].p + (size_t)v0 * s[i].stride, s[i].stride, c, dst, so);
                } else { /* sin arreglo: su valor actual en todos */
                    for (unsigned v = 0; v < c; v++) {
                        memcpy(dst + (size_t)v * so, S.cur[s[i].fmt], 16);
                    }
                }
            }
        }
        have = true;
    }
    for (unsigned a = 0; a < 16 && !have; a++) {
        if (!(g_vs_mask & (1u << a))) {
            continue;
        }
        float *dst = out + j * 4;
        j++;
        uint32_t fmt = S.va_fmt[a];
        unsigned nb = attr_bytes(fmt);
        if (!nb) { /* sin arreglo: su valor actual en todos */
            for (unsigned v = 0; v < nv; v++) {
                memcpy(dst + (size_t)v * so, S.cur[a], 16);
            }
            continue;
        }
        uint32_t base = ((S.va_off[a] & 0x80000000u) ? S.dma_vb : S.dma_va) + (S.va_off[a] & 0x7FFFFFFFu);
        uint32_t stride = fmt >> 8;
        for (unsigned v = 0; v < nv; v++) { /* sin orden: uno por uno */
            const uint8_t *p = mem(base + g_idx[v] * stride, nb);
            float *o = dst + (size_t)v * so;
            if (p) {
                attr_conv(fmt, p, o);
            } else {
                o[0] = o[1] = o[2] = 0;
                o[3] = 1;
            }
        }
    }
    if (nuevo) {
        fj->pk = out;
        fj->id = g_fij.q[fj->q].id = d->vs_pk_id = ++g_pka.serial;
        fj->estado = 2;
        d->vs_fijo = true;
    }
    if (ent) {
        if (!d->vs_pk_id) {
            d->vs_pk_id = ++g_pka.serial;
        }
        ent->id = d->vs_pk_id;
        ent->fijo = d->vs_fijo;
        ent->key[0] = key[0], ent->key[1] = key[1];
        ent->sample = sample;
        ent->pk = out;
    }
    d->vs_pk = out;
    d->vs_pk_n = nv;
    d->vs_idx = NULL;
    d->vs_nidx = 0;
    d->nverts = n;
    if (indexed) {
        /* los índices (relativos a mn); quads y tiras de quads a triángulos */
        size_t cnt = 0;
        if (!grow((void **)&g_tidx, &g_tidx_cap, (size_t)n * 3 / 2 + 6, sizeof(uint32_t))) {
            return false;
        }
        if (prim == 8) {
            for (unsigned i = 0; i + 3 < n; i += 4) {
                uint32_t q0 = g_idx[i] - mn, q1 = g_idx[i + 1] - mn, q2 = g_idx[i + 2] - mn, q3 = g_idx[i + 3] - mn;
                uint32_t q[6] = {q0, q1, q2, q0, q2, q3};
                memcpy(g_tidx + cnt, q, sizeof(q));
                cnt += 6;
            }
        } else if (prim == 9) {
            for (unsigned i = 0; i + 3 < n; i += 2) {
                uint32_t q0 = g_idx[i] - mn, q1 = g_idx[i + 1] - mn, q2 = g_idx[i + 2] - mn, q3 = g_idx[i + 3] - mn;
                uint32_t q[6] = {q0, q1, q3, q0, q3, q2};
                memcpy(g_tidx + cnt, q, sizeof(q));
                cnt += 6;
            }
        } else {
            for (unsigned i = 0; i < n; i++) {
                g_tidx[i] = g_idx[i] - mn;
            }
            cnt = n;
            if (prim == 5) {
                cnt -= cnt % 3;
            } else if (prim == 2) {
                cnt -= cnt % 2;
            }
        }
        d->vs_idx = g_tidx;
        d->vs_nidx = (unsigned)cnt;
    }
    return true;
}

static void material(void)
{
    uint32_t w[80];
    unsigned n = 0, stages = S.cctl & 15;
    uint32_t prog = 0;
    for (int s = 0; s < 4; s++) {
        prog |= (g_tex_mode[s] & 31) << (5 * s);
    }
    w[n++] = prog, w[n++] = g_stage_in, w[n++] = g_dotmap, w[n++] = S.cctl, w[n++] = S.fcw0, w[n++] = S.fcw1;
    for (int s = 0; s < 4; s++) {
        bool on = g_tex_on[s] && tex_fetches(g_tex_mode[s]);
        w[n++] = on ? S.t_fmt[s] : 0;
        w[n++] = on ? S.t_filter[s] : 0;
    }
    for (unsigned i = 0; i < 8; i++) {
        bool on = i < stages;
        w[n++] = on ? S.c_icw[i] : 0, w[n++] = on ? S.c_ocw[i] : 0, w[n++] = on ? S.a_icw[i] : 0, w[n++] = on ? S.a_ocw[i] : 0;
        w[n++] = on ? S.factor0[i] : 0, w[n++] = on ? S.factor1[i] : 0;
    }
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < n; i++) {
        h = (h ^ w[i]) * 1099511628211ull;
    }
    h ^= h >> 29;
    Material *m = &g_mat[h & 511];
    for (unsigned i = 0; i < 4 && m->n && m->h != h; i++) {
        m = &g_mat[(h + i + 1) & 511];
    }
    if (m->h != h || !m->n) {
        m->h = h, m->n = 0;
        memcpy(m->w, w, n * sizeof(w[0]));
    }
    m->n++;
}

void sw_materials_write(FILE *f)
{
    fprintf(f, "materiales (veces: programa entrada mapeo etapas final0 final1 | formato/filtro x4 | por etapa: color>salida alfa>salida c0 c1):\n");
    for (unsigned i = 0; i < 512; i++) {
        const Material *m = &g_mat[i];
        if (!m->n) {
            continue;
        }
        fprintf(f, "%u: %05X %06X %03X %05X %08X %08X |", (unsigned)m->n, (unsigned)m->w[0], (unsigned)m->w[1], (unsigned)m->w[2],
                (unsigned)m->w[3], (unsigned)m->w[4], (unsigned)m->w[5]);
        for (int s = 0; s < 4; s++) {
            fprintf(f, " %X/%X", (unsigned)m->w[6 + s * 2], (unsigned)m->w[7 + s * 2]);
        }
        for (unsigned k = 0; k < (m->w[3] & 15) && k < 8; k++) {
            const uint32_t *w = m->w + 14 + k * 6;
            fprintf(f, " | %08X>%X %08X>%X %08X %08X", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4], (unsigned)w[5]);
        }
        fprintf(f, "\n");
    }
}

/* v0.20.16: las texturas (una por bit) que leen los combinadores. */
static unsigned comb_tex(void)
{
    unsigned r = 0;
#define REGS(w) do { for (int b_ = 0; b_ < 32; b_ += 8) r |= 1u << ((w) >> b_ & 15); } while (0)
    for (unsigned i = 0; i < 8 && i < (S.cctl & 15); i++) {
        REGS(S.c_icw[i]);
        REGS(S.a_icw[i]);
    }
    REGS(S.fcw0);
    REGS(S.fcw1 & 0xFFFFFF00u);
#undef REGS
    return r >> 8 & 15;
}


/* La superficie de color como la guarda la gráfica. Devuelve el formato (0: no puede). */
static unsigned gpu_dest(const Target *t, GpuDest *o)
{
    unsigned fmt = t->bpp == 4 ? t->fmt : 0;
    o->pa = (uint32_t)(t->color - S.ram);
    o->pitch = t->pitch;
    o->swz = t->swz;
    o->b8 = 0;
    o->w = (int)(t->pitch / (t->bpp ? t->bpp : 4));
    o->h = t->swz ? 1 << ((S.surf_format >> 24) & 0xFF) : t->y1;
    if (t->swz && t->bpp == 2) {
        fmt = 5, o->pitch *= 2; /* en la GPU, de 32 bits sin alfa */
    }
    if (!t->swz && (t->fmt == 9 || t->fmt == 0xA) && gpu_vulkan()) { /* v0.20.39: también las de 8 bits */
        o->b8 = t->fmt - 8;
        fmt = 5, o->pitch = t->pitch / t->bpp * 4;
    }
    /* y las de 16 lineales: el resplandor de Mortal Kombat: Shaolin Monks lo
     * hacía la CPU, 75 de los 82 ms de cada cuadro. v0.20.48: también la
     * pantalla, si es de 16 bits (Max Payne): 130 ms por cuadro. */
    if (!t->swz && t->bpp == 2 && t->fmt <= 3 && gpu_vulkan()) {
        o->b8 = t->fmt == 3 ? 3 : 4;
        fmt = 5, o->pitch = t->pitch * 2;
    }
    return fmt;
}

static bool gpu_try(const Target *t, const OutVert *ov)
{
    _Static_assert(sizeof(OutVert) == GPU_VERT_FLOATS * sizeof(float), "OutVert para la GPU");
    /* v0.20.40: queda de un dibujo al otro (1.5 KB, casi todo texturas apagadas):
     * se limpia solo lo que se usa */
    static GpuDraw d;
    memset(&d, 0, offsetof(GpuDraw, tex));
    memset((uint8_t *)&d + offsetof(GpuDraw, other_input), 0, sizeof(d) - offsetof(GpuDraw, other_input));
    d.prim = S.prim;
    d.nverts = S.nin;
    d.verts = (const float *)ov;
    d.query = g_zpass_on;
    d.epoch = g_gpu_epoch;
    if (g_vs_draw) {
        if (g_nidx) {
            g_zone = Z_PACK;
            bool pk = pk_build(&d);
            g_zone = Z_SETUP;
            if (!pk) {
                return false;
            }
        } else {
            d.vs_in = &S.in[0][0][0];
        }
        d.vs_mask = g_vs_mask;
        if (g_ffp.on) {
            d.vs_consts = &g_ffp.c[0][0];
            d.c_tramo = true, d.c_lo = g_ffp.en_cola ? 191 : 0, d.c_hi = 191; /* sin cambios: casi nada que comparar */
        } else {
            d.vs_consts = S.consts;
            d.c_tramo = true, d.c_lo = g_ffp.en_cola ? 0 : g_c_lo, d.c_hi = g_ffp.en_cola ? 191 : g_c_hi;
        }
        d.vs_key = g_vs_key;
        d.vs_src = g_src_key == g_vs_key ? g_vs_src : NULL; /* el GPU ya lo tiene compilado */
    }
    GpuDest o;
    d.fmt = gpu_dest(t, &o);
    d.color_pa = o.pa, d.pitch = o.pitch, d.b8 = o.b8, d.w = o.w;
    d.swz = o.swz;
    d.swz_h = o.swz ? o.h : 0;
    d.h = t->y1;
    if (t->zeta) {
        d.zeta_pa = (uint32_t)(t->zeta - S.ram);
        d.zpitch = t->zpitch;
        d.zfmt = t->zfmt;
    }
    d.zmax = t->zmax > 0 ? t->zmax : (((S.surf_format >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f);
    int r[4] = {t->x0, t->y0, t->x1, t->y1};
    recorta_ventana(r);
    d.x0 = r[0], d.y0 = r[1], d.x1 = r[2], d.y1 = r[3];
    aa_escala(&d.ax, &d.ay);
    d.blend = S.blend, d.dtest = S.dtest, d.dmask = S.dmask, d.cull = S.cull, d.atest = S.atest;
    d.sfac = S.sfac, d.dfac = S.dfac, d.beq = S.beq, d.bcolor = S.bcolor, d.dfunc = S.dfunc;
    d.cull_face = S.cull_face, d.front_face = S.front_face, d.cmask = S.cmask, d.afunc = S.afunc, d.aref = S.aref;
    if (t->swz && t->bpp == 2) {
        d.cmask &= 0x00FFFFFFu; /* no guarda la alfa: vale 1 */
    }
    if (d.b8) {
        d.cmask &= d.b8 == 1 ? 0x00000001u : d.b8 == 2 ? 0x00000101u : 0x00FFFFFFu;
    }
    d.cctl = S.cctl, d.fcw0 = S.fcw0, d.fcw1 = S.fcw1, d.fog_color = S.fog_color;
    d.fc0 = S.fc0, d.fc1 = S.fc1;
    d.fog = S.fog_en != 0; /* el factor lo da oFog del vertex program */
    d.fog_mode = S.fog_mode;
    d.fog_gen = S.fog_gen;
    d.fog_p[0] = f32(S.fog_p[0]), d.fog_p[1] = f32(S.fog_p[1]), d.fog_p[2] = f32(S.fog_p[2]);
    d.poff = S.poff != 0;
    d.poff_factor = f32(S.poff_factor), d.poff_bias = f32(S.poff_bias);
    d.stest = S.st_en != 0;
    d.swrite = (S.control0 & 1) != 0;
    d.wbuf = (S.control0 >> 16) & 1;
    d.clip_min = f32(g_clip_min);
    d.sfunc = S.st_func, d.sref = S.st_ref, d.sfmask = S.st_fmask, d.smask = S.st_mask;
    d.sop_fail = S.st_fail, d.sop_zfail = S.st_zfail, d.sop_zpass = S.st_zpass;
    /* v0.18.70 (como xemu): sin SET_SPECULAR_ENABLE, oD1 vale (0,0,0,1); su
     * alfa solo cuenta con ALPHA_FROM_MATERIAL_SPECULAR. Los puntos: su
     * tamaño (SET_POINT_SIZE en octavos, u oPts con los parámetros) y el
     * sprite (POINT_SMOOTH: la etapa 3 toma la coordenada dentro del punto) */
    d.spec = S.spec_en != 0;
    d.spec_a1 = !(S.light_ctl & (1u << 17));
    d.psprite = S.pt_smooth != 0;
    d.psize = S.pt_params ? -1.0f : (S.pt_size ? (float)S.pt_size / 8.0f : 1.0f);
    memcpy(d.c_icw, S.c_icw, sizeof(d.c_icw));
    memcpy(d.a_icw, S.a_icw, sizeof(d.a_icw));
    memcpy(d.c_ocw, S.c_ocw, sizeof(d.c_ocw));
    memcpy(d.a_ocw, S.a_ocw, sizeof(d.a_ocw));
    memcpy(d.factor0, S.factor0, sizeof(d.factor0));
    memcpy(d.factor1, S.factor1, sizeof(d.factor1));
    d.other_input = (g_stage_in & ~0xFFFu) | (g_dotmap & 0xFFFu);
    d.eye[0] = f32(g_eye[0]), d.eye[1] = f32(g_eye[1]), d.eye[2] = f32(g_eye[2]);
    unsigned bump_from = 0, dot_from = 0; /* las etapas que otra lee como desplazamiento o como vector */
    for (int s = 1; s < 4; s++) {
        unsigned m = g_tex_mode[s];
        for (int i = 0; i < 6; i++) {
            d.bump[s][i] = f32(g_bump[s][i]);
        }
        if (g_tex_on[s] && (m == 6 || m == 7)) {
            bump_from |= 1u << stage_input(s);
        } else if (g_tex_on[s] && m >= 9) {
            dot_from |= 1u << stage_input(s);
        }
    }
    unsigned comb_from = comb_tex();
    for (int s = 0; s < 4; s++) {
        GpuTex *g = &d.tex[s];
        if (!g_tex_on[s]) {
            if (g->on) {
                memset(g, 0, sizeof(*g));
            }
            continue;
        }
        memset(g, 0, offsetof(GpuTex, ctx));
        g->on = true;
        g->mode = g_tex_mode[s];
        if (!tex_fetches(g->mode)) {
            continue;
        }
        const Tex *x = &g_tex[s];
        g->addr = (uint32_t)(x->base - S.ram);
        g->fmt = x->fmt, g->w = x->w, g->h = x->h, g->depth = x->depth, g->aw = x->aw;
        g->cube = x->cube && mode_cube(g->mode);
        g->linear = x->linear;
        g->bilinear = x->bilinear;
        /* G8B8 con signo (GSIGNED y BSIGNED del filtro) para BUMPENVMAP: el agua de Halo 2 */
        g->sgn = x->sgn;
        /* v0.20.16: y si los combinadores o un producto punto usan ese valor */
        if (x->depth || (s == 3 && g->mode == 0x12) ||
            (x->sgn && ((comb_from | dot_from) >> s & 1 || ((bump_from >> s & 1) && x->sgn != 15)))) {
            d.sgn_val = true;
        }
        {
            /* v0.18.70: el filtro de lejos (bits 16..23: 3 y 4 el nivel más
             * cercano, 5 y 6 mezclando dos) si la textura trae niveles, y
             * la anisotropía (bits 4..5 del control: 1 a 4) */
            unsigned minf = (S.t_filter[s] >> 16) & 0xFF, levels = (S.t_fmt[s] >> 16) & 0xF;
            g->mip = (uint8_t)(levels > 1 && !x->linear ? (minf >= 5 ? 2 : minf >= 3 ? 1 : 0) : 0);
            g->aniso = (uint8_t)(1 + ((S.t_ctl0[s] >> 4) & 3));
            g->akill = (S.t_ctl0[s] >> 2) & 1;
        }
        g->au = x->au, g->av = x->av;
        /* v0.22.5: BORDER_SOURCE (bit 3 del formato): el color que puso el juego.
         * La sombra de cada personaje pide blanco (sin sombra) afuera. */
        g->border = (S.t_fmt[s] & 8) ? g_tborder[s] : 0;
        g->data = x->base;
        g->bytes = x->bytes;
        g->pal = x->pal;
        g->pal_bytes = x->pal ? x->pal_n * 4 : 0;
        g->decode = gpu_decode;
        _Static_assert(sizeof(Tex) <= sizeof(g->ctx), "Tex en GpuTex.ctx");
        memcpy(g->ctx, x, sizeof(Tex));
    }
    bool ok = gpu_draw(&d);
    if (ok && d.vs_consts) {
        g_ffp.en_cola = g_ffp.on;
        if (!g_ffp.on) {
            g_c_lo = 255, g_c_hi = 0; /* ya las tiene */
        }
    }
    return ok;
}

/* ---- v0.20.69: la capa de video ---- */
typedef struct VideoCtx { const uint8_t *q; uint32_t pitch, w, h; bool uyvy; } VideoCtx;
static inline uint32_t yuv_px(int y, int u, int v)
{
    const int c = 298 * (y - 16) + 128;
    int r = (c + 409 * v) >> 8, g = (c - 100 * u - 208 * v) >> 8, b = (c + 516 * u) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r, g = g < 0 ? 0 : g > 255 ? 255 : g, b = b < 0 ? 0 : b > 255 ? 255 : b;
    return 0xFF000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}
static void video_decode(const void *ctx, int face, uint32_t *out)
{
    VideoCtx c;
    (void)face;
    memcpy(&c, ctx, sizeof(c));
    const int iy = c.uyvy, iu = !c.uyvy;
    for (uint32_t y = 0; y < c.h; y++, out += c.w) {
        const uint8_t *q = c.q + (size_t)y * c.pitch;
        for (uint32_t x = 0; x < c.w; x++) {
            const uint8_t *p = q + (x >> 1) * 4;
            out[x] = yuv_px(p[iy + (x & 1) * 2], p[iu] - 128, p[iu + 2] - 128);
        }
    }
}

/* Sin la gráfica: directo a la pantalla, en la RAM. */
static void video_cpu(const SwVideo *v, const VideoCtx *c)
{
    for (int y = v->y < 0 ? -v->y : 0; y < v->dh && v->y + y < v->scr_h; y++) {
        int sy = (int)(v->v + ((float)y + 0.5f) * v->vh / (float)v->dh);
        sy = sy < 0 ? 0 : sy >= v->h ? v->h - 1 : sy;
        const uint8_t *q = c->q + (size_t)sy * c->pitch;
        uint8_t *o = S.ram + v->dst + (size_t)(v->y + y) * v->dpitch;
        for (int x = v->x < 0 ? -v->x : 0; x < v->dw && v->x + x < v->scr_w; x++) {
            int sx = (int)(v->u + ((float)x + 0.5f) * v->uw / (float)v->dw);
            sx = sx < 0 ? 0 : sx >= v->w ? v->w - 1 : sx;
            const uint8_t *p = q + (sx >> 1) * 4;
            uint32_t a = yuv_px(p[c->uyvy + (sx & 1) * 2], p[!c->uyvy] - 128, p[!c->uyvy + 2] - 128);
            if (v->dbpp == 4) {
                memcpy(o + (v->x + x) * 4, &a, 4);
            } else {
                uint16_t t = v->r565 ? (uint16_t)((a >> 8 & 0xF800) | (a >> 5 & 0x07E0) | (a >> 3 & 0x1F))
                                     : (uint16_t)((a >> 9 & 0x7C00) | (a >> 6 & 0x03E0) | (a >> 3 & 0x1F));
                memcpy(o + (v->x + x) * 2, &t, 2);
            }
        }
    }
}

bool sw_video(const SwVideo *v)
{
    const uint64_t fin = (uint64_t)v->pa + (uint64_t)v->pitch * (uint64_t)(v->h > 0 ? v->h : 0);
    const uint64_t dfin = (uint64_t)v->dst + (uint64_t)v->dpitch * (uint64_t)(v->scr_h > 0 ? v->scr_h : 0);
    if (!S.ram || v->w < 2 || v->h < 1 || v->w > 2048 || v->h > 2048 || v->dw < 1 || v->dh < 1 || v->pitch < (uint32_t)v->w * 2 ||
        fin > S.ram_size || dfin > S.ram_size || v->dpitch < (uint32_t)(v->scr_w * v->dbpp)) {
        return false;
    }
    const VideoCtx c = {S.ram + v->pa, v->pitch, (uint32_t)v->w & ~1u, (uint32_t)v->h, v->uyvy};
    if (!gpu_enabled() || (v->dbpp == 2 && !gpu_vulkan())) {
        video_cpu(v, &c);
        return true;
    }
    static GpuDraw d;
    static OutVert q[4];
    memset(&d, 0, sizeof(d));
    memset(q, 0, sizeof(q));
    for (int i = 0; i < 4; i++) {
        const int der = i == 1 || i == 2, aba = i >= 2;
        float *f = (float *)&q[i]; /* pos, col0, col1, tex[0]: como los de un dibujo */
        f[0] = (float)(v->x + (der ? v->dw : 0)), f[1] = (float)(v->y + (aba ? v->dh : 0)), f[3] = 1;
        f[4] = f[5] = f[6] = f[7] = 1;
        f[12] = v->u + (der ? v->uw : 0), f[13] = v->v + (aba ? v->vh : 0), f[15] = 1;
    }
    d.prim = 8, d.nverts = 4, d.verts = (const float *)q;
    d.color_pa = v->dst, d.fmt = 5, d.pitch = v->dpitch / (uint32_t)v->dbpp * 4;
    d.b8 = v->dbpp == 4 ? 0 : v->r565 ? 3 : 4;
    d.w = v->scr_w, d.h = v->scr_h, d.x1 = v->scr_w, d.y1 = v->scr_h;
    d.zmax = 16777215.0f;
    d.cmask = 0x00010101u;
    d.epoch = ++g_gpu_epoch; /* la imagen es otra, aunque esté en el mismo lugar */
    /* un combinador: la textura tal cual */
    d.cctl = 1, d.c_icw[0] = 0x08200000u, d.a_icw[0] = 0x18200000u, d.c_ocw[0] = d.a_ocw[0] = 0xC00u;
    d.fcw0 = 0x0000000Cu, d.fcw1 = 0x00001C80u;
    d.psize = 1;
    GpuTex *g = &d.tex[0];
    g->on = true, g->mode = 1, g->addr = v->pa, g->fmt = v->uyvy ? 0x25 : 0x24;
    g->w = c.w, g->h = c.h, g->linear = true, g->bilinear = true, g->au = g->av = 3, g->aw = 3, g->aniso = 1;
    g->data = c.q, g->bytes = v->pitch * (uint32_t)v->h;
    g->decode = video_decode;
    _Static_assert(sizeof(VideoCtx) <= sizeof(g->ctx), "VideoCtx en GpuTex.ctx");
    memcpy(g->ctx, &c, sizeof(c));
    return gpu_draw(&d);
}

static OutVert *g_xf_out;

/* Los vértices i con i % n == part (cada hilo los suyos). */
static void transform_part(void *arg, int part, int n)
{
    (void)arg;
    unsigned chunk = (S.nin + (unsigned)n - 1) / (unsigned)n, i0 = (unsigned)part * chunk;
    unsigned i1 = i0 + chunk < S.nin ? i0 + chunk : S.nin;
    for (unsigned i = i0; i < i1; i++) {
        transform(S.in[i], &g_xf_out[i]);
    }
}

/* 4c: el vertex program como vertex shader en el GPU. El GLSL se hace una vez
 * por programa (y si no se puede traducir, la CPU lo hace como siempre). */

void sw_set_vs_gpu(bool on) { g_vs_gpu = on; }

/* Lo que ya se sabe de cada vertex program visto, por su clave: si tiene
 * versión GLSL y qué entradas usa. Así, cuando el juego vuelve a poner un
 * programa que ya se vio (pasa cientos de veces por cuadro), no hay que
 * decodificarlo ni escribir su GLSL otra vez. */
typedef struct VsEnt {
    uint64_t key;
    uint16_t mask;
    uint8_t st; /* 1: con GLSL · 2: sin traducir (lo hace la CPU) · 3: programa inválido */
} VsEnt;
#define VS_ENTS 4096
static VsEnt g_vsent[VS_ENTS];

/* El texto del programa puesto para el hilo de la GPU: su GLSL o, con Vulkan
 * (v0.21.0), sus palabras en hexadecimal (gpu_vk.c las pasa a SPIR-V). El
 * GLSL se hace igual: dice si se puede traducir y qué entradas usa. */
static bool vs_text(uint16_t *mask)
{
    if (!vsh_glsl(&S.prog, g_vs_src, sizeof(g_vs_src), mask)) {
        return false;
    }
    if (gpu_vulkan()) {
        static const char hx[] = "0123456789abcdef";
        unsigned max;
        const uint32_t *w = prog_words(&max), *end = w + max * 4;
        char *o = g_vs_src;
        _Static_assert(sizeof(g_vs_src) > FP_MAX * 32 + 1, "g_vs_src para las palabras");
        for (bool fin = false; !fin && w < end; w += 4) {
            fin = (w[3] & 1u) != 0;
            for (int k = 0; k < 4; k++) {
                for (int b = 28; b >= 0; b -= 4) {
                    *o++ = hx[(w[k] >> b) & 15];
                }
            }
        }
        *o = 0;
    }
    return true;
}

static VsEnt *vs_ent(void)
{
    VsEnt *e = &g_vsent[(S.pkey >> 1) & (VS_ENTS - 1)];
    if (e->key != S.pkey) {
        e->key = S.pkey;
        e->mask = 0;
        if (!prog_parse()) {
            e->st = 3;
        } else if (vs_text(&e->mask)) {
            e->st = 1;
            g_src_key = S.pkey;
        } else {
            e->st = 2;
            g_src_key = 0;
            S.st.vs_untranslated++;
        }
    }
    return e;
}

static bool gpu_try_vs(const Target *t)
{
    if (!g_vs_gpu) {
        return false;
    }
    VsEnt *e = vs_ent();
    if (e->st != 1) {
        return false;
    }
    int gs = gpu_vs_state(S.pkey);
    if (gs == 2) {
        return false;
    }
    if (gs == 0) { /* el GPU todavía no lo tiene: con su texto, que lo compile */
        if (g_src_key != S.pkey) {
            g_src_key = 0;
            if (!prog_parse() || !vs_text(&e->mask)) {
                return false;
            }
            g_src_key = S.pkey;
        }
        if (!gpu_vs_prepare(S.pkey, g_vs_src)) {
            return false; /* no compila, o le toca en el cuadro siguiente: la CPU */
        }
    }
    g_vs_key = S.pkey;
    g_vs_mask = e->mask;
    g_vs_draw = true;
    bool ok = gpu_try(t, NULL);
    g_vs_draw = false;
    if (ok) {
        S.st.vs_gpu_draws++;
    }
    return ok;
}

/* v0.20.49: un dibujo de la función fija, con su vertex program. Los puntos no:
 * su tamaño sale de otro lado. false: lo hace la CPU. */
static bool ff_try(const Target *t)
{
    if (g_ff_cpu < 0) {
        g_ff_cpu = getenv("XBOXNX_FF_CPU") != NULL;
    }
    if (g_ff_cpu || !g_vs_gpu || S.prim == 1) {
        return false;
    }
    uint8_t tex = 0;
    for (int s = 0; s < 4; s++) {
        tex |= (uint8_t)((g_tex_mode[s] != 0) << s);
    }
    if (g_ffp.toca || tex != g_ffp.tex) {
        FfKey k;
        ff_key(&S.ff, S.light_ctl, S.fog_gen, tex, &k);
        if (!g_ffp.pkey || memcmp(&k, &g_ffp.key, sizeof(k))) {
            g_ffp.key = k;
            g_ffp.pkey = 0;
            if (g_ffp.pok) {
                nv2a_vsh_program_destroy(&g_ffp.prog);
            }
            g_ffp.pok = g_ffp.parsed = false;
            if (ff_program(&k, &g_ffp.p)) {
                uint64_t h = 1469598103934665603ull;
                for (unsigned i = 0; i < g_ffp.p.n * 4; i++) {
                    h = (h ^ g_ffp.p.w[i]) * 1099511628211ull;
                }
                g_ffp.pkey = h | 1;
            }
        }
        g_ffp.tex = tex;
        g_ffp.toca = false;
        if (g_ffp.pkey) {
            ff_consts(&S.ff, &k, S.consts + 59 * 4, g_ffp.c);
            g_ffp.en_cola = false;
        }
    }
    if (!g_ffp.pkey) {
        return false;
    }
    /* en lugar del programa del juego, y se deja como estaba */
    Nv2aVshProgram prog = S.prog;
    uint64_t key = S.pkey;
    bool pok = S.pok, parsed = g_pparsed;
    S.prog = g_ffp.prog, S.pkey = g_ffp.pkey, S.pok = g_ffp.pok, g_pparsed = g_ffp.parsed;
    g_ffp.on = true;
    bool ok = gpu_try_vs(t);
    g_ffp.on = false;
    g_ffp.prog = S.prog, g_ffp.pok = S.pok, g_ffp.parsed = g_pparsed;
    S.prog = prog, S.pkey = key, S.pok = pok, g_pparsed = parsed;
    return ok;
}

static void draw_(void);

static void draw(void)
{
    ZONE_SET(Z_SETUP);
    draw_();
    ZONE_END();
}

static void draw_(void)
{
    if (g_skip) {
        S.st.skipped_frames_draws++;
        return;
    }
    if (!S.nin && !g_nidx) {
        return;
    }
    S.st.draws++;
    bool ff = (S.xform_mode & 3) != 2;
    S.st.ff_draws += ff;
    Target t;
    if (!target(&t)) {
        S.st.no_target++;
        S.st.no_target_n[S.st.no_target_why < 7 ? S.st.no_target_why : 0]++;
        if (S.st.no_target_why == 3) {
            S.st.no_target_swz_fmt = S.surf_format;
        }
        return;
    }
    if (!ff) {
        run_program(); /* la clave del programa puesto */
    }
    g_akill = 0;
    for (int s = 0; s < 4; s++) {
        g_tex_mode[s] = (S.shader_prog >> (5 * s)) & 0x1F;
        /* v0.20.14: las que no leen textura (pasar las coordenadas, un producto
         * punto para la que sigue) cuentan aunque la suya esté apagada */
        g_tex_on[s] = g_tex_mode[s] && (!tex_fetches(g_tex_mode[s]) || ((S.t_ctl0[s] >> 30) & 1));
        g_mode_n[g_tex_mode[s]]++;
        if (g_tex_on[s] && tex_fetches(g_tex_mode[s])) {
            g_fmt_n[(S.t_fmt[s] >> 8) & 0xFF]++;
            g_tex_on[s] = tex_setup(s, &g_tex[s]);
            if (g_tex_on[s] && tex_fetches(g_tex_mode[s]) && ((S.t_ctl0[s] >> 2) & 1)) {
                g_akill |= 1u << s;
            }
        }
    }
    if (g_mat_on) {
        material();
    }
    /* v0.20.38: un mapa de sombras. La GPU todavía no los hace y nadie lee el de
     * la RAM (texel da "sin sombra"): por la CPU solo quitaba tiempo. */
    if (gpu_enabled() && t.bpp == 2 && !t.swz && color_apagado() && !g_zpass_on) {
        g_sombras++;
        return;
    }
    if (gpu_enabled() && (ff ? ff_try(&t) : gpu_try_vs(&t))) {
        return; /* los vértices los transformó el GPU */
    }
    if (!ff && !prog_parse()) {
        return; /* programa inválido */
    }
    if (g_nidx) {
        idx_materialize(); /* la CPU: todos los vértices armados, como antes */
    }
    if (!S.nin) {
        return;
    }
    OutVert *ov = malloc((size_t)S.nin * sizeof(OutVert));
    if (!ov) {
        return;
    }
    g_xf_out = ov;
    g_zone = Z_XFORM;
    if (S.nin >= 192 && workers_count() > 1) {
        workers_run(transform_part, NULL); /* los vértices repartidos entre los hilos */
    } else {
        transform_part(NULL, 0, 1);
    }
    {
        __typeof__(S.st.last) *L = &S.st.last;
        memset(L, 0, sizeof(*L));
        L->prim = S.prim;
        L->nverts = S.nin;
        L->target_pa = (uint32_t)(t.color - S.ram);
        L->target_pitch = t.pitch;
        L->target_fmt = S.surf_format;
        L->zeta_pa = t.zeta ? (uint32_t)(t.zeta - S.ram) : 0;
        L->tex_on = g_tex_on[0];
        L->tex_mode = g_tex_mode[0];
        L->tex_fmt = (S.t_fmt[0] >> 8) & 0xFF;
        if (g_tex_on[0] && tex_fetches(g_tex_mode[0])) {
            L->tex_pa = (uint32_t)(g_tex[0].base - S.ram);
            L->tex_w = g_tex[0].w;
            L->tex_h = g_tex[0].h;
        }
        memcpy(L->pos, ov[0].pos, sizeof(L->pos));
        memcpy(L->d0, ov[0].col[0], sizeof(L->d0));
        memcpy(L->t0, ov[0].tex[0], sizeof(L->t0));
        L->cctl = S.cctl;
        L->fcw0 = S.fcw0;
        L->fcw1 = S.fcw1;
        L->first_px = 0xFFFFFFFFu;
    }
    if (gpu_enabled()) {
        if (gpu_try(&t, ov)) {
            free(ov);
            return;
        }
        if (t.swz) { /* con swizzle solo la GPU */
            S.st.no_target++;
            S.st.no_target_n[3]++;
            free(ov);
            return;
        }
        /* la GPU no pudo: el software, sobre la RAM al día */
        gpu_flush_surface((uint32_t)(t.color - S.ram));
    }
    {
        int fx, fy;
        aa_escala(&fx, &fy);
        for (unsigned i = 0; fx > 1 && i < S.nin; i++) {
            ov[i].pos[0] *= (float)fx, ov[i].pos[1] *= (float)fy;
        }
        int r[4] = {t.x0, t.y0, t.x1, t.y1}; /* la GPU ya no usa t: desde aquí, lo que se dibuja */
        recorta_ventana(r);
        t.x0 = r[0], t.y0 = r[1], t.x1 = r[2], t.y1 = r[3];
    }
    g_zone = Z_RASTER;
    uint64_t px0 = S.st.pixels, tr0 = S.st.triangles;
    unsigned n = S.nin;
    switch (S.prim) {
    case 5: /* triángulos */
        for (unsigned i = 0; i + 2 < n; i += 3) {
            tri(&t, &ov[i], &ov[i + 1], &ov[i + 2]);
        }
        break;
    case 6: /* tira */
        for (unsigned i = 0; i + 2 < n; i++) {
            if (i & 1) {
                tri(&t, &ov[i + 1], &ov[i], &ov[i + 2]);
            } else {
                tri(&t, &ov[i], &ov[i + 1], &ov[i + 2]);
            }
        }
        break;
    case 7:  /* abanico */
    case 10: /* polígono */
        for (unsigned i = 1; i + 1 < n; i++) {
            tri(&t, &ov[0], &ov[i], &ov[i + 1]);
        }
        break;
    case 8: /* quads */
        for (unsigned i = 0; i + 3 < n; i += 4) {
            tri(&t, &ov[i], &ov[i + 1], &ov[i + 2]);
            tri(&t, &ov[i], &ov[i + 2], &ov[i + 3]);
        }
        break;
    case 9: /* tira de quads */
        for (unsigned i = 0; i + 3 < n; i += 2) {
            tri(&t, &ov[i], &ov[i + 1], &ov[i + 3]);
            tri(&t, &ov[i], &ov[i + 3], &ov[i + 2]);
        }
        break;
    default: /* puntos y líneas: todavía no */
        break;
    }
    raster_flush(&t);
    if (gpu_enabled()) {
        gpu_invalidate((uint32_t)(t.color - S.ram), t.pitch * (uint32_t)t.y1);
    }
    free(ov);
    S.st.last.pixels = S.st.pixels - px0;
    S.st.last.tris = S.st.triangles - tr0;
    if (g_zpass_on) {
        g_zpass_sw += S.st.last.pixels;
    }
}

static void zclear(uint32_t flags)
{
    if (!(flags & 3) || g_skip) {
        return;
    }
    Target t;
    if (!target(&t) || !t.zeta) {
        return;
    }
    int fx, fy;
    aa_escala(&fx, &fy);
    int x0 = (int)(S.clear_h & 0xFFFF) * fx, x1 = (int)((S.clear_h >> 16) + 1) * fx;
    int y0 = (int)(S.clear_v & 0xFFFF) * fy, y1 = (int)((S.clear_v >> 16) + 1) * fy;
    if (x1 > t.x1) x1 = t.x1;
    if (y1 > t.y1) y1 = t.y1;
    GpuDest o;
    const unsigned fmt = gpu_dest(&t, &o);
    if (gpu_enabled() && gpu_clear_zeta((uint32_t)(t.zeta - S.ram), t.zpitch, t.y1, x0, y0, x1, y1, S.zs_clear, t.zfmt,
                                        flags, fmt >= 4 && fmt <= 8 ? &o : NULL)) {
        return;
    }
    uint32_t m = t.zfmt == 1 ? 0xFFFF : ((flags & 1 ? 0xFFFFFF00u : 0) | (flags & 2 ? 0xFFu : 0));
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (t.zfmt == 1) {
                uint16_t v = (uint16_t)S.zs_clear;
                memcpy(t.zeta + (uint32_t)y * t.zpitch + (uint32_t)x * 2, &v, 2);
            } else {
                uint8_t *p = t.zeta + (uint32_t)y * t.zpitch + (uint32_t)x * 4;
                uint32_t old;
                memcpy(&old, p, 4);
                uint32_t v = (old & ~m) | (S.zs_clear & m);
                memcpy(p, &v, 4);
            }
        }
    }
}

/* ---------------------------------------------------------------- métodos */

static void set_attr(unsigned a, unsigned comp, float v, bool emit)
{
    if (a >= 16) {
        return;
    }
    S.cur[a][comp] = v;
    if (emit && a == 0 && S.begun) {
        push_vertex(S.cur);
    }
}

static void sw_method_(uint32_t m, uint32_t v);

/* v0.22.9: n palabras seguidas de un paquete (método m, m + 4...), de una vez.
 * Las constantes de los vertex programs son un tercio de lo que no son
 * índices: directo a su lugar. */
void sw_method_run(uint32_t m, const uint32_t *w, unsigned n)
{
    if (!S.ram) {
        return;
    }
    ZONE_SET(Z_METH);
    unsigned i = 0;
    if (m >= 0x0B80 && m + 4 * n <= 0x0C00) {
        while (i < n && S.cword) {
            sw_method_(m + 4 * i, w[i]);
            i++;
        }
        unsigned k = (n - i) / 4;
        if (k && S.cload + k <= 192) {
            memcpy(&S.consts[S.cload * 4], w + i, (size_t)k * 16);
            c_toca(S.cload, S.cload + k - 1);
            S.cload += k;
            i += k * 4;
        }
    }
    for (; i < n; i++) {
        sw_method_(m + 4 * i, w[i]);
    }
    ZONE_END();
}

void sw_method(uint32_t m, uint32_t v)
{
    ZONE_SET(Z_METH);
    sw_method_(m, v);
    ZONE_END();
}

static void sw_method_(uint32_t m, uint32_t v)
{
    if (!S.ram) {
        return;
    }
    switch (m) {
    case 0x0184: S.dma_a = S.dma(v); return;
    case 0x0188: S.dma_b = S.dma(v); return;
    case 0x0194: S.dma_color = S.dma(v); S.has_color = v != 0; return;
    case 0x0198: S.dma_zeta = S.dma(v); S.has_zeta = v != 0; return;
    case 0x019C: S.dma_va = S.dma(v); return;
    case 0x01A0: S.dma_vb = S.dma(v); return;
    case 0x0200: S.clip_h = v; return;
    case 0x0204: S.clip_v = v; return;
    case 0x0208: S.surf_format = v; return;
    case 0x020C: S.surf_pitch = v; return;
    case 0x0210: S.color_off = v; return;
    case 0x0214: S.zeta_off = v; return;
    case 0x0288: S.fcw0 = v; return;
    case 0x028C: S.fcw1 = v; return;
    case 0x0290: S.control0 = v; return;
    case 0x0394: g_clip_min = v; return; /* v0.22.6 */
    case 0x0294: S.light_ctl = v; g_ffp.toca = true; return;
    case 0x03B8: S.spec_en = v & 1; return;
    case 0x0318: S.pt_params = v & 1; return;
    case 0x031C: S.pt_smooth = v & 1; return;
    case 0x043C: S.pt_size = v; return;
    case 0x029C: S.fog_mode = v; return;
    case 0x02A0: S.fog_gen = v; g_ffp.toca = true; return; /* v0.18.89: SET_FOG_GEN_MODE */
    case 0x02A4: S.fog_en = v & 1; return;
    case 0x02A8: S.fog_color = v; return;
    case 0x032C: S.st_en = v & 1; return;
    case 0x0338: S.poff = v & 1; return;
    case 0x0360: S.st_mask = v; return;
    case 0x0364: S.st_func = v; return;
    case 0x0368: S.st_ref = v; return;
    case 0x036C: S.st_fmask = v; return;
    case 0x0370: S.st_fail = v; return;
    case 0x0374: S.st_zfail = v; return;
    case 0x0378: S.st_zpass = v; return;
    case 0x0384: S.poff_factor = v; return;
    case 0x0388: S.poff_bias = v; return;
    case 0x09C0: S.fog_p[0] = v; return;
    case 0x09C4: S.fog_p[1] = v; return;
    case 0x09C8: S.fog_p[2] = v; return;
    case 0x1E20: S.fc0 = v; return;
    case 0x1E24: S.fc1 = v; return;
    case 0x0300: S.atest = v & 1; return;
    case 0x0304: S.blend = v & 1; return;
    case 0x0308: S.cull = v & 1; return;
    case 0x030C: S.dtest = v & 1; return;
    case 0x033C: S.afunc = v; return;
    case 0x0340: S.aref = v; return;
    case 0x0344: S.sfac = v; return;
    case 0x0348: S.dfac = v; return;
    case 0x034C: S.bcolor = v; return;
    case 0x0350: S.beq = v; return;
    case 0x0354: S.dfunc = v; return;
    case 0x0358: S.cmask = v; return;
    case 0x035C: S.dmask = v & 1; return;
    case 0x039C: S.cull_face = v; return;
    case 0x03A0: S.front_face = v; return;
    case 0x1D8C: S.zs_clear = v; return;
    case 0x1D94: zclear(v); return;
    case 0x1D98: S.clear_h = v; return;
    case 0x1D9C: S.clear_v = v; return;
    case 0x1E60: S.cctl = v; return;
    case 0x1E70: S.shader_prog = v; return;
    case 0x1E74: g_dotmap = v; return;
    case 0x181C: case 0x1820: case 0x1824: g_eye[(m - 0x181C) / 4] = v; return;
    case 0x1E78: g_stage_in = v; return;
    case 0x1E94: S.xform_mode = v; return;
    case 0x1E9C: S.pload = v; S.pword = 0; return;
    case 0x1EA0: S.pstart = v; S.pdirty = true; return;
    case 0x1EA4: S.cload = v; S.cword = 0; return;
    case 0x17C8: /* CLEAR_REPORT_VALUE (1: el de píxeles que pasaron Z) */
        if (v == 1) {
            g_zpass_sw = 0;
            gpu_query_reset();
        }
        return;
    case 0x17CC: g_zpass_on = v & 1; return; /* SET_ZPASS_PIXEL_COUNT_ENABLE */
    case 0x17FC: /* SET_BEGIN_END */
        if (v) {
            S.prim = v;
            S.nin = 0;
            S.ninl = 0;
            g_nidx = 0;
            S.begun = true;
        } else if (S.begun) {
            if (S.ninl) {
                inline_vertices();
            }
            draw();
            S.begun = false;
            S.nin = 0;
            g_nidx = 0;
        }
        return;
    case 0x1800: /* ARRAY_ELEMENT16 */
        array_vertex(v & 0xFFFF);
        array_vertex(v >> 16);
        return;
    case 0x1808: array_vertex(v); return;
    case 0x1810: { /* DRAW_ARRAYS */
        uint32_t start = v & 0xFFFFFF, n = (v >> 24) + 1;
        for (uint32_t i = 0; i < n; i++) {
            array_vertex(start + i);
        }
        return;
    }
    case 0x1818: /* INLINE_ARRAY */
        if (S.ninl >= S.inl_cap) {
            if (S.inl_cap >= (1u << 22)) {
                return;
            }
            unsigned nc = S.inl_cap ? S.inl_cap * 2 : 4096;
            void *n = realloc(S.inl, nc * 4u);
            if (!n) {
                return;
            }
            S.inl = n;
            S.inl_cap = nc;
        }
        S.inl[S.ninl++] = v;
        return;
    default:
        break;
    }
    if (m >= 0x0260 && m < 0x0280) { S.a_icw[(m - 0x0260) / 4] = v; return; }
    if (m == 0x02B4) { g_vent[16] = v; return; } /* v0.20.56 */
    if (m >= 0x02C0 && m < 0x0300) {
        if (!(m & 0x20)) {
            g_vent[(m - 0x02C0) / 4 & 7] = v;
        } else {
            g_vent[8 + ((m - 0x02E0) / 4 & 7)] = v;
        }
        g_vent_hay = true;
        return;
    }
    if (m >= 0x0A60 && m < 0x0A80) { S.factor0[(m - 0x0A60) / 4] = v; return; }
    if (m >= 0x0A80 && m < 0x0AA0) { S.factor1[(m - 0x0A80) / 4] = v; return; }
    if (m >= 0x0AA0 && m < 0x0AC0) { S.a_ocw[(m - 0x0AA0) / 4] = v; return; }
    if (m >= 0x0AC0 && m < 0x0AE0) { S.c_icw[(m - 0x0AC0) / 4] = v; return; }
    if (m >= 0x1E40 && m < 0x1E60) { S.c_ocw[(m - 0x1E40) / 4] = v; return; }
    if (ff_method(&S.ff, m, v)) { g_ffp.toca = true; return; }
    if (m >= 0x0A20 && m < 0x0A30) { S.consts[59 * 4 + (m - 0x0A20) / 4] = f32(v), c_toca(59, 59), g_ffp.toca = true; return; }
    if (m >= 0x0AF0 && m < 0x0B00) { S.consts[58 * 4 + (m - 0x0AF0) / 4] = f32(v), c_toca(58, 58); return; }
    if (m >= 0x0B00 && m < 0x0B80) { /* SET_TRANSFORM_PROGRAM */
        if (S.pload < PROG_SLOTS) {
            S.pmem[S.pload * 4 + S.pword] = v;
            S.pdirty = true;
        }
        if (++S.pword == 4) {
            S.pword = 0;
            S.pload++;
        }
        return;
    }
    if (m >= 0x0B80 && m < 0x0C00) { /* SET_TRANSFORM_CONSTANT */
        if (S.cload < 192) {
            S.consts[S.cload * 4 + S.cword] = f32(v);
            c_toca(S.cload, S.cload);
        }
        if (++S.cword == 4) {
            S.cword = 0;
            S.cload++;
        }
        return;
    }
    if (m >= 0x1720 && m < 0x1760) { S.va_off[(m - 0x1720) / 4] = v; return; }
    if (m >= 0x1760 && m < 0x17A0) { S.va_fmt[(m - 0x1760) / 4] = v; return; }
    if (m >= 0x1B00 && m < 0x1C00) { /* texturas: 0x40 por etapa */
        unsigned s = (m - 0x1B00) / 0x40, r = (m - 0x1B00) & 0x3F;
        switch (r) {
        case 0x00: S.t_off[s] = v; break;
        case 0x04: S.t_fmt[s] = v; break;
        case 0x08: S.t_addr[s] = v; break;
        case 0x0C: S.t_ctl0[s] = v; break;
        case 0x10: S.t_ctl1[s] = v; break;
        case 0x14: S.t_filter[s] = v; break;
        case 0x1C: S.t_rect[s] = v; break;
        case 0x20: S.t_pal[s] = v; break;
        case 0x24: g_tborder[s] = v; break; /* v0.22.5 */
        case 0x28: case 0x2C: case 0x30: case 0x34: case 0x38: case 0x3C: g_bump[s][(r - 0x28) / 4] = v; break;
        default: break;
        }
        return;
    }
    /* vértices inmediatos: escribir el atributo 0 emite el vértice */
    if (m >= 0x1500 && m < 0x150C) { set_attr(0, (m - 0x1500) / 4, f32(v), m == 0x1508); return; }
    if (m >= 0x1518 && m < 0x1528) {
        if (m == 0x1518) {
            S.cur[0][3] = 1;
        }
        set_attr(0, (m - 0x1518) / 4, f32(v), m == 0x1524);
        return;
    }
    if (m >= 0x1880 && m < 0x1900) { /* DATA2F_M */
        unsigned a = (m - 0x1880) / 8, c = ((m - 0x1880) / 4) & 1;
        if (!c) {
            S.cur[a][2] = 0;
            S.cur[a][3] = 1;
        }
        set_attr(a, c, f32(v), c == 1);
        return;
    }
    if (m >= 0x1900 && m < 0x1940) { /* DATA2S */
        unsigned a = (m - 0x1900) / 4;
        S.cur[a][1] = (float)(int16_t)(v >> 16);
        S.cur[a][2] = 0;
        S.cur[a][3] = 1;
        set_attr(a, 0, (float)(int16_t)(v & 0xFFFF), true);
        return;
    }
    if (m >= 0x1940 && m < 0x1980) { /* DATA4UB */
        unsigned a = (m - 0x1940) / 4;
        S.cur[a][1] = ((v >> 8) & 255) / 255.0f;
        S.cur[a][2] = ((v >> 16) & 255) / 255.0f;
        S.cur[a][3] = (v >> 24) / 255.0f;
        set_attr(a, 0, (v & 255) / 255.0f, true);
        return;
    }
    if (m >= 0x1980 && m < 0x1A00) { /* DATA4S_M */
        unsigned a = (m - 0x1980) / 8, c = ((m - 0x1980) / 4) & 1;
        S.cur[a][c * 2] = (float)(int16_t)(v & 0xFFFF);
        set_attr(a, c * 2 + 1, (float)(int16_t)(v >> 16), c == 1);
        return;
    }
    if (m >= 0x1A00 && m < 0x1B00) { /* DATA4F_M */
        unsigned a = (m - 0x1A00) / 16, c = ((m - 0x1A00) / 4) & 3;
        set_attr(a, c, f32(v), c == 3);
        return;
    }
}
