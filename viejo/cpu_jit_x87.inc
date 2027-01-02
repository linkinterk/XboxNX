/*
 * XboxNX — v0.22.14: el x87 en registros (incluido en cpu_jit_fp.inc).
 *
 * Antes cada instrucción del x87 leía top de memoria, calculaba la dirección
 * de st(k), miraba el modo del cw y tocaba empty: de 13 a 40 instrucciones de
 * ARM. Ahora, en un bloque con x87, la primera comprueba que top, empty y el
 * cw son los de cuando se tradujo; de ahí en adelante todo eso se sabe al
 * traducir y los st viven en d8..d15 (C los conserva). A memoria van antes de
 * un jcc, de una función de C y al final; los caminos lentos guardan los de
 * antes de su instrucción y recargan los de después.
 *
 * Con la precisión de 24 bits (la que pone Direct3D y usa Halo 2) un resultado
 * siempre cabe en un float: queda en s<v> (fs) y las cuentas entre floats se
 * hacen en float: sale lo mismo que en double redondeado (53 >= 2 * 24 + 2).
 * Lo que no cae en el rango normal de float va al lento, y si C deja un valor
 * que no es float exacto, se sale del bloque tras la instrucción.
 */
/* v0.22.14: solo con CPU_NAN_X86=1 (las pruebas): el signo y los bits de un
 * NaN recién hecho no son los del x86, pero sigue siendo un NaN (comparar,
 * sumar y lo demás da lo mismo), y mirarlo costaba más que la cuenta. */
static int g_jit_nan = -1;
static bool nan_exact(void)
{
    if (g_jit_nan < 0) {
        g_jit_nan = getenv("CPU_NAN_X86") != NULL;
    }
    return g_jit_nan;
}

#define FV(k, p) (8 + (k)->pv[p])
#define STP(p) (STOFF + 8u * (uint32_t)(p))
static void fmovs(Em *e, int d, int n) { E(e, 0x1E204000u | (uint32_t)n << 5 | (uint32_t)d); }
static void fmovd(Em *e, int d, int n) { E(e, 0x1E604000u | (uint32_t)n << 5 | (uint32_t)d); }

static bool fk_x87(const Insn *in)
{
    return (in->fn == x_interp && (in->sz & (INTERP_MARK | INTERP_0F)) == INTERP_MARK && in->aop >= 0xD8 && in->aop <= 0xDF) ||
           in->fn == x_ftol || /* v0.20.65 */
           (in->fn == x_vec && (k_vec[in->aop].fl & VF_X87)); /* v0.20.66 */
}

/* A memoria lo que diga k (top, empty y los st cambiados); no toca NZCV. */
static void fk_store(Em *e, const FkSt *k)
{
    if (!k->on) {
        return;
    }
    for (int p = 0; p < 8; p++) {
        if (!(k->fd >> p & 1)) {
            continue;
        }
        int v = FV(k, p);
        if (k->fs >> p & 1) {
            fcvt_ds(e, 7, v);
            v = 7;
        }
        strd(e, v, XC, STP(p));
    }
    if (k->td) {
        _Static_assert(offsetof(Cpu, fp.empty) == offsetof(Cpu, fp.top) + 1 && offsetof(Cpu, fp.top) % 2 == 0, "juntos");
        movw(e, W12, k->ft | (uint32_t)k->ev << 8);
        strh_i(e, W12, XC, OFF(fp.top));
    }
}
static void fk_flush(Em *e)
{
    fk_store(e, &e->k);
    e->k.fd = 0;
    e->k.td = false;
}
/* tras C (camino lento): los que el rápido espera en registros */
static void fk_reload(Em *e, const FkSt *k)
{
    for (int p = 0; k->on && p < 8; p++) {
        if (k->fl >> p & 1) {
            ldrd(e, FV(k, p), XC, STP(p));
            if (k->fs >> p & 1) {
                fcvt_sd(e, FV(k, p), FV(k, p));
            }
        }
    }
}
/* El resto del bloque, por el camino de siempre (con todo en memoria). */
static void fk_lose(Em *e)
{
    if (e->k.on) {
        fk_flush(e);
        e->k.on = false;
    }
    e->fk_can = false;
}

static unsigned fk_p(const Em *e, unsigned i) { return (e->k.ft + i) & 7u; }
/* st(i) cargado; devuelve su físico */
static unsigned fk_need(Em *e, unsigned i)
{
    unsigned p = fk_p(e, i);
    if (!(e->k.fl >> p & 1)) {
        ldrd(e, FV(&e->k, p), XC, STP(p));
        e->k.fl |= (uint8_t)(1u << p);
        e->k.fs &= (uint8_t)~(1u << p);
        e->k.fr &= (uint8_t)~(1u << p);
    }
    return p;
}
static bool fk_iss(const Em *e, unsigned p) { return e->k.fs >> p & 1; }
/* st físico p como double: su registro, o tmp */
static int fk_d(Em *e, unsigned p, int tmp)
{
    if (fk_iss(e, p)) {
        fcvt_ds(e, tmp, FV(&e->k, p));
        return tmp;
    }
    return FV(&e->k, p);
}
static void fk_mark(Em *e, unsigned p, bool s, bool raw)
{
    uint8_t b = (uint8_t)(1u << p);
    e->k.fl |= b;
    e->k.fd |= b;
    e->k.fs = (uint8_t)((e->k.fs & ~b) | (s ? b : 0));
    e->k.fr = (uint8_t)((e->k.fr & ~b) | (raw ? b : 0));
}
/* el registro del nuevo st(0) (todavía sin valor) */
static int fk_push(Em *e, bool s, bool raw)
{
    e->k.ft = (e->k.ft - 1) & 7u;
    e->k.ev &= (uint8_t)~(1u << e->k.ft);
    e->k.td = true;
    fk_mark(e, e->k.ft, s, raw);
    return FV(&e->k, e->k.ft);
}
static void fk_pop(Em *e)
{
    uint8_t b = (uint8_t)(1u << e->k.ft);
    e->k.ev |= b;
    e->k.fl &= (uint8_t)~b;
    e->k.fd &= (uint8_t)~b;
    e->k.ft = (e->k.ft + 1) & 7u;
    e->k.td = true;
}

/* s<v>: un resultado con 24 bits. Exponente de 2 a 254, bien; si no, fuera de
 * línea: un cero exacto (lo dice la misma cuenta en double) también vale; lo
 * demás, al lento. ds: la cuenta en double ya está en d2. */
static void fk_range(Em *e, int v, unsigned op, int a, int b, bool ds, Slow *s)
{
    fmov_ws(e, W14, v);
    E(e, 0x53000000u | 23u << 16 | 30u << 10 | (uint32_t)W14 << 5 | W14); /* ubfx w14, w14, #23, #8 */
    subwi(e, W14, W14, 2);
    cmpwi(e, W14, 252);
    uint32_t *at = fwd_bcond(e, COND_HI);
    if (e->nzero >= sizeof(e->zero) / sizeof(e->zero[0])) {
        slow_add(e, s, at);
        return;
    }
    e->zero[e->nzero].at = at;
    e->zero[e->nzero].back = e->p;
    e->zero[e->nzero].op = (uint8_t)op;
    e->zero[e->nzero].a = (uint8_t)a;
    e->zero[e->nzero].b = (uint8_t)b;
    e->zero[e->nzero].ds = ds;
    e->zero[e->nzero].cold = ~0u;
    e->nzero++;
    e->force_cold = true;
}

static void fk_dop(Em *e, unsigned op, int d, int a, int b)
{
    switch (op) {
    case 0: fop(e, FADDD, d, a, b); break;
    case 1: fop(e, FMULD, d, a, b); break;
    case 4: fop(e, FSUBD, d, a, b); break;
    case 5: fop(e, FSUBD, d, b, a); break;
    case 6: fop(e, FDIVD, d, a, b); break;
    default: fop(e, FDIVD, d, b, a); break;
    }
}

/* Los ceros de fk_range (después de los caminos lentos). */
static void emit_zeros(Em *e)
{
    for (unsigned k = 0; k < e->nzero; k++) {
        patch(e, e->zero[k].at);
        if (!e->zero[k].ds) {
            fcvt_ds(e, 6, e->zero[k].a);
            fcvt_ds(e, 7, e->zero[k].b);
            fk_dop(e, e->zero[k].op, 6, 6, 7);
        }
        fcmpd0(e, e->zero[k].ds ? 2 : 6);
        uint32_t w = (uint32_t)(e->zero[k].back - e->p);
        E(e, 0x54000000u | (w & 0x7FFFFu) << 5);                                      /* b.eq de vuelta */
        E(e, 0x14000000u | ((uint32_t)(e->zero[k].slow - e->p) & 0x3FFFFFFu)); /* b a su lento */
    }
    e->nzero = 0;
}

/* v0.20.66: ¿lo único que se hace con el resultado de esta instrucción (en el st
 * físico p) es guardarlo como float? Con 53 bits, una sola cuenta entre dos float que
 * luego se redondea a float da lo mismo hecha en float (53 >= 2 * 24 + 2): sobran las
 * tres conversiones. Se mira lo que sigue en el bloque; con cualquier duda, no. */
static int g_jit_no_solo = -1; /* CPU_SIN_SOLO=1 (pruebas) */
static bool fk_solo(const Em *e, unsigned p)
{
    if (g_jit_no_solo < 0) {
        g_jit_no_solo = getenv("CPU_SIN_SOLO") != NULL;
    }
    if (g_jit_no_solo) {
        return false;
    }
    const Block *b = e->cur_b;
    unsigned i = e->cur_i;
    int pos = (int)((p - e->k.ft) & 7u); /* st(pos) */
    if (b->in[i].is_reg && b->in[i].aop == 0xDE) {
        pos--;
    }
    for (unsigned j = i + 1; j < b->n && j < i + 24 && pos >= 0 && pos < 7; j++) {
        const Insn *x = &b->in[j];
        InsnFn f = x->fn;
        if (f == x_vec) {
            unsigned fl = k_vec[x->aop].fl;
            if (fl & (VF_ST0 | VF_COLA)) {
                return false;
            }
            continue;
        }
        if (f == x_mov_ge || f == x_mov_eg || f == x_mov_ei || f == x_lea || f == x_nop || f == x_push_r || f == x_push_i ||
            f == x_pop_r || f == x_alu_eg || f == x_alu_ge || f == x_alu_ei || f == x_movx || f == x_incdec || f == x_test_eg ||
            f == x_test_ei || f == x_ret_in) {
            continue;
        }
        if (f == x_ftol || !fk_x87(x) || (x->sz & 7u)) {
            return false;
        }
        unsigned op = x->aop, reg = x->reg, k = x->rm;
        if (!x->is_reg) {
            switch (op << 4 | reg) {
            case 0xD80: case 0xD81: case 0xD84: case 0xD85: case 0xD86: case 0xD87: case 0xD82:
            case 0xDC0: case 0xDC1: case 0xDC4: case 0xDC5: case 0xDC6: case 0xDC7: case 0xDC2:
            case 0xDD2: case 0xDB2: case 0xDF2:
                if (!pos) {
                    return false;
                }
                break;
            case 0xD83: case 0xDC3: case 0xDD3: case 0xDB3: case 0xDF3: case 0xDF7:
                if (!pos) {
                    return false;
                }
                pos--;
                break;
            case 0xD90: case 0xDD0: case 0xDB0: case 0xDF0: case 0xDF5:
                pos++;
                break;
            case 0xD92: case 0xD97: /* fst m32 (es lo que se busca, pero sigue vivo), fnstcw */
                break;
            case 0xD93: /* fstp m32 */
                if (!pos) {
                    return true;
                }
                pos--;
                break;
            default:
                return false;
            }
            continue;
        }
        unsigned m = 0xC0u | reg << 3 | k;
        if (op == 0xD8 || op == 0xDC || op == 0xDE) {
            if (!pos || pos == (int)k || (op == 0xDE && m == 0xD9)) {
                return false; /* (fcompp: la usa o no importa) */
            }
            pos -= op == 0xDE || (op == 0xD8 && reg == 3);
        } else if (op == 0xD9 && reg == 0) { /* fld st(k) */
            if (pos == (int)k) {
                return false;
            }
            pos++;
        } else if (op == 0xD9 && reg == 1) { /* fxch */
            pos = !pos ? (int)k : pos == (int)k ? 0 : pos;
        } else if (op == 0xD9 && (m == 0xE0 || m == 0xE1)) { /* fchs, fabs: da igual antes o después */
        } else if (op == 0xD9 && (m == 0xE8 || m == 0xEE)) { /* fld1, fldz */
            pos++;
        } else if (op == 0xDD && reg == 3 && !k) { /* fstp st(0) */
            if (!pos) {
                return false;
            }
            pos--;
        } else if (op == 0xDF && m == 0xE0) { /* fnstsw ax */
        } else {
            return false;
        }
    }
    return false;
}

/* st(físico p) = a op b (a y b: registros, con su forma); deja el resultado */
static void fk_arith(Em *e, unsigned op, unsigned p, int a, bool as, int b, bool bs, Slow *s)
{
    if ((e->fk_cw >> 8 & 3) == 0) { /* 24 bits */
        if (as && bs) {
            static const uint32_t so[8] = {FADDS, FMULS, 0, 0, FSUBS, FSUBS, FDIVS, FDIVS};
            bool sw = op == 5 || op == 7;
            fop(e, so[op], 2, sw ? b : a, sw ? a : b);
            fk_range(e, 2, op, a, b, false, s);
            fmovs(e, FV(&e->k, p), 2);
        } else {
            if (as) {
                fcvt_ds(e, 6, a);
                a = 6;
            }
            if (bs) {
                fcvt_ds(e, 7, b);
                b = 7;
            }
            fk_dop(e, op, 2, a, b);
            fcvt_sd(e, 3, 2);
            fk_range(e, 3, op, a, b, true, s);
            fmovs(e, FV(&e->k, p), 3);
        }
        fk_mark(e, p, true, false);
        return;
    }
    if (as && bs && fk_solo(e, p)) { /* v0.20.66 */
        static const uint32_t so[8] = {FADDS, FMULS, 0, 0, FSUBS, FSUBS, FDIVS, FDIVS};
        bool sw = op == 5 || op == 7;
        fop(e, so[op], 2, sw ? b : a, sw ? a : b);
        if (nan_exact()) {
            fcmps(e, 2, 2);
            slow_bcond(e, s, COND_VS);
        }
        fmovs(e, FV(&e->k, p), 2);
        fk_mark(e, p, true, false);
        return;
    }
    if (as) {
        fcvt_ds(e, 6, a);
        a = 6;
    }
    if (bs) {
        fcvt_ds(e, 7, b);
        b = 7;
    }
    fk_dop(e, op, 2, a, b);
    if (nan_exact()) {
        fcmpd(e, 2, 2);
        slow_bcond(e, s, COND_VS); /* NaN */
    }
    fmovd(e, FV(&e->k, p), 2);
    fk_mark(e, p, false, false);
}

/* fcmp a, b (st físicos o un registro ya cargado en v1) */
static void fk_cmp(Em *e, unsigned pa, int b, bool bs)
{
    if (fk_iss(e, pa) && bs) {
        fcmps(e, FV(&e->k, pa), b);
        return;
    }
    int a = fk_d(e, pa, 6);
    if (bs) {
        fcvt_ds(e, 7, b);
        b = 7;
    }
    fcmpd(e, a, b);
}

/* st0 (o v ya en double) a entero: x12; fuera de rango o NaN, al lento */
static void fk_fist(Em *e, unsigned bits, unsigned p, unsigned rc, Slow *s)
{
    static const uint32_t cv[4] = {0x9E200000u, 0x9E300000u, 0x9E280000u, 0x9E380000u}; /* ns ms ps zs: x, s */
    bool iss = fk_iss(e, p);
    int v = FV(&e->k, p);
    if (iss) {
        fcmps(e, v, v);
    } else {
        fcmpd(e, v, v);
    }
    slow_bcond(e, s, COND_VS);
    E(e, cv[rc] | (iss ? 0u : 1u << 22) | (uint32_t)v << 5 | W12);
    if (bits == 64) { /* saturado: INT64_MAX no es exacto en double: al lento */
        E(e, 0x9240F980u | W13); /* and x13, x12, #0x7FFFFFFFFFFFFFFF */
        movx(e, W14, 0x7FFFFFFFFFFFFFFFull);
        E(e, 0xEB0E01BFu); /* cmp x13, x14 */
        slow_bcond(e, s, COND_EQ);
    } else {
        E(e, bits == 32 ? 0xEB2CC19Fu : 0xEB2CA19Fu); /* cmp x12, w12, sxtw / sxth */
        slow_bcond(e, s, COND_NE);
    }
}

/* C3 C2 C0 en fpu_sw con los NZCV de fcmp */
static void fcompare_tail(Em *e);

/* La primera del x87 en el bloque: que top, empty y el cw sean los que hay
 * ahora (se traduce justo antes de correrlo). Sin tocar NZCV. */
static bool fk_begin(Em *e, const Insn *in)
{
    if (e->k.on) {
        return true;
    }
    if (!e->fk_can || !fk_x87(in)) {
        return false;
    }
    e->fk_can = false;
    if (e->ngmiss >= BLK_MAX) {
        return false;
    }
    memset(&e->k, 0, sizeof(e->k));
    for (int p = 0; p < 8; p++) {
        e->k.pv[p] = (uint8_t)p;
    }
    e->k.ft = e->fk_top & 7u;
    e->k.ev = e->fk_emp;
    ldrh_i(e, W12, XC, OFF(fp.top));
    movw(e, W13, e->k.ft | (uint32_t)e->k.ev << 8);
    rrr(e, EORW, W12, W12, W13);
    ldrh_i(e, W14, XC, OFF(fpu_cw));
    movw(e, W13, e->fk_cw);
    rrr(e, EORW, W14, W14, W13);
    rrr(e, ORRW, W12, W12, W14);
    e->gmiss[e->ngmiss].at = fwd_cb(e, J_CBNZ, W12);
    e->gmiss[e->ngmiss].i = (uint8_t)e->cur_i;
    e->gmiss[e->ngmiss].xd = e->xd_before;
    e->gmiss[e->ngmiss].nzl = e->nzl;
    e->gmiss[e->ngmiss].x87 = true;
    memset(&e->gmiss[e->ngmiss].k, 0, sizeof(FkSt));
    e->ngmiss++;
    e->k.on = true;
    e->k0 = e->k;
    return true;
}

/* Un NaN "señalado" cargado con fld m32 sale silencioso: solo se nota al
 * guardarlo tal cual (fst m32): s<d> = eso */
static int fk_quiet(Em *e, unsigned p, int tmp)
{
    int v = FV(&e->k, p);
    if (e->k.fr >> p & 1) {
        fcvt_ds(e, tmp, v);
        fcvt_sd(e, tmp, tmp);
        return tmp;
    }
    return v;
}

/* Tras un fldcw en el bloque: que el modo sea otra vez el de siempre. */
static void fk_cwchk(Em *e, Slow *s)
{
    if (e->fk_cwx) {
        ldrh_i(e, W14, XC, OFF(fpu_cw));
        movw(e, W13, e->fk_cw);
        rrr(e, EORW, W14, W14, W13);
        slow_add(e, s, fwd_cb(e, J_CBNZ, W14));
    }
}

/* true: hecha. false: no es de estas (o el modo no lo permite): por el
 * camino de siempre, con el x87 en memoria. */
static bool emit_x87k(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    const Insn *in = &b->in[i];
    if (in->fn == x_ftol) { /* v0.20.65: st0 a edx:eax, hacia cero */
        if (!fk_begin(e, in)) {
            return false;
        }
        Slow t = {{0}, 0};
        unsigned p = fk_need(e, 0);
        fk_fist(e, 64, p, 3, &t);
        strw(e, W12, XC, ROFF(R_EAX));
        E(e, 0xD360FC00u | (uint32_t)W12 << 5 | W12); /* lsr x12, x12, #32 */
        strw(e, W12, XC, ROFF(R_EDX));
        fk_pop(e);
        slow_tail(e, b, i, vm, &t);
        return true;
    }
    if (!fk_x87(in) || (in->sz & 7u) || !fk_begin(e, in)) {
        return false;
    }
    unsigned op = in->aop, reg = in->reg, k = in->rm, m = 0xC0u | reg << 3 | k;
    bool rc0 = (e->fk_cw & 0xC00u) == 0;
    Slow s = {{0}, 0};
    if (!in->is_reg) {
        switch (op << 4 | reg) {
        case 0xD80: case 0xD81: case 0xD84: case 0xD85: case 0xD86: case 0xD87:
        case 0xDC0: case 0xDC1: case 0xDC4: case 0xDC5: case 0xDC6: case 0xDC7: { /* st0 op= m */
            if (!rc0) {
                return false;
            }
            bool f32 = op == 0xD8;
            fk_cwchk(e, &s);
            unsigned p = fk_need(e, 0);
            mem_at(e, in, f32 ? 4 : 8, false, &s);
            if (f32) {
                acc1(e); ldrs_r(e, 1, W10, W11);
            } else {
                acc1(e); ldrd_r(e, 1, W10, W11);
            }
            fk_arith(e, reg, p, FV(&e->k, p), fk_iss(e, p), 1, f32, &s);
            break;
        }
        case 0xD82: case 0xD83: case 0xDC2: case 0xDC3: { /* fcom(p) m */
            bool f32 = op == 0xD8;
            unsigned p = fk_need(e, 0);
            mem_at(e, in, f32 ? 4 : 8, false, &s);
            if (f32) {
                acc1(e); ldrs_r(e, 1, W10, W11);
            } else {
                acc1(e); ldrd_r(e, 1, W10, W11);
            }
            fk_cmp(e, p, 1, f32);
            fcompare_tail(e);
            if (reg == 3) {
                fk_pop(e);
            }
            break;
        }
        case 0xD90: /* fld m32 */
            mem_at(e, in, 4, false, &s);
            acc1(e); ldrs_r(e, fk_push(e, true, true), W10, W11);
            break;
        case 0xDD0: /* fld m64 */
            mem_at(e, in, 8, false, &s);
            acc1(e); ldrd_r(e, fk_push(e, false, false), W10, W11);
            break;
        case 0xD92: case 0xD93: { /* fst(p) m32 */
            if (!rc0) {
                return false;
            }
            fk_cwchk(e, &s);
            unsigned p = fk_need(e, 0);
            int v = 0;
            if (fk_iss(e, p)) {
                v = fk_quiet(e, p, 0);
            } else {
                fcvt_sd(e, 0, FV(&e->k, p));
            }
            mem_at(e, in, 4, true, &s);
            acc1(e); strs_r(e, v, W10, W11);
            if (reg == 3) {
                fk_pop(e);
            }
            break;
        }
        case 0xDD2: case 0xDD3: { /* fst(p) m64 */
            unsigned p = fk_need(e, 0);
            int v = fk_d(e, p, 0);
            mem_at(e, in, 8, true, &s);
            acc1(e); strd_r(e, v, W10, W11);
            if (reg == 3) {
                fk_pop(e);
            }
            break;
        }
        case 0xDB0: case 0xDF0: case 0xDF5: /* fild m32, m16, m64 */
            mem_at(e, in, op == 0xDB ? 4 : reg ? 8 : 2, false, &s);
            if (op == 0xDB) {
                acc1(e); ldrw_r(e, W12, W10, W11);
                E(e, 0x1E620000u | (uint32_t)W12 << 5 | (uint32_t)fk_push(e, false, false)); /* scvtf d, w12 */
            } else if (!reg) {
                acc1(e); ldrh_r(e, W12, W10, W11);
                E(e, 0x13003C00u | (uint32_t)W12 << 5 | (uint32_t)W12); /* sxth */
                E(e, 0x1E220000u | (uint32_t)W12 << 5 | (uint32_t)fk_push(e, true, false)); /* scvtf s, w12: exacto */
            } else {
                acc1(e); ldrx_r(e, W12, W10, W11);
                E(e, 0x9E620000u | (uint32_t)W12 << 5 | (uint32_t)fk_push(e, false, false)); /* scvtf d, x12 */
            }
            break;
        case 0xDB2: case 0xDB3: case 0xDF2: case 0xDF3: case 0xDF7: { /* fist(p) */
            unsigned bits = op == 0xDB ? 32 : reg == 7 ? 64 : 16, p = fk_need(e, 0);
            if (e->fk_cwx) { /* tras un fldcw (el (int) de C): el modo, de memoria */
                int d = fk_d(e, p, 0);
                if (d) {
                    fmovd(e, 0, d);
                }
                ldrh_i(e, W15, XC, OFF(fpu_cw));
                fist_n(e, bits);
            } else {
                fk_fist(e, bits, p, e->fk_cw >> 10 & 3, &s);
            }
            mem_at(e, in, bits / 8, true, &s);
            if (bits == 64) {
                acc1(e); strx_r(e, W12, W10, W11);
            } else if (bits == 32) {
                acc1(e); strw_r(e, W12, W10, W11);
            } else {
                acc1(e); strh_r(e, W12, W10, W11);
            }
            if (reg != 2) {
                fk_pop(e);
            }
            break;
        }
        case 0xD95: /* fldcw: el modo ya no se sabe */
            mem_at(e, in, 2, false, &s);
            acc1(e); ldrh_r(e, W12, W10, W11);
            strh_i(e, W12, XC, OFF(fpu_cw));
            e->fk_cwx = true;
            break;
        case 0xD97: /* fnstcw */
            mem_at(e, in, 2, true, &s);
            ldrh_i(e, W12, XC, OFF(fpu_cw));
            acc1(e); strh_r(e, W12, W10, W11);
            break;
        default:
            return false;
        }
        slow_tail(e, b, i, vm, &s);
        return true;
    }
    unsigned p0 = fk_p(e, 0), pk = fk_p(e, k);
    switch (op) {
    case 0xD8:
    case 0xDC:
    case 0xDE:
        if ((op == 0xDE && m == 0xD9) || ((reg == 2 || reg == 3) && op != 0xDE)) { /* fcompp, fcom(p) */
            unsigned q = m == 0xD9 && op == 0xDE ? 1 : k;
            fk_need(e, 0);
            unsigned pq = fk_need(e, q);
            fk_cmp(e, p0, FV(&e->k, pq), fk_iss(e, pq));
            fcompare_tail(e);
            if (op == 0xDE || reg == 3) {
                fk_pop(e);
            }
            if (op == 0xDE) {
                fk_pop(e);
            }
            break;
        }
        if (reg == 2 || reg == 3 || !rc0) {
            return false;
        }
        fk_cwchk(e, &s);
        fk_need(e, 0);
        fk_need(e, k);
        if (op == 0xD8) {
            fk_arith(e, reg, p0, FV(&e->k, p0), fk_iss(e, p0), FV(&e->k, pk), fk_iss(e, pk), &s);
        } else {
            static const unsigned swap[8] = {0, 1, 2, 3, 5, 4, 7, 6};
            fk_arith(e, swap[reg], pk, FV(&e->k, pk), fk_iss(e, pk), FV(&e->k, p0), fk_iss(e, p0), &s);
            if (op == 0xDE) {
                fk_pop(e);
            }
        }
        break;
    case 0xD9:
        if (reg == 0) { /* fld st(k) */
            fk_need(e, k);
            bool iss = fk_iss(e, pk), raw = e->k.fr >> pk & 1;
            int v = FV(&e->k, pk);
            int d = fk_push(e, iss, raw);
            if (iss) {
                fmovs(e, d, v);
            } else {
                fmovd(e, d, v);
            }
        } else if (reg == 1) { /* fxch: se cambian los nombres */
            fk_need(e, 0);
            fk_need(e, k);
            uint8_t t = e->k.pv[p0];
            e->k.pv[p0] = e->k.pv[pk];
            e->k.pv[pk] = t;
            bool s0 = fk_iss(e, p0), sk = fk_iss(e, pk), r0 = e->k.fr >> p0 & 1, rk = e->k.fr >> pk & 1;
            fk_mark(e, p0, sk, rk);
            fk_mark(e, pk, s0, r0);
        } else if (m == 0xE0 || m == 0xE1) { /* fchs / fabs */
            fk_need(e, 0);
            int v = FV(&e->k, p0);
            E(e, (m == 0xE0 ? 0x1E214000u : 0x1E20C000u) | (fk_iss(e, p0) ? 0u : 1u << 22) | (uint32_t)v << 5 | (uint32_t)v);
            fk_mark(e, p0, fk_iss(e, p0), e->k.fr >> p0 & 1);
        } else if (m == 0xE8) { /* fld1 */
            E(e, 0x1E2E1000u | (uint32_t)fk_push(e, true, false)); /* fmov s, #1.0 */
        } else if (m == 0xEE) { /* fldz */
            E(e, 0x1E2703E0u | (uint32_t)fk_push(e, true, false)); /* fmov s, wzr */
        } else if (m >= 0xE9 && m <= 0xED) {
            static const uint64_t kc[5] = {0x400a934f0979a371ull, 0x3ff71547652b82feull, 0x400921fb54442d18ull,
                                           0x3fd34413509f79ffull, 0x3fe62e42fefa39efull};
            movx(e, W14, kc[m - 0xE9]);
            fmov_dx(e, fk_push(e, false, false), W14);
        } else if (m == 0xE4) { /* ftst */
            fk_need(e, 0);
            fmov_dx(e, 1, XZR);
            fk_cmp(e, p0, 1, fk_iss(e, p0));
            fcompare_tail(e);
        } else if (m == 0xD0) { /* fnop */
        } else if (m == 0xFC || m == 0xFA) { /* frndint, fsqrt */
            if (!rc0) {
                return false;
            }
            fk_cwchk(e, &s);
            fk_need(e, 0);
            bool iss = fk_iss(e, p0);
            int v = FV(&e->k, p0);
            if (m == 0xFC) {
                int d = fk_d(e, p0, 0);
                fcmpd(e, d, d);
                slow_bcond(e, &s, COND_VS);
                E(e, 0x1E644000u | (uint32_t)d << 5 | (uint32_t)v); /* frintn d, d */
                fk_mark(e, p0, false, false);
            } else if (iss && (e->fk_cw >> 8 & 3) && fk_solo(e, p0)) { /* v0.20.66 */
                E(e, 0x1E21C000u | (uint32_t)v << 5 | 2u); /* fsqrt s2, s */
                fcmps(e, 2, 2);
                slow_bcond(e, &s, COND_VS);
                fmovs(e, v, 2);
                fk_mark(e, p0, true, false);
            } else {
                int d = iss ? 0 : v;
                if (iss) {
                    fcvt_ds(e, 0, v);
                }
                E(e, 0x1E61C000u | (uint32_t)d << 5 | 2u); /* fsqrt d2, d */
                if ((e->fk_cw >> 8 & 3) == 0) {
                    fcvt_sd(e, 3, 2);
                    fk_range(e, 3, 0, 0, 0, true, &s);
                    fmovs(e, v, 3);
                    fk_mark(e, p0, true, false);
                } else {
                    fcmpd(e, 2, 2);
                    slow_bcond(e, &s, COND_VS);
                    fmovd(e, v, 2);
                    fk_mark(e, p0, false, false);
                }
            }
        } else {
            return false;
        }
        break;
    case 0xDD:
        if (reg == 2 || reg == 3) { /* fst / fstp st(k) */
            if (k) {
                fk_need(e, 0);
                bool iss = fk_iss(e, p0);
                /* st(k) = st0: con pop, el registro cambia de dueño */
                if (reg == 3) {
                    uint8_t t = e->k.pv[p0];
                    e->k.pv[p0] = e->k.pv[pk];
                    e->k.pv[pk] = t;
                } else if (iss) {
                    fmovs(e, FV(&e->k, pk), FV(&e->k, p0));
                } else {
                    fmovd(e, FV(&e->k, pk), FV(&e->k, p0));
                }
                fk_mark(e, pk, iss, e->k.fr >> p0 & 1);
            }
            if (reg == 3) {
                fk_pop(e);
            }
        } else if (reg == 4 || reg == 5) { /* fucom(p) */
            fk_need(e, 0);
            fk_need(e, k);
            fk_cmp(e, p0, FV(&e->k, pk), fk_iss(e, pk));
            fcompare_tail(e);
            if (reg == 5) {
                fk_pop(e);
            }
        } else {
            return false;
        }
        break;
    case 0xDA:
        if (m != 0xE9) {
            return false;
        }
        fk_need(e, 0); /* fucompp */
        pk = fk_need(e, 1);
        fk_cmp(e, p0, FV(&e->k, pk), fk_iss(e, pk));
        fcompare_tail(e);
        fk_pop(e);
        fk_pop(e);
        break;
    case 0xDB:
    case 0xDF:
        if (op == 0xDF && m == 0xE0) { /* fnstsw ax */
            ldrh_i(e, W10, XC, OFF(fpu_sw));
            movw(e, W11, 0x3800);
            rrr(e, BICW, W10, W10, W11);
            if (e->k.ft) {
                movw(e, W11, (uint32_t)e->k.ft << 11);
                rrr(e, ORRW, W10, W10, W11);
            }
            strh_i(e, W10, XC, ROFF(R_EAX));
            break;
        }
        if (reg == 5 || reg == 6) { /* f(u)comi(p) */
            fk_need(e, 0);
            fk_need(e, k);
            fk_cmp(e, p0, FV(&e->k, pk), fk_iss(e, pk));
            if (!e->nzcv_only && !e->lf_dead) {
                fcomi_flags_n(e);
            }
            e->lf_kind = e->nzcv = LFK_FCMP;
            if (op == 0xDF) {
                fk_pop(e);
            }
            break;
        }
        return false;
    default:
        return false;
    }
    slow_tail(e, b, i, vm, &s);
    return true;
}

#include "cpu_rut.inc"
/* lo que recuerda la de dynamic_cast (Memo, en tools/rutinas.c) */
static uint32_t g_dync[256][6];
/* v0.20.66: una de k_vec, por su rutina (cpu_rut.inc). Entran w0 y w1; no toca
 * ningún registro del x86 ni del JIT, solo x9-x15, x17 y v0-v7. */
static bool emit_vec(Em *e, const Block *b, unsigned i, const Vm *vm)
{
    const Insn *in = &b->in[i];
    const Vec *v = &k_vec[in->aop];
    if (!e->flat || !g_jit.rut_rx) {
        return false;
    }
    if (v->fl & VF_X87) { /* da lo del x87 a 53 bits, al más cercano */
        if (!fk_begin(e, in) || (e->fk_cw & 0xF3Fu) != 0x23Fu || e->fk_cwx) {
            return false;
        }
    }
    if (v->a1 == VA_MEMO) {
        memset(g_dync, 0, sizeof(g_dync)); /* código nuevo: puede ser otro juego */
    }
    Slow s = {{0}, 0};
    if (g_jit_stk_check < 0) {
        g_jit_stk_check = getenv("CPU_PILA_MIRA") != NULL;
    }
    if (g_jit_lento == 1) {
        slow_add(e, &s, fwd_cb(e, J_CBZ, XZR)); /* pruebas: siempre el lento */
    }
    uint32_t arg = in->reg ? 0 : 4; /* la pila: ya sin la dirección de vuelta, o con ella */
    bool pila = v->a0 == VA_PILA || v->a1 == VA_PILA;
    if (pila) {
        if (g_jit_stk_check) {
            lsrw(e, W13, k_rmap[R_ESP], 12);
            ldrb_r(e, W13, XFS, W13);
            slow_add(e, &s, e->p);
            E(e, 0x37000000u | 2u << 19 | (uint32_t)W13); /* tbnz w13, #2 */
        }
        E(e, 0x8B204000u | (uint32_t)k_rmap[R_ESP] << 16 | (uint32_t)XFLAT << 5 | W13); /* add x13, x27, wesp, uxtw */
    }
    for (int k = 0; k < 2; k++) {
        switch (k ? v->a1 : v->a0) {
        case VA_ECX: mov_w(e, k, k_rmap[R_ECX]); break;
        case VA_ESI: mov_w(e, k, k_rmap[R_ESI]); break;
        case VA_PILA: ldrw(e, k, W13, arg); break;
        case VA_TABLA: movw(e, k, in->disp); break;
        case VA_DPILA: addwi(e, k, k_rmap[R_ESP], arg); break;
        case VA_MEMO: movx(e, k, (uint64_t)(uintptr_t)g_dync); break;
        case VA_CERO: movw(e, k, 0); break;
        case VA_UNO: movw(e, k, 1); break;
        default: break;
        }
    }
    intptr_t bl = ((intptr_t)g_jit.rut_rx + 4 * (intptr_t)k_rut_off[v->rut] - (intptr_t)em_rx(e)) >> 2;
    E(e, 0x94000000u | ((uint32_t)bl & 0x3FFFFFFu));
    if (v->fl & (VF_ST0 | VF_EAXR)) {
        E(e, 0xB100041Fu); /* cmn x0, #1 */
        slow_bcond(e, &s, COND_EQ);
        if (v->fl & VF_ST0) {
            fmov_dx(e, fk_push(e, false, false), X0);
        } else {
            mov_w(e, k_rmap[R_EAX], X0);
        }
    } else {
        slow_add(e, &s, fwd_cb(e, J_CBNZ, X0));
    }
    if (v->fl & VF_EAX) {
        mov_w(e, k_rmap[R_EAX], v->a0 == VA_ESI ? k_rmap[R_ESI] : k_rmap[R_ECX]);
    }
    if (v->fl & VF_COLA) {
        E(e, 0x8B204000u | (uint32_t)k_rmap[R_ESP] << 16 | (uint32_t)XFLAT << 5 | W13);
        ldrw(e, k_rmap[R_ESI], W13, 0);
        addwi(e, k_rmap[R_ESP], k_rmap[R_ESP], 0x30);
        fk_pop(e);
    }
    if (in->rm) {
        addwi(e, k_rmap[R_ESP], k_rmap[R_ESP], 4u * in->rm);
    }
    slow_tail(e, b, i, vm, &s);
    return true;
}

/* Las que siguen por C pero dejan top y empty como se sabe: 1 saca uno, 0
 * igual, -1: no se sabe (el resto del bloque, por el camino de siempre). */
static int fk_c_pop(const Insn *in)
{
    if (!in->is_reg || in->aop != 0xD9) {
        return -1;
    }
    unsigned m = 0xC0u | (unsigned)in->reg << 3 | in->rm;
    if (m == 0xF1 || m == 0xF3 || m == 0xF9) { /* fyl2x fpatan fyl2xp1 */
        return 1;
    }
    return m == 0xE5 || m == 0xF0 || m == 0xF5 || m == 0xF8 || m == 0xFD || m == 0xFE || m == 0xFF ? 0 : -1;
}
