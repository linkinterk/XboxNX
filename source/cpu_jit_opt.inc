/*
 * XboxNX — v0.22.14: limpiador del código ARM64 de cada instrucción del x86
 * (incluido en cpu_jit.inc). Los emisores pasan por registros de paso
 * (w9..w15, w0, w1) y dejan copias de más: mov w9, w2; lsl w11, w9, #2;
 * mov w2, w11. Aquí quedan en lsl w2, w2, #2.
 *
 * Trabaja sobre el trozo recto de una instrucción: si tiene saltos internos
 * ya puestos, llamadas o algo que no conoce, no lo toca. Los registros de
 * paso no valen nada al terminar la instrucción (salvo los de live_out).
 */
#define OP_MAX 72
typedef struct {
    uint32_t w;
    int8_t rd;       /* registro que escribe (-1: ninguno) */
    int8_t us[4];    /* los que lee: su campo (bit) o -1 */
    uint8_t x64;     /* bit k: us[k] se lee entero (64 bits) */
    bool rmw;        /* también lee rd */
    bool wide;       /* escribe 64 bits */
    bool flags, mem, br, dead;
    uint8_t mov;     /* 1: mov w; 2: mov x */
    /* los de coma flotante y NEON, igual */
    int8_t vd;       /* -1: ninguno */
    int8_t vs[3];    /* el campo (bit) de los que lee, o -1 */
    uint8_t vw[3];   /* cuántos bytes lee de cada uno */
    bool vrmw, vany; /* también lee vd; no se sabe qué hace con los v */
    uint8_t vmov;    /* 4, 8, 16: copia de esos bytes (el resto a cero) */
} AOp;

static bool op_scratch(int r) { return r == 0 || r == 1 || (r >= 9 && r <= 15); }

static bool op_dec(uint32_t w, AOp *o)
{
    memset(o, 0, sizeof(*o));
    o->w = w;
    o->rd = -1;
    o->us[0] = o->us[1] = o->us[2] = o->us[3] = -1;
    o->vd = o->vs[0] = o->vs[1] = o->vs[2] = -1;
    bool sf = w >> 31;
    if ((w & 0x7FE0FFE0u) == 0x2A0003E0u) { /* mov */
        o->rd = w & 31;
        o->us[0] = 16;
        o->mov = sf ? 2 : 1;
        o->wide = sf;
        o->x64 = sf;
        return true;
    }
    if ((w & 0x1F000000u) == 0x0A000000u || (w & 0x1F000000u) == 0x0B000000u) { /* lógicas, add, sub (también uxtw) */
        o->rd = w & 31;
        o->us[0] = 5;
        o->us[1] = 16;
        o->wide = sf;
        o->x64 = sf ? 3 : 0;
        o->flags = (w & 0x1F000000u) == 0x0B000000u ? w >> 29 & 1 : (w >> 29 & 3) == 3;
        return true;
    }
    if ((w & 0x1F000000u) == 0x11000000u || (w & 0x1F800000u) == 0x12000000u) { /* add, sub, lógicas con inmediato */
        o->flags = (w & 0x1F000000u) == 0x11000000u ? w >> 29 & 1 : (w >> 29 & 3) == 3;
        o->rd = w & 31;
        o->us[0] = 5;
        o->wide = sf;
        o->x64 = sf;
        return (w & 31) != 31 || o->flags;
    }
    if ((w & 0x1F800000u) == 0x12800000u) { /* movn, movz, movk */
        o->rd = w & 31;
        o->wide = sf;
        o->rmw = (w >> 29 & 3) == 3;
        return true;
    }
    if ((w & 0x1F800000u) == 0x13000000u) { /* sbfm, bfm, ubfm */
        o->rd = w & 31;
        o->us[0] = 5;
        o->wide = sf;
        o->x64 = sf;
        o->rmw = (w >> 29 & 3) == 1;
        return true;
    }
    if ((w & 0x1FE00000u) == 0x1A800000u || (w & 0x5FE00000u) == 0x1AC00000u || (w & 0x1FA00000u) == 0x13800000u) {
        o->rd = w & 31; /* csel..., lslv, div, extr */
        o->us[0] = 5;
        o->us[1] = 16;
        o->wide = sf;
        o->x64 = sf ? 3 : 0;
        return true;
    }
    if ((w & 0x5FE00000u) == 0x5AC00000u) { /* clz, rbit */
        o->rd = w & 31;
        o->us[0] = 5;
        o->wide = sf;
        o->x64 = sf;
        return true;
    }
    if ((w & 0x1F000000u) == 0x1B000000u) { /* madd, msub, smull... */
        o->rd = w & 31;
        o->us[0] = 5;
        o->us[1] = 16;
        o->us[2] = 10;
        o->wide = sf;
        o->x64 = sf ? 7 : 0;
        return true;
    }
    bool ui = (w & 0x3B000000u) == 0x39000000u, un = (w & 0x3B200C00u) == 0x38000000u,
         rg = (w & 0x3B200C00u) == 0x38200800u;
    if (ui || un || rg) { /* cargas y guardados */
        bool v = w >> 26 & 1;
        unsigned opc = w >> 22 & 3;
        bool load = v ? opc & 1 : opc != 0;
        o->mem = true;
        o->us[0] = 5;
        o->x64 = 1;
        if (rg) {
            o->us[1] = 16;
            o->x64 |= (w >> 13 & 7) == 2 ? 0 : 2; /* uxtw: solo 32 */
        }
        if (v) {
            if (load) {
                o->vd = w & 31;
            } else {
                o->vs[0] = 0;
                o->vw[0] = (uint8_t)(1u << ((w >> 30) + (opc >> 1) * 4u));
            }
        } else {
            if (load) {
                o->rd = w & 31;
                o->wide = (w >> 30) == 3 || opc == 2;
            } else {
                o->us[2] = 0;
                o->x64 |= (w >> 30) == 3 ? 4 : 0;
            }
        }
        return true;
    }
    if ((w & 0xFF000010u) == 0x54000000u) { /* b.cond */
        o->br = true;
        return !(w >> 5 & 0x7FFFFu);
    }
    if ((w & 0x7E000000u) == 0x34000000u) { /* cbz, cbnz */
        o->br = true;
        o->us[0] = 0;
        o->x64 = sf;
        return !(w >> 5 & 0x7FFFFu);
    }
    if ((w & 0x7E000000u) == 0x36000000u) { /* tbz, tbnz */
        o->br = true;
        o->us[0] = 0;
        o->x64 = sf;
        return !(w >> 5 & 0x3FFFu);
    }
    if ((w & 0x0E000000u) == 0x0E000000u) { /* coma flotante y NEON: solo registros v... */
        if ((w & 0x5F20FC00u) == 0x1E200000u) { /* ...o entre los dos */
            unsigned op = w >> 16 & 7;
            if (op == 2 || op == 3 || op == 7) {
                o->us[0] = 5;
                o->x64 = sf;
                o->vd = w & 31;
                o->vany = (w >> 22 & 3) > 1;
            } else {
                o->rd = w & 31;
                o->wide = sf;
                o->vs[0] = 5;
                o->vw[0] = (w >> 22 & 1) ? 8 : 4;
                o->vany = (w >> 22 & 3) > 1;
            }
            return true;
        }
        if ((w & 0x5F200000u) == 0x1E000000u) {
            return false; /* punto fijo */
        }
        uint8_t fw = (w >> 22 & 1) ? 8 : 4; /* escalar: s o d */
        if ((w & 0xFFA07C00u) == 0x1E204000u) { /* de una fuente: fmov fabs fneg fsqrt fcvt frint */
            unsigned op = w >> 15 & 0x3F;
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vw[0] = fw;
            o->vmov = op == 0 ? fw : 0;
            return true;
        }
        if ((w & 0xFFA00C00u) == 0x1E200800u || (w & 0xFFA00C00u) == 0x1E200C00u) { /* de dos; fcsel */
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vs[1] = 16;
            o->vw[0] = o->vw[1] = fw;
            return true;
        }
        if ((w & 0xFFA0FC07u) == 0x1E202000u) { /* fcmp */
            o->flags = true;
            o->vs[0] = 5;
            o->vs[1] = (w >> 3 & 1) ? -1 : 16;
            o->vw[0] = o->vw[1] = fw;
            return true;
        }
        if ((w & 0xFFA01FE0u) == 0x1E201000u) { /* fmov con inmediato */
            o->vd = w & 31;
            return true;
        }
        if ((w & 0xFFE0FC00u) == 0x4EA01C00u && (w >> 16 & 31) == (w >> 5 & 31)) { /* mov v.16b */
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vs[1] = 16;
            o->vw[0] = o->vw[1] = 16;
            o->vmov = 16;
            return true;
        }
        if ((w & 0x9F200400u) == 0x0E200400u) { /* de tres iguales */
            unsigned op = w >> 11 & 31;
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vs[1] = 16;
            o->vw[0] = o->vw[1] = 16;
            o->vrmw = (op == 3 && (w >> 29 & 1)) || op == 0x0F || op == 0x12 || op == 0x19;
            return true;
        }
        if ((w & 0xBF208C00u) == 0x0E000800u || (w & 0xBF208400u) == 0x2E000000u) { /* zip uzp trn; ext */
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vs[1] = 16;
            o->vw[0] = o->vw[1] = 16;
            return true;
        }
        if ((w & 0xFFE08400u) == 0x6E000400u) { /* ins v.x[i], v.x[j] */
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vw[0] = 16;
            o->vrmw = true;
            return true;
        }
        if ((w & 0xBFE0FC00u) == 0x0E000400u || (w & 0xFFE0FC00u) == 0x5E000400u) { /* dup v, v.x[i]; mov s/d, v.x[i] */
            o->vd = w & 31;
            o->vs[0] = 5;
            o->vw[0] = 16;
            return true;
        }
        if ((w & 0x9FE08400u) == 0x0E000400u) {
            return false; /* dup, umov con registros generales */
        }
        o->vany = true;
        o->flags = (w & 0xFF200C00u) == 0x1E200400u || (w & 0xFF20FC00u) == 0x1E202000u;
        return true;
    }
    return false;
}

static int op_use(const AOp *o, int k) { return o->us[k] < 0 ? -1 : (int)(o->w >> o->us[k] & 31u); }
static bool op_reads(const AOp *o, int r)
{
    for (int k = 0; k < 4; k++) {
        if (op_use(o, k) == r) {
            return true;
        }
    }
    return o->rmw && o->rd == r;
}
static void op_ren(AOp *o, int k, int r) { o->w = (o->w & ~(31u << o->us[k])) | (uint32_t)r << o->us[k]; }

/* Tras o[i] (una copia de from a to que siguen iguales): quien lee a, que lea
 * b. wide: b tiene los 64 bits de a. */
static bool op_subst(AOp *o, unsigned n, unsigned i, int a, int b, bool wide)
{
    bool any = false;
    for (unsigned j = i + 1; j < n; j++) {
        if (o[j].dead) {
            continue;
        }
        for (int k = 0; k < 3; k++) {
            if (op_use(&o[j], k) == a) {
                if ((o[j].x64 >> k & 1) && !wide) {
                    return any;
                }
                op_ren(&o[j], k, b);
                any = true;
            }
        }
        if (o[j].rd == a || o[j].rd == b) {
            break;
        }
    }
    return any;
}

/* ¿Alguien lee r después de o[i] (antes de que se pise)? */
static bool op_live(const AOp *o, unsigned n, unsigned i, int r, uint32_t live_out)
{
    for (unsigned j = i + 1; j < n; j++) {
        if (o[j].dead) {
            continue;
        }
        if (op_reads(&o[j], r)) {
            return true;
        }
        if (o[j].rd == r) {
            return false;
        }
    }
    return !op_scratch(r) || (live_out >> r & 1);
}

/* ---- lo mismo para los v (v0..v7 son de paso; v8..v23, los st y los xmm) ---- */
static int op_vuse(const AOp *o, int k) { return o->vs[k] < 0 ? -1 : (int)(o->w >> o->vs[k] & 31u); }
static bool op_vreads(const AOp *o, int r)
{
    return o->vany || op_vuse(o, 0) == r || op_vuse(o, 1) == r || op_vuse(o, 2) == r || (o->vrmw && o->vd == r);
}
static bool op_vlive(const AOp *o, unsigned n, unsigned i, int r)
{
    for (unsigned j = i + 1; j < n; j++) {
        if (o[j].dead) {
            continue;
        }
        if (op_vreads(&o[j], r)) {
            return true;
        }
        if (o[j].vd == r) {
            return false;
        }
    }
    return r > 7;
}

/* o[i] es una copia vmov: quien lee la copia, que lea el original; y si el
 * original es de paso, su cuenta deja el resultado directo en el destino. */
static bool op_vcopy(AOp *o, unsigned n, unsigned i)
{
    AOp *a = &o[i];
    int d = a->vd, m = op_vuse(a, 0);
    bool c = false;
    if (d == m) {
        if (a->vmov == 16) {
            a->dead = true;
            return true;
        }
        return false;
    }
    for (unsigned j = i + 1; j < n && d <= 7; j++) {
        AOp *q = &o[j];
        if (q->dead) {
            continue;
        }
        if (q->vany || (q->vrmw && q->vd == d)) {
            break;
        }
        bool stop = false;
        for (int k = 0; k < 2; k++) {
            if (op_vuse(q, k) == d) {
                if (q->vw[k] > a->vmov) {
                    stop = true; /* leería lo de arriba, que en la copia es cero */
                    break;
                }
                q->w = (q->w & ~(31u << q->vs[k])) | (uint32_t)m << q->vs[k];
                c = true;
            }
        }
        if (stop || q->vd == d || q->vd == m) {
            break;
        }
    }
    if (d <= 7 && !op_vlive(o, n, i, d)) {
        a->dead = true;
        return true;
    }
    if (m <= 7 && !op_vlive(o, n, i, m)) {
        for (unsigned j = i; j-- > 0;) {
            AOp *q = &o[j];
            if (q->dead) {
                continue;
            }
            if (q->vd == m) {
                /* escalares: las dos dejan cero arriba; v.16b: cualquiera */
                bool sc = (q->w & 0xFF000000u) == 0x1E000000u || (q->mem && !(q->w >> 23 & 1) && (q->w >> 30) >= 2);
                if (!q->vrmw && !q->vany && (a->vmov == 16 || (sc && (q->mem ? 1u << (q->w >> 30) : 4u) <= a->vmov))) {
                    q->w = (q->w & ~31u) | (uint32_t)d;
                    q->vd = (int8_t)d;
                    a->dead = true;
                    c = true;
                }
                break;
            }
            if (q->br || q->vany || q->vd == d || op_vreads(q, d) || op_vreads(q, m)) {
                break;
            }
        }
    }
    return c;
}

/* Limpia [seg, *end); map (OP_MAX + 1): dónde quedó cada una. false: igual. */
static bool op_clean(uint32_t *seg, uint32_t **end, uint32_t live_out, uint8_t *map)
{
    unsigned n = (unsigned)(*end - seg);
    if (n < 2 || n > OP_MAX) {
        return false;
    }
    AOp o[OP_MAX];
    for (unsigned i = 0; i < n; i++) {
        if (!op_dec(seg[i], &o[i])) {
            return false;
        }
    }
    bool ch = false;
    for (int round = 0; round < 3; round++) {
        bool c1 = false;
        for (unsigned i = 0; i < n; i++) {
            AOp *a = &o[i];
            if (a->dead) {
                continue;
            }
            if (a->mov) {
                int d = a->rd, m = op_use(a, 0);
                if (d == m || d == 31) {
                    if (a->mov == 1 && op_scratch(m) && d == m) {
                        continue; /* mov w, w: recorta a 32 bits */
                    }
                    a->dead = true;
                    c1 = true;
                    continue;
                }
                bool wide = a->mov == 2 || !op_scratch(m); /* los del x86 van siempre con ceros arriba */
                if (op_scratch(d) && m != 31) {
                    c1 |= op_subst(o, n, i, d, m, wide);
                } else if (op_scratch(m) && a->mov == 1) {
                    c1 |= op_subst(o, n, i, m, d, false);
                }
                /* el resultado, directo al destino */
                if (a->mov == 1 && op_scratch(m) && !op_live(o, n, i, m, live_out)) {
                    for (unsigned j = i; j-- > 0;) {
                        AOp *q = &o[j];
                        if (q->dead) {
                            continue;
                        }
                        if (q->rd == m) {
                            if (!q->rmw && !q->wide) {
                                q->w = (q->w & ~31u) | (uint32_t)d;
                                q->rd = (int8_t)d;
                                /* v0.20.73: los que lo leían en medio, también (push: sub w6, w6, #4;
                                 * str w2, [x27, w6, uxtw], sin pasar por w9) */
                                for (unsigned t = j + 1; t < i; t++) {
                                    for (int u = 0; u < 4 && !o[t].dead; u++) {
                                        if (o[t].us[u] >= 0 && op_use(&o[t], u) == m) {
                                            o[t].w = (o[t].w & ~(31u << o[t].us[u])) | (uint32_t)d << o[t].us[u];
                                        }
                                    }
                                }
                                a->dead = true;
                                c1 = true;
                            }
                            break;
                        }
                        if (q->br || q->rd == d || op_reads(q, d)) {
                            break;
                        }
                    }
                    if (a->dead) {
                        continue;
                    }
                }
            }
            if (a->vmov) {
                c1 |= op_vcopy(o, n, i);
                if (a->dead) {
                    continue;
                }
            }
            /* mov w11, #0 / mov w11, w9; ldr [x10, x11]: ldr [x10] / [x10, w9, uxtw] */
            if (a->mem && (a->w & 0x3B20FC00u) == 0x38206800u) {
                int rm = op_use(a, 1);
                for (unsigned j = i; j-- > 0;) {
                    const AOp *q = &o[j];
                    if (q->dead || q->rd != rm) {
                        continue;
                    }
                    if ((q->w & 0xFFFFFFE0u) == 0x52800000u) {
                        a->w = (a->w & 0xC4C0001Fu) | 0x39000000u | (a->w & 0x3E0u);
                        a->us[1] = -1;
                        a->x64 &= (uint8_t)~2u;
                        c1 = true;
                    } else if (q->mov == 1) {
                        a->w = (a->w & ~(7u << 13)) | 2u << 13;
                        a->x64 &= (uint8_t)~2u;
                        c1 = true;
                    }
                    break;
                }
            }
            /* add x13, xn, #k; ldr [x13, #m]: ldr [xn, #k + m] */
            if ((a->w & 0xFFC00000u) == 0x91000000u && op_scratch(a->rd) && op_use(a, 0) != a->rd) {
                uint32_t k = a->w >> 10 & 0xFFFu;
                int rn = op_use(a, 0);
                for (unsigned j = i + 1; j < n; j++) {
                    AOp *q = &o[j];
                    if (q->dead) {
                        continue;
                    }
                    if ((q->w & 0x3B000000u) == 0x39000000u && op_use(q, 0) == a->rd && op_use(q, 2) != a->rd) {
                        unsigned lg = q->w >> 30 | ((q->w >> 26 & 1u) ? (q->w >> 23 & 1u) << 2 : 0);
                        uint32_t t = k + ((q->w >> 10 & 0xFFFu) << lg);
                        if (!(t & ((1u << lg) - 1)) && t >> lg < 4096) {
                            q->w = (q->w & ~(0xFFFu << 10 | 31u << 5)) | (t >> lg) << 10 | (uint32_t)rn << 5;
                            c1 = true;
                        }
                    }
                    if (q->rd == a->rd || q->rd == rn) {
                        break;
                    }
                }
            }
            /* v0.20.73: add x13, x27, w9, uxtw; ldr w2, [x13]: ldr w2, [x27, w9, uxtw] (si no lo usa nadie más) */
            if ((a->w & 0xFFE0FC00u) == 0x8B204000u && op_scratch(a->rd)) {
                int rn = op_use(a, 0), rm = op_use(a, 1);
                for (unsigned j = i + 1; j < n; j++) {
                    AOp *q = &o[j];
                    if (q->dead) {
                        continue;
                    }
                    if (op_reads(q, a->rd)) {
                        if ((q->w & 0x3B3FFC00u) == 0x39000000u && op_use(q, 0) == a->rd && op_use(q, 2) != a->rd && op_use(q, 1) < 0 &&
                            (q->rd == a->rd || !op_live(o, n, j, a->rd, live_out))) {
                            q->w = (q->w & 0xC4C0001Fu) | 0x38204800u | (uint32_t)rm << 16 | (uint32_t)rn << 5;
                            q->us[1] = 16;
                            a->dead = true;
                            c1 = true;
                        }
                        break;
                    }
                    if (q->rd == rn || q->rd == rm || q->rd == a->rd) {
                        break;
                    }
                }
                if (a->dead) {
                    continue;
                }
            }
            /* v0.20.73: uxtb w9, w5; tst w9, #0x40: tst w5, #0x40. Y strb w9: strb w5 */
            if (((a->w & 0xFFFFFC00u) == 0x53001C00u || (a->w & 0xFFFFFC00u) == 0x53003C00u) && op_scratch(a->rd)) {
                const uint32_t tope = (a->w >> 10 & 0x3Fu) == 15 ? 0xFFFFu : 0xFFu;
                int rn = op_use(a, 0);
                for (unsigned j = i + 1; j < n && rn != a->rd; j++) {
                    AOp *q = &o[j];
                    if (q->dead) {
                        continue;
                    }
                    if ((q->w & 0x7FC0801Fu) == 0x7200001Fu && !(q->w >> 31) && op_use(q, 0) == a->rd) {
                        unsigned r = q->w >> 16 & 31u, un = (q->w >> 10 & 31u) + 1;
                        uint32_t v = un == 32 ? ~0u : (1u << un) - 1;
                        v = r ? v >> r | v << (32 - r) : v;
                        if (!(v & ~tope)) {
                            op_ren(q, 0, rn);
                            c1 = true;
                        }
                    } else if (((q->w & 0xFFC00000u) == 0x39000000u || (q->w & 0xFFE00C00u) == 0x38200800u ||
                                (tope == 0xFFFFu && ((q->w & 0xFFC00000u) == 0x79000000u || (q->w & 0xFFE00C00u) == 0x78200800u))) &&
                               op_use(q, 2) == a->rd && op_use(q, 0) != a->rd && op_use(q, 1) != a->rd) {
                        op_ren(q, 2, rn);
                        c1 = true;
                    }
                    if (q->rd == rn || q->rd == a->rd) {
                        break;
                    }
                }
            }
            if (a->rd >= 0 && op_scratch(a->rd) && !a->flags && !a->mem && !a->br && !op_live(o, n, i, a->rd, live_out)) {
                a->dead = true;
                c1 = true;
            }
        }
        ch |= c1;
        if (!c1) {
            break;
        }
    }
    if (!ch) {
        return false;
    }
    unsigned k = 0;
    for (unsigned i = 0; i < n; i++) {
        map[i] = (uint8_t)k;
        if (!o[i].dead) {
            seg[k++] = o[i].w;
        }
    }
    map[n] = (uint8_t)k;
    *end = seg + k;
    return true;
}
