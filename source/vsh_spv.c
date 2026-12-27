/*
 * XboxNX — v0.21.0: los vertex programs del NV2A a SPIR-V, mientras corre.
 *
 * El intérprete de xbox_vsh.vert (h2nx) tarda en la Switch 1,5 s en
 * compilarse y milisegundos por modelo; h2nx lo evita compilando los
 * programas en la PC desde el juego. Aquí se hace en la consola: cada
 * instrucción es una llamada a una función de shaders/xnx_vsh.vert, y el
 * driver las junta. Mismas reglas que vsh_glsl.c (el camino de OpenGL).
 */
#if defined(XBOXNX_VULKAN)
#include "vsh_spv.h"

#include <stdlib.h>
#include <string.h>

#include "vk/vsh_spv_tpl.h"

typedef struct Buf {
    uint32_t *w;
    size_t n, cap;
    bool bad;
} Buf;

typedef struct Gen {
    Buf cst, code;
    uint32_t id;
    uint32_t u[256];            /* las constantes uint 0..255 (0: sin hacer) */
    uint32_t zero, one, big;    /* vec4(0), vec4(1), vec4(1e30) */
    uint8_t rcp[13];            /* qué componentes de cada temporal (12: oPos) salen de un inverso (RCP) */
    uint16_t mask;              /* las entradas que usa */
    unsigned nconst;
    bool d0x;
} Gen;

static void w1(Buf *b, uint32_t v)
{
    if (b->n == b->cap) {
        size_t c = b->cap ? b->cap * 2 : 1024;
        uint32_t *p = realloc(b->w, c * 4);
        if (!p) {
            b->bad = true;
            return;
        }
        b->w = p;
        b->cap = c;
    }
    b->w[b->n++] = v;
}

static void op(Buf *b, unsigned code, unsigned n, const uint32_t *a)
{
    w1(b, (n + 1) << 16 | code);
    for (unsigned i = 0; i < n; i++) {
        w1(b, a[i]);
    }
}
#define OP(b, code, ...) op(b, code, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]){__VA_ARGS__})

enum { OpConstant = 43, OpConstantComposite = 44, OpFunctionCall = 57, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
       OpVectorShuffle = 79, OpFNegate = 127, OpFAdd = 129 };

static uint32_t cu(Gen *g, unsigned v)
{
    if (!g->u[v]) {
        g->u[v] = g->id++;
        OP(&g->cst, OpConstant, T_UINT, g->u[v], v);
    }
    return g->u[v];
}

static uint32_t splat(Gen *g, uint32_t *slot, uint32_t bits)
{
    if (!*slot) {
        uint32_t s = g->id++;
        *slot = g->id++;
        OP(&g->cst, OpConstant, T_FLOAT, s, bits);
        OP(&g->cst, OpConstantComposite, T_V4, *slot, s, s, s, s);
    }
    return *slot;
}

static uint32_t reg_ptr(Gen *g, uint32_t arr, unsigned i)
{
    uint32_t c = cu(g, i), p = g->id++;
    OP(&g->code, OpAccessChain, T_PTR, p, arr, c);
    return p;
}

static uint32_t src(Gen *g, const Nv2aVshInput *in)
{
    uint32_t v = g->id++;
    switch (in->type) {
    case NV2ART_TEMPORARY:
        if (in->index > 12) {
            v = splat(g, &g->zero, 0);
        } else {
            uint32_t p = in->index == 12 ? reg_ptr(g, V_O, 0) : reg_ptr(g, V_R, in->index);
            OP(&g->code, OpLoad, T_V4, v, p);
        }
        break;
    case NV2ART_INPUT: {
        /* el lugar en los vértices empaquetados: mask ya está completa (dos pasadas) */
        if (in->index >= 16) {
            return 0;
        }
        uint32_t k = cu(g, (unsigned)__builtin_popcount(g->mask & ((1u << in->index) - 1u)));
        g->mask |= (uint16_t)(1u << in->index);
        OP(&g->code, OpFunctionCall, T_V4, v, F_IN, k);
        break;
    }
    case NV2ART_CONTEXT:
        if (in->is_relative) {
            uint32_t k = g->id++;
            OP(&g->cst, OpConstant, T_INT, k, in->index);
            OP(&g->code, OpFunctionCall, T_V4, v, F_CREL, k);
            g->nconst = 192;
        } else if (in->index < 192) {
            uint32_t k = cu(g, in->index);
            OP(&g->code, OpFunctionCall, T_V4, v, F_C, k);
            if (in->index + 1 > g->nconst) {
                g->nconst = in->index + 1;
            }
        } else {
            v = splat(g, &g->zero, 0);
        }
        break;
    default:
        return 0;
    }
    const uint8_t *s = in->swizzle;
    if (s[0] != 0 || s[1] != 1 || s[2] != 2 || s[3] != 3) {
        uint32_t t = g->id++;
        OP(&g->code, OpVectorShuffle, T_V4, t, v, v, s[0] & 3u, s[1] & 3u, s[2] & 3u, s[3] & 3u);
        v = t;
    }
    if (in->is_negated) {
        uint32_t t = g->id++;
        OP(&g->code, OpFNegate, T_V4, t, v);
        v = t;
    }
    return v;
}

/* la función de cada operación y cuántos operandos toma */
static const struct {
    uint32_t fn;
    unsigned n;
} k_op[] = {
    [NV2AOP_MOV] = {0, 1},     [NV2AOP_MUL] = {F_MUL, 2}, [NV2AOP_ADD] = {F_ADD, 2}, [NV2AOP_MAD] = {F_MAD, 3},
    [NV2AOP_DP3] = {F_DP3, 2}, [NV2AOP_DPH] = {F_DPH, 2}, [NV2AOP_DP4] = {F_DP4, 2}, [NV2AOP_DST] = {F_DST, 2},
    [NV2AOP_MIN] = {F_MIN, 2}, [NV2AOP_MAX] = {F_MAX, 2}, [NV2AOP_SLT] = {F_SLT, 2}, [NV2AOP_SGE] = {F_SGE, 2},
    [NV2AOP_ARL] = {F_ARL, 1}, [NV2AOP_RCP] = {F_RCP, 1}, [NV2AOP_RCC] = {F_RCC, 1}, [NV2AOP_RSQ] = {F_RSQ, 1},
    [NV2AOP_EXP] = {F_EXP, 1}, [NV2AOP_LOG] = {F_LOG, 1}, [NV2AOP_LIT] = {F_LIT, 1},
};

static bool srcs(Gen *g, const Nv2aVshOperation *o, uint32_t v[3])
{
    if ((unsigned)o->opcode >= sizeof(k_op) / sizeof(k_op[0]) || !k_op[o->opcode].n) {
        return false;
    }
    for (unsigned k = 0; k < k_op[o->opcode].n; k++) {
        if (o->inputs[k].type == NV2ART_NONE || !(v[k] = src(g, &o->inputs[k]))) {
            return false;
        }
    }
    return true;
}

static uint32_t eval(Gen *g, const Nv2aVshOperation *o, const uint32_t v[3])
{
    uint32_t fn = k_op[o->opcode].fn, r;
    if (!fn) {
        return v[0];
    }
    r = g->id++;
    uint32_t a[6] = {T_V4, r, fn, v[0], v[1], v[2]};
    op(&g->code, OpFunctionCall, 3 + k_op[o->opcode].n, a);
    return r;
}

/* ptr.m = r.m (sw: de qué componente de r sale cada una) */
static void store(Gen *g, uint32_t ptr, uint32_t r, unsigned m, const uint8_t sw[4])
{
    static const uint8_t bit[4] = {NV2AWM_X, NV2AWM_Y, NV2AWM_Z, NV2AWM_W};
    uint32_t c[4], old = r, t;
    for (int i = 0; i < 4; i++) {
        c[i] = (m & bit[i]) ? 4u + sw[i] : (uint32_t)i;
    }
    if (m != 15) {
        old = g->id++;
        OP(&g->code, OpLoad, T_V4, old, ptr);
    }
    t = g->id++;
    OP(&g->code, OpVectorShuffle, T_V4, t, old, r, c[0], c[1], c[2], c[3]);
    OP(&g->code, OpStore, ptr, t);
}

/* v0.20.37: oPos.w = 1/rhw con rhw = 0 (vértices ya en pantalla, los menús de
 * Mortal Kombat: Shaolin Monks) es infinito; la gráfica del Xbox los pinta
 * como si fuera 1. Se hace aquí y no en main() para que los demás programas
 * queden iguales y sirvan los pipelines ya guardados.
 *   a = max(r, -r); r = r acotada·(a < 1e30) + (a >= 1e30)                  */
static uint32_t w_finita(Gen *g, uint32_t r)
{
    uint32_t big = splat(g, &g->big, 0x7149F2CAu), id[8];
    for (int i = 0; i < 8; i++) {
        id[i] = g->id++;
    }
    OP(&g->code, OpFNegate, T_V4, id[0], r);
    OP(&g->code, OpFNegate, T_V4, id[1], big);
    OP(&g->code, OpFunctionCall, T_V4, id[2], F_MAX, r, id[0]);
    OP(&g->code, OpFunctionCall, T_V4, id[3], F_SLT, id[2], big);
    OP(&g->code, OpFunctionCall, T_V4, id[4], F_SGE, id[2], big);
    OP(&g->code, OpFunctionCall, T_V4, id[5], F_MIN, r, big);         /* inf·0 no es un número */
    OP(&g->code, OpFunctionCall, T_V4, id[6], F_MAX, id[5], id[1]);
    OP(&g->code, OpFunctionCall, T_V4, id[7], F_MAD, id[6], id[3], id[4]);
    return id[7];
}

/* v0.20.47: oPos.w = 0 puesto a propósito (los menús y los videos de Black: "mov
 * oPos.w, c191.w" con un 0 ahí). Los vértices ya están en pantalla, y la gráfica
 * del Xbox los pinta como si fuera 1. r + (r == 0). Solo cuando w sale directo de
 * una entrada o una constante: en los demás no hace falta, y quedan iguales. */
#define DIRECTA 16u
static uint32_t w_no_cero(Gen *g, uint32_t r)
{
    uint32_t cero = splat(g, &g->zero, 0), id[5];
    for (int i = 0; i < 5; i++) {
        id[i] = g->id++;
    }
    OP(&g->code, OpFNegate, T_V4, id[0], r);
    OP(&g->code, OpFunctionCall, T_V4, id[1], F_MAX, r, id[0]);
    OP(&g->code, OpFunctionCall, T_V4, id[2], F_SGE, cero, id[1]); /* 0 >= |r|, también con r = -0 */
    OP(&g->code, OpFAdd, T_V4, id[3], r, id[2]);
    OP(&g->code, OpVectorShuffle, T_V4, id[4], r, id[3], 0, 1, 2, 7); /* solo w: un 0 en x, y o z es un 0 */
    return id[4];
}

static bool directa(const Nv2aVshOperation *o)
{
    switch (o->opcode) {
    case NV2AOP_MOV: case NV2AOP_MUL: case NV2AOP_ADD: case NV2AOP_MAD: case NV2AOP_MIN: case NV2AOP_MAX: break;
    default: return false;
    }
    for (unsigned k = 0; k < k_op[o->opcode].n; k++) {
        if (o->inputs[k].type != NV2ART_INPUT && o->inputs[k].type != NV2ART_CONTEXT) {
            return false;
        }
    }
    return true;
}

/* qué componentes del resultado salen de un inverso: RCP, y lo que se copia,
 * multiplica o suma componente a componente (el programa de D3D para vértices
 * ya en pantalla hace r1.w = 1/v0.w; r2 = r1·escala; oPos = r2 + corrimiento) */
static unsigned inversos(const Gen *g, const Nv2aVshOperation *o)
{
    switch (o->opcode) {
    case NV2AOP_RCP: return 15;
    case NV2AOP_MOV: case NV2AOP_MUL: case NV2AOP_ADD: case NV2AOP_MAD: case NV2AOP_MIN: case NV2AOP_MAX: break;
    default: return 0;
    }
    unsigned m = 0;
    for (unsigned k = 0; k < k_op[o->opcode].n; k++) {
        const Nv2aVshInput *in = &o->inputs[k];
        for (int c = 0; c < 4 && in->type == NV2ART_TEMPORARY && in->index < 13; c++) {
            m |= (unsigned)(g->rcp[in->index] >> (in->swizzle[c] & 3) & 1) << c;
        }
    }
    return m;
}

static bool writes(Gen *g, const Nv2aVshOperation *o, uint32_t r, unsigned inv)
{
    static const uint8_t bit[4] = {NV2AWM_X, NV2AWM_Y, NV2AWM_Z, NV2AWM_W};
    static const uint8_t id[4] = {0, 1, 2, 3};
    for (int k = 0; k < 2; k++) {
        const Nv2aVshOutput *w = &o->outputs[k];
        unsigned m = (unsigned)w->writemask;
        uint32_t p;
        switch (w->type) {
        case NV2ART_NONE: continue;
        case NV2ART_OUTPUT:
            if (w->index >= 13) {
                continue;
            }
            if ((inv & 8) && w->index == 0 && (m & NV2AWM_W)) {
                r = w_finita(g, r);
            } else if ((inv & DIRECTA) && w->index == 0 && (m & NV2AWM_W)) {
                r = w_no_cero(g, r);
            }
            p = reg_ptr(g, V_O, w->index);
            break;
        case NV2ART_TEMPORARY:
            if (w->index >= 12) {
                continue;
            }
            p = reg_ptr(g, V_R, w->index);
            break;
        case NV2ART_ADDRESS: p = V_A0; break;
        default: return false; /* c[]: lo hace la CPU */
        }
        if (m) {
            store(g, p, r, m, id);
        }
        if (w->type == NV2ART_TEMPORARY || (w->type == NV2ART_OUTPUT && !w->index)) {
            uint8_t *t = &g->rcp[w->type == NV2ART_OUTPUT ? 12 : w->index];
            for (int c = 0; c < 4; c++) {
                if (m & bit[c]) {
                    *t = (uint8_t)((*t & ~(1u << c)) | (inv & 1u << c));
                }
            }
        }
        if (w->type == NV2ART_OUTPUT && w->index == 3 && (m & NV2AWM_X)) {
            g->d0x = true;
        }
        if (w->type == NV2ART_OUTPUT && w->index == 5 && m && !(m & NV2AWM_X)) {
            /* oFog toma la primera componente escrita */
            uint8_t c = (m & NV2AWM_Y) ? 1 : (m & NV2AWM_Z) ? 2 : 3;
            store(g, p, r, NV2AWM_X, (uint8_t[4]){c, c, c, c});
        }
    }
    return true;
}

static bool body(Gen *g, const Nv2aVshProgram *p)
{
    for (unsigned si = 0; si < 256; si++) {
        const Nv2aVshStep *st = &p->steps[si];
        uint32_t m[3] = {0}, i[3] = {0};
        /* las entradas de los dos, antes de escribir nada */
        if (st->mac.opcode && !srcs(g, &st->mac, m)) {
            return false;
        }
        if (st->ilu.opcode && !srcs(g, &st->ilu, i)) {
            return false;
        }
        unsigned vm = inversos(g, &st->mac) | (directa(&st->mac) ? DIRECTA : 0), vi = inversos(g, &st->ilu) | (directa(&st->ilu) ? DIRECTA : 0);
        if (st->mac.opcode && !writes(g, &st->mac, eval(g, &st->mac, m), vm)) {
            return false;
        }
        if (st->ilu.opcode && !writes(g, &st->ilu, eval(g, &st->ilu, i), vi)) {
            return false;
        }
        if (st->is_final) {
            if (!g->d0x) { /* sin oD0: blanco */
                OP(&g->code, OpStore, reg_ptr(g, V_O, 3), splat(g, &g->one, 0x3F800000u));
            }
            return true;
        }
    }
    return false;
}

uint32_t *vsh_spv(const Nv2aVshProgram *p, size_t *len, uint16_t *in_mask, unsigned *consts)
{
    if (!p || !p->steps) {
        return NULL;
    }
    Gen g;
    uint32_t *out = NULL;
    uint16_t mask = 0;
    for (int pass = 0; pass < 2; pass++) { /* la primera, para saber qué entradas usa */
        memset(&g, 0, sizeof(g));
        g.id = k_tpl_head[3];
        g.mask = mask;
        g.nconst = 1;
        bool ok = body(&g, p) && !g.cst.bad && !g.code.bad;
        mask = g.mask;
        if (ok && pass) {
            const size_t a = sizeof(k_tpl_head), b = sizeof(k_tpl_fn), c = sizeof(k_tpl_tail);
            /* k_tpl_head trae la cabecera y los tipos; k_tpl_fn, hasta prog() */
            *len = a + g.cst.n * 4 + b + g.code.n * 4 + c;
            out = malloc(*len);
            if (out) {
                uint8_t *q = (uint8_t *)out;
                memcpy(q, k_tpl_head, a), q += a;
                memcpy(q, g.cst.w ? g.cst.w : k_tpl_head, g.cst.n * 4), q += g.cst.n * 4;
                memcpy(q, k_tpl_fn, b), q += b;
                memcpy(q, g.code.w, g.code.n * 4), q += g.code.n * 4;
                memcpy(q, k_tpl_tail, c);
                out[3] = g.id;
                *in_mask = mask;
                *consts = g.nconst;
            }
        }
        free(g.cst.w);
        free(g.code.w);
        if (!ok) {
            return NULL;
        }
    }
    return out;
}
#endif
