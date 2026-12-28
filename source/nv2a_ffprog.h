/* XboxNX v0.20.49 — la función fija del NV2A como un vertex program.
 *
 * nv2a_ff.h transforma cada vértice en la CPU; en Max Payne (140 dibujos por
 * cuadro, casi todos así) eso y armar los vértices eran dos tercios del hilo que
 * lee las órdenes del juego. Aquí se escribe, para cada combinación de luces,
 * huesos, coordenadas generadas y niebla, el vertex program que hace las mismas
 * cuentas, con sus matrices en las constantes. Desde ahí sigue el camino de los
 * programas del juego: la gráfica los corre, y se guardan para la próxima vez.
 * Con las 8 luces, huesos y todo lo demás, menos de 320 instrucciones. */
#ifndef XBOXNX_NV2A_FFPROG_H
#define XBOXNX_NV2A_FFPROG_H

#include "nv2a_ff.h"

#define FP_MAX 320u /* v0.20.51: el NV2A llega a 136, pero este programa no lo corre él: con 5 o más luces no cabía */
typedef struct FfProg {
    uint32_t w[FP_MAX * 4];
    unsigned n;
    bool mal; /* no cupo */
} FfProg;

/* dónde va cada cosa en las constantes */
enum { FC_COMP = 0, FC_MV = 4, FC_IMV = 20, FC_TEXM = 32, FC_PLANE = 48, FC_FOG = 64, FC_EYE, FC_VPOFF, FC_SCENE, FC_EMIS,
       FC_K, FC_LUZ, FC_LUZ_N = 6, FC_FIN = FC_LUZ + 8 * FC_LUZ_N };

enum { M_MOV = 1, M_MUL, M_ADD, M_MAD, M_DP3, M_DPH, M_DP4, M_DST, M_MIN, M_MAX, M_SLT, M_SGE };
enum { I_RCP = 2, I_RCC, I_RSQ, I_EXP, I_LOG, I_LIT };
enum { WX = 8, WY = 4, WZ = 2, WW = 1, W3 = 14, W4 = 15 };
enum { O_POS = 0, O_D0 = 3, O_D1, O_FOG, O_T0 = 9 };

typedef struct FpOp {
    uint8_t mux, i, sw, neg; /* mux: 1 temporal, 2 entrada, 3 constante */
} FpOp;
#define SW(x, y, z, w) ((x) << 6 | (y) << 4 | (z) << 2 | (w))
#define SW_ID SW(0, 1, 2, 3)
#define SW1(c) SW(c, c, c, c)
#define FR(r) ((FpOp){1, (uint8_t)(r), SW_ID, 0})
#define FV(v) ((FpOp){2, (uint8_t)(v), SW_ID, 0})
#define FC(c) ((FpOp){3, (uint8_t)(c), SW_ID, 0})
#define FRc(r, c) ((FpOp){1, (uint8_t)(r), SW1(c), 0})
#define FVc(v, c) ((FpOp){2, (uint8_t)(v), SW1(c), 0})
#define FCc(k, c) ((FpOp){3, (uint8_t)(k), SW1(c), 0})
#define FNO ((FpOp){0, 0, SW_ID, 0})
static inline FpOp fp_neg(FpOp o) { o.neg = 1; return o; }

/* Una instrucción (de la parte MAC, o de la ILU, que toma C): el resultado a un
 * temporal (r >= 0) o a una salida (o >= 0). */
static void fp_ins(FfProg *p, unsigned mac, unsigned ilu, FpOp a, FpOp b, FpOp c, int r, int o, unsigned mask)
{
    if (p->n >= FP_MAX) {
        p->mal = true;
        return;
    }
    unsigned v = 0, k = 0;
    const FpOp *x[3] = {&a, &b, &c};
    for (int i = 0; i < 3; i++) {
        if (x[i]->mux == 2) v = x[i]->i;
        if (x[i]->mux == 3) k = x[i]->i;
    }
    uint32_t *w = p->w + 4 * p->n++;
#define FP_R(q) ((q).mux == 1 ? (uint32_t)(q).i : 0u)
    w[0] = 0;
    w[1] = ilu << 25 | mac << 21 | k << 13 | v << 9 | (uint32_t)a.neg << 8 | a.sw;
    w[2] = FP_R(a) << 28 | (uint32_t)a.mux << 26 | (uint32_t)b.neg << 25 | (uint32_t)b.sw << 17 | FP_R(b) << 13 |
           (uint32_t)b.mux << 11 | (uint32_t)c.neg << 10 | (uint32_t)c.sw << 2 | FP_R(c) >> 2;
    w[3] = (FP_R(c) & 3u) << 30 | (uint32_t)c.mux << 28 | (r >= 0 && mac ? mask : 0u) << 24 | (uint32_t)(r >= 0 ? r : 7) << 20 |
           (r >= 0 && ilu ? mask : 0u) << 16 | (o >= 0 ? mask : 0u) << 12 | 1u << 11 | (uint32_t)(o >= 0 ? o : 0xFF) << 3 |
           (ilu ? 1u : 0u) << 2;
#undef FP_R
}
#define MOVr(r, m, a) fp_ins(p, M_MOV, 0, a, FNO, FNO, r, -1, m)
#define MOVo(o, m, a) fp_ins(p, M_MOV, 0, a, FNO, FNO, -1, o, m)
#define BIN(op, r, m, a, b) fp_ins(p, op, 0, a, b, FNO, r, -1, m)
#define BINo(op, o, m, a, b) fp_ins(p, op, 0, a, b, FNO, -1, o, m)
#define ADDr(r, m, a, c) fp_ins(p, M_ADD, 0, a, FNO, c, r, -1, m)
#define MADr(r, m, a, b, c) fp_ins(p, M_MAD, 0, a, b, c, r, -1, m)
#define ILU(op, r, m, c) fp_ins(p, 0, op, FNO, FNO, c, r, -1, m)

/* Lo que distingue un programa de otro. */
typedef struct FfKey {
    uint32_t skin, norm, lighting, color_mat, lmask, espec, fog, sec, texm, tex;
    uint8_t gen[4][4];
} FfKey;

static uint8_t ff_gen_id(uint32_t g, int k)
{
    switch (g) {
    case 0x2400: return 1;
    case 0x2401: return 2;
    case 0x2402: return k < 2 ? 3 : 0;
    case 0x8512: return k < 3 ? 4 : 0;
    case 0x8511: return k < 3 ? 5 : 0;
    default: return 0;
    }
}

/* tex: las etapas que usan coordenadas */
static void ff_key(const FfState *f, uint32_t light_ctl, uint32_t fog_gen, unsigned tex, FfKey *k)
{
    memset(k, 0, sizeof(*k));
    k->skin = f->skin <= 6 ? f->skin : 0;
    k->norm = f->norm;
    k->lighting = f->lighting;
    if (f->lighting) {
        k->color_mat = f->color_mat & 0xFF;
        k->lmask = f->lmask & 0xFFFF;
        k->sec = light_ctl & 1;
        for (int i = 0; i < 8; i++) {
            const FfLight *l = &f->light[i];
            if ((f->lmask >> (2 * i) & 3) && (l->spe[0] != 0 || l->spe[1] != 0 || l->spe[2] != 0)) {
                k->espec |= 1u << i;
            }
        }
    }
    k->fog = fog_gen <= 6 ? fog_gen : 0;
    k->tex = tex;
    for (int s = 0; s < 4; s++) {
        if (tex >> s & 1) {
            k->texm |= (f->texm_on[s] ? 1u : 0u) << s;
            for (int c = 0; c < 4; c++) {
                k->gen[s][c] = ff_gen_id(f->texgen[s][c], c);
            }
        }
    }
}

/* Temporales: 0 posición en el ojo · 3 normal · 6 posición / w · 7, 8, 9 lo que
 * suman las luces (ambiente, difusa, brillo) · 10 hacia el ojo · los demás, de paso */
static bool ff_program(const FfKey *k, FfProg *p)
{
    p->n = 0, p->mal = false;
    bool reflejo = false, ojo = k->skin || (k->fog >= 1 && k->fog <= 3), nor = k->lighting != 0, punto = false;
    for (int s = 0; s < 4; s++) {
        for (int c = 0; c < 4; c++) {
            unsigned g = k->gen[s][c];
            ojo |= g == 1 || g == 3 || g == 4;
            nor |= g >= 3;
            reflejo |= g == 3 || g == 4;
        }
    }
    for (int i = 0; i < 8; i++) {
        punto |= (k->lmask >> (2 * i) & 3) >= 2;
    }
    ojo |= punto;
    unsigned huesos = k->skin ? 2 + (k->skin - 1) / 2 : 1;
    static const uint8_t bit[4] = {WX, WY, WZ, WW};
    if (k->skin) {
        MOVr(11, W4, FV(1));
        if (k->skin & 1) { /* el último peso es lo que falta para 1 */
            unsigned u = huesos - 1;
            if (u == 1) {
                ADDr(11, WY, FCc(FC_K, 1), fp_neg(FRc(11, 0)));
            } else if (u == 2) {
                ADDr(1, WX, FRc(11, 0), FRc(11, 1));
                ADDr(11, WZ, FCc(FC_K, 1), fp_neg(FRc(1, 0)));
            } else {
                BIN(M_DP3, 1, WX, FR(11), FCc(FC_K, 1));
                ADDr(11, WW, FCc(FC_K, 1), fp_neg(FRc(1, 0)));
            }
        }
    }
    for (unsigned b = 0; b < huesos; b++) {
        int rp = k->skin ? 1 : 0, rn = k->skin ? 2 : 3;
        if (ojo) {
            for (int c = 0; c < 4; c++) {
                BIN(M_DP4, rp, bit[c], FV(0), FC(FC_MV + 4 * b + (unsigned)c));
            }
        }
        if (nor) {
            for (int c = 0; c < 3; c++) {
                BIN(M_DP3, rn, bit[c], FV(2), FC(FC_IMV + 3 * b + (unsigned)c));
            }
        }
        if (k->skin && !b) {
            BIN(M_MUL, 0, W4, FR(1), FRc(11, 0));
            if (nor) BIN(M_MUL, 3, W3, FR(2), FRc(11, 0));
        } else if (k->skin) {
            MADr(0, W4, FR(1), FRc(11, b), FR(0));
            if (nor) MADr(3, W3, FR(2), FRc(11, b), FR(3));
        }
    }
    if (nor && k->norm) { /* (+ 1e-19: una normal de 0 queda en 0) */
        BIN(M_DP3, 4, WX, FR(3), FR(3));
        ADDr(4, WX, FRc(4, 0), FCc(FC_EYE, 3));
        ILU(I_RSQ, 4, WX, FRc(4, 0));
        BIN(M_MUL, 3, W3, FR(3), FRc(4, 0));
    }
    /* la posición. FC_EYE.w es 1e-19: un w de 0 no divide por cero (y a los demás no los cambia) */
    for (int c = 0; c < 4; c++) {
        BIN(M_DP4, 5, bit[c], k->skin ? FR(0) : FV(0), FC(FC_COMP + (unsigned)c));
    }
    ADDr(5, WW, FRc(5, 3), FCc(FC_EYE, 3));
    ILU(I_RCC, 4, WX, FRc(5, 3));
    fp_ins(p, M_MAD, 0, FR(5), FRc(4, 0), FC(FC_VPOFF), -1, O_POS, W3);
    MOVo(O_POS, WW, FRc(5, 3));

    if (!k->lighting) {
        MOVo(O_D0, W4, FV(3));
        MOVo(O_D1, W4, FV(4));
    } else {
        /* de dónde sale cada color del material: 0 la constante 1, o v3 / v4 */
        unsigned mat[4]; /* emisión, ambiente, difuso, brillo */
        for (int i = 0; i < 4; i++) {
            unsigned q = k->color_mat >> (2 * i) & 3;
            mat[i] = q == 1 ? 3 : q == 2 ? 4 : 0;
        }
        bool hay_d = false, hay_s = false;
        MOVr(7, W3, FC(FC_SCENE)); /* la escena y las luces de dirección: ya sumado */
        if (punto) {
            ILU(I_RCP, 4, WX, FRc(0, 3));
            BIN(M_MUL, 6, W3, FR(0), FRc(4, 0));
            if (k->espec) {
                ADDr(10, W3, FC(FC_EYE), fp_neg(FR(6)));
                BIN(M_DP3, 4, WX, FR(10), FR(10));
                ILU(I_RSQ, 4, WX, FRc(4, 0));
                BIN(M_MUL, 10, W3, FR(10), FRc(4, 0));
            }
        }
        for (unsigned i = 0; i < 8; i++) {
            unsigned tipo = k->lmask >> (2 * i) & 3, L = FC_LUZ + FC_LUZ_N * i;
            bool es = k->espec >> i & 1;
            if (!tipo) {
                continue;
            }
            /* 5: (n·luz, n·medio, -, potencia) · 4.z: cuánto llega */
            if (tipo == 1) {
                BIN(M_DP3, 5, WX, FR(3), FC(L + 3));
                if (es) BIN(M_DP3, 5, WY, FR(3), FC(L + 4));
            } else {
                ADDr(1, W3, FC(L + 3), fp_neg(FR(6)));
                BIN(M_DP3, 4, WX, FR(1), FR(1));
                ILU(I_RSQ, 4, WY, FRc(4, 0));
                BIN(M_MUL, 1, W3, FR(1), FRc(4, 1));
                BIN(M_DST, 2, W4, FRc(4, 0), FRc(4, 1)); /* 1, d, d², 1/d */
                BIN(M_DP3, 4, WZ, FR(2), FC(L + 5));
                ILU(I_RCP, 4, WZ, FRc(4, 2));
                BIN(M_SGE, 4, WW, FCc(L, 3), FRc(2, 1)); /* dentro de su alcance */
                BIN(M_MUL, 4, WZ, FR(4), FRc(4, 3));
                if (tipo == 3) {
                    BIN(M_DPH, 4, WW, FR(1), FC(L + 4));
                    BIN(M_MAX, 4, WW, FR(4), FCc(FC_K, 0));
                    BIN(M_MIN, 4, WW, FR(4), FCc(FC_K, 1));
                    BIN(M_MUL, 4, WZ, FR(4), FRc(4, 3));
                }
                BIN(M_DP3, 5, WX, FR(3), FR(1));
                if (es) {
                    ADDr(2, W3, FR(1), FR(10));
                    BIN(M_DP3, 2, WW, FR(2), FR(2));
                    ILU(I_RSQ, 2, WW, FRc(2, 3));
                    BIN(M_DP3, 5, WY, FR(3), FR(2));
                    BIN(M_MUL, 5, WY, FR(5), FRc(2, 3));
                }
                MADr(7, W3, FRc(4, 2), FC(L), FR(7));
            }
            if (es) {
                MOVr(5, WW, FCc(FC_EMIS, 3));
                ILU(I_LIT, 2, WY | WZ, FR(5));
            } else {
                BIN(M_MAX, 2, WY, FRc(5, 0), FCc(FC_K, 0));
            }
            if (tipo != 1) {
                BIN(M_MUL, 2, WY | WZ, FR(2), FRc(4, 2));
            }
            if (hay_d) {
                MADr(8, W3, FRc(2, 1), FC(L + 1), FR(8));
            } else {
                BIN(M_MUL, 8, W3, FRc(2, 1), FC(L + 1));
            }
            hay_d = true;
            if (es) {
                if (hay_s) {
                    MADr(9, W3, FRc(2, 2), FC(L + 2), FR(9));
                } else {
                    BIN(M_MUL, 9, W3, FRc(2, 2), FC(L + 2));
                }
                hay_s = true;
            }
        }
        if (mat[1]) {
            BIN(M_MUL, 7, W3, FR(7), FV(mat[1]));
        }
        if (mat[0]) {
            MADr(7, W3, FC(FC_EMIS), FV(mat[0]), FR(7));
        } else {
            ADDr(7, W3, FR(7), FC(FC_EMIS));
        }
        if (hay_d && mat[2]) {
            MADr(7, W3, FR(8), FV(mat[2]), FR(7));
        } else if (hay_d) {
            ADDr(7, W3, FR(7), FR(8));
        }
        if (hay_s && mat[3]) {
            BIN(M_MUL, 9, W3, FR(9), FV(mat[3]));
        }
        if (hay_s && !k->sec) {
            ADDr(7, W3, FR(7), FR(9));
        }
        MOVo(O_D0, W3, FR(7));
        if (hay_s && k->sec) {
            MOVo(O_D1, W3, FR(9));
        } else {
            MOVo(O_D1, W3, FCc(FC_K, 0));
        }
        MOVo(O_D0, WW, mat[2] ? FVc(mat[2], 3) : FCc(FC_SCENE, 3));
        MOVo(O_D1, WW, FVc(4, 3));
    }

    if (reflejo) { /* 2: el reflejo · 5.xy: las de la esfera */
        BIN(M_DP3, 1, WW, FR(0), FR(0));
        ILU(I_RSQ, 1, WW, FRc(1, 3));
        BIN(M_MUL, 1, W3, FR(0), FRc(1, 3));
        BIN(M_DP3, 1, WW, FR(1), FR(3));
        ADDr(1, WW, FRc(1, 3), FRc(1, 3));
        MADr(2, W3, fp_neg(FR(3)), FRc(1, 3), FR(1));
        ADDr(4, W3, FR(2), ((FpOp){3, FC_K, SW(0, 0, 1, 0), 0}));
        BIN(M_DP3, 4, WW, FR(4), FR(4));
        ILU(I_RSQ, 4, WW, FRc(4, 3));
        BIN(M_MUL, 4, WW, FR(4), FCc(FC_K, 2));
        MADr(5, WX | WY, FR(2), FRc(4, 3), FCc(FC_K, 2));
    }
    for (unsigned s = 0; s < 4; s++) {
        if (!(k->tex >> s & 1)) {
            continue;
        }
        const uint8_t *g = k->gen[s];
        FpOp t = FV(9 + s);
        if (g[0] || g[1] || g[2] || g[3]) {
            t = FR(11);
            MOVr(11, W4, FV(9 + s));
            for (int c = 0; c < 4; c++) {
                const FpOp pl = FC(FC_PLANE + 4 * s + (unsigned)c);
                switch (g[c]) {
                case 1: BIN(M_DP4, 11, bit[c], FR(0), pl); break;
                case 2: BIN(M_DP4, 11, bit[c], FV(0), pl); break;
                case 3: MOVr(11, bit[c], FR(5)); break;
                case 4: MOVr(11, bit[c], FR(2)); break;
                case 5: MOVr(11, bit[c], FR(3)); break;
                default: break;
                }
            }
        }
        if (k->texm >> s & 1) {
            for (int c = 0; c < 4; c++) {
                BINo(M_DP4, O_T0 + (int)s, bit[c], t, FC(FC_TEXM + 4 * s + (unsigned)c));
            }
        } else {
            MOVo(O_T0 + (int)s, W4, t);
        }
    }
    switch (k->fog) {
    case 1:
        BIN(M_DP3, 1, WX, FR(0), FR(0));
        ILU(I_RSQ, 1, WY, FRc(1, 0));
        BINo(M_MUL, O_FOG, WX, FRc(1, 0), FRc(1, 1));
        break;
    case 2: BINo(M_DPH, O_FOG, WX, FR(0), FC(FC_FOG)); break;
    case 3:
        BIN(M_DPH, 1, WX, FR(0), FC(FC_FOG));
        BINo(M_MAX, O_FOG, WX, FRc(1, 0), fp_neg(FRc(1, 0)));
        break;
    case 6: MOVo(O_FOG, WX, FVc(5, 0)); break;
    default: MOVo(O_FOG, WX, FVc(4, 3)); break;
    }
    if (p->mal) {
        return false;
    }
    p->w[4 * p->n - 1] |= 1; /* la última */
    return true;
}

/* Las constantes para ese programa (192 de 4). */
static void ff_consts(const FfState *f, const FfKey *k, const float *vpoff, float (*c)[4])
{
    static const float uno[4] = {0, 1, 0.5f, 2};
    memcpy(c[FC_COMP], f->comp, 64);
    memcpy(c[FC_MV], f->mv, sizeof(f->mv));
    for (int b = 0; b < 4; b++) {
        memcpy(c[FC_IMV + 3 * b], f->imv[b], 48);
    }
    memcpy(c[FC_TEXM], f->texm, sizeof(f->texm));
    memcpy(c[FC_PLANE], f->plane, sizeof(f->plane));
    memcpy(c[FC_FOG], f->fog_plane, 16);
    memcpy(c[FC_EYE], f->eye, 12);
    c[FC_EYE][3] = 1e-19f;
    memcpy(c[FC_VPOFF], vpoff, 16);
    memcpy(c[FC_SCENE], f->scene, 12);
    c[FC_SCENE][3] = f->mat_alpha;
    memcpy(c[FC_EMIS], f->emis, 12);
    float pot = f->spec_p[2] - 2 * f->spec_p[0];
    c[FC_EMIS][3] = pot >= 1 && pot <= 256 ? pot : 16;
    memcpy(c[FC_K], uno, 16);
    if (!k->lighting) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        const FfLight *l = &f->light[i];
        unsigned tipo = k->lmask >> (2 * i) & 3;
        float(*o)[4] = c + FC_LUZ + FC_LUZ_N * i;
        if (!tipo) {
            continue;
        }
        memcpy(o[0], l->amb, 12), o[0][3] = l->range;
        memcpy(o[1], l->dif, 12), o[1][3] = 0;
        memcpy(o[2], l->spe, 12), o[2][3] = 0;
        o[3][3] = o[5][3] = 0;
        if (tipo == 1) {
            memcpy(o[3], l->dir, 12), memcpy(o[4], l->half, 12), o[4][3] = 0;
            ff_norm(o[3]), ff_norm(o[4]);
            for (int j = 0; j < 3; j++) {
                c[FC_SCENE][j] += l->amb[j];
            }
        } else {
            memcpy(o[3], l->pos, 12);
            memcpy(o[4], l->spot, 16);
            if (ff_dot3(l->spot, l->spot) <= 0) {
                o[4][3] = 1; /* sin dirección: llega a todos lados */
            }
            memcpy(o[5], l->att, 12);
            if (l->att[0] <= 0 && l->att[1] <= 0 && l->att[2] <= 0) {
                o[5][0] = 1, o[5][1] = o[5][2] = 0;
            }
        }
    }
}

#endif
