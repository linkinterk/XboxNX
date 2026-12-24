/* XboxNX v0.20.9 — la "función fija" del NV2A: los vértices sin vertex
 * program (menús, el actualizador de Xbox Live, muchos juegos de los
 * primeros años). Los transforma la CPU: posición con las matrices y la
 * mezcla de huesos, luces, coordenadas de textura generadas y niebla. Lo que
 * hace cada registro es lo que documentan xemu (GPL-2.0+) y nouveau.
 * Aproximado: la curva del brillo especular. Sin luz de atrás (dos caras). */
#ifndef XBOXNX_NV2A_FF_H
#define XBOXNX_NV2A_FF_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct FfLight {
    float amb[3], dif[3], spe[3], range, half[3], dir[3], fall[3], spot[4], pos[3], att[3];
} FfLight; /* en el orden de sus registros */
_Static_assert(sizeof(FfLight) == 0x74, "FfLight: los registros 0x1000 + 0x80 * n");

typedef struct FfState {
    float mv[4][16], imv[4][16], comp[16], texm[4][16], plane[4][16];
    float fog_plane[4], spec_p[6], scene[3], eye[4], emis[3], mat_alpha;
    FfLight light[8];
    uint32_t color_mat, lighting, skin, norm, lmask, texgen[4][4], texm_on[4];
} FfState;

/* Un registro de la función fija; false: no es de aquí. */
static bool ff_method(FfState *f, uint32_t m, uint32_t v)
{
    float x;
    memcpy(&x, &v, 4);
    switch (m) {
    case 0x0298: f->color_mat = v; return true;
    case 0x0314: f->lighting = v & 1; return true;
    case 0x0328: f->skin = v; return true;
    case 0x03A4: f->norm = v & 1; return true;
    case 0x03B4: f->mat_alpha = x; return true;
    case 0x03BC: f->lmask = v; return true;
    default: break;
    }
    uint32_t i;
    if (m >= 0x1000 && m < 0x1400) {
        i = (m - 0x1000) & 0x7F;
        if (i < sizeof(FfLight)) {
            memcpy((char *)&f->light[(m - 0x1000) >> 7] + i, &x, 4);
        }
        return true;
    }
#define FF_R(base, n, dst) if (m >= (base) && m < (base) + 4u * (n)) { i = (m - (base)) / 4; (dst)[i] = x; return true; }
    FF_R(0x0480, 64, f->mv[0])
    FF_R(0x0580, 64, f->imv[0])
    FF_R(0x0680, 16, f->comp)
    FF_R(0x06C0, 64, f->texm[0])
    FF_R(0x0840, 64, f->plane[0])
    FF_R(0x09D0, 4, f->fog_plane)
    FF_R(0x09E0, 6, f->spec_p)
    FF_R(0x0A10, 3, f->scene)
    FF_R(0x0A50, 4, f->eye)
    FF_R(0x03A8, 3, f->emis)
#undef FF_R
    if (m >= 0x03C0 && m < 0x0400) {
        i = (m - 0x03C0) / 4;
        f->texgen[i / 4][i % 4] = v;
        return true;
    }
    if (m >= 0x0420 && m < 0x0430) {
        f->texm_on[(m - 0x0420) / 4] = v & 1;
        return true;
    }
    return false;
}

static inline float ff_dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline float ff_dot4(const float *a, const float *b) { return ff_dot3(a, b) + a[3] * b[3]; }
static inline void ff_mul(const float m[16], const float *v, float *o)
{
    float r[4] = {ff_dot4(m, v), ff_dot4(m + 4, v), ff_dot4(m + 8, v), ff_dot4(m + 12, v)};
    memcpy(o, r, sizeof(r));
}
static inline void ff_norm(float *v)
{
    float l = sqrtf(ff_dot3(v, v));
    if (l > 0) {
        v[0] /= l, v[1] /= l, v[2] /= l;
    }
}
static inline float ff_sat(float x) { return x > 0 ? (x < 1 ? x : 1) : 0; }

typedef struct FfOut {
    float *pos, *d0, *d1, *tex[4], *fog;
} FfOut;

static void ff_vertex(const FfState *f, const float *vpoff, uint32_t light_ctl, uint32_t fog_gen, const float in[16][4],
                      const FfOut *o)
{
    float p[4], n[3], w[4] = {1, 0, 0, 0};
    const float *obj = in[0];
    unsigned bones = 1;
    if (f->skin && f->skin <= 6) {
        /* 1/2: dos matrices, 3/4: tres, 5/6: cuatro; las impares calculan el último peso */
        bones = 2 + (f->skin - 1) / 2;
        float rest = 1;
        for (unsigned b = 0; b < bones; b++) {
            w[b] = (f->skin & 1) && b == bones - 1 ? rest : in[1][b];
            rest -= w[b];
        }
    }
    memset(p, 0, sizeof(p)), memset(n, 0, sizeof(n));
    for (unsigned b = 0; b < bones; b++) {
        float t[4];
        ff_mul(f->mv[b], obj, t);
        for (int c = 0; c < 4; c++) {
            p[c] += t[c] * w[b];
        }
        for (int c = 0; c < 3; c++) {
            n[c] += ff_dot3(f->imv[b] + 4 * c, in[2]) * w[b];
        }
    }
    if (f->norm) {
        ff_norm(n);
    }
    /* la posición: la compuesta ya trae la vista (salvo con huesos) y la escala de la pantalla */
    float c[4];
    ff_mul(f->comp, f->skin ? p : obj, c);
    if (fabsf(c[3]) < 5.421011e-20f) {
        c[3] = c[3] < 0 ? -5.421011e-20f : 5.421011e-20f;
    }
    for (int k = 0; k < 3; k++) {
        o->pos[k] = c[k] / c[3] + vpoff[k];
    }
    o->pos[3] = c[3];

    const float *vd = in[3], *vs = in[4];
    memcpy(o->d0, vd, 16), memcpy(o->d1, vs, 16);
    if (f->lighting) {
        static const float one[4] = {1, 1, 1, 1};
#define FF_SRC(sh) (((f->color_mat >> (sh)) & 3) == 1 ? vd : ((f->color_mat >> (sh)) & 3) == 2 ? vs : one)
        const float *em = FF_SRC(0), *am = FF_SRC(2), *dm = FF_SRC(4), *sm = FF_SRC(6);
#undef FF_SRC
        float d[3], s[3] = {0, 0, 0};
        for (int k = 0; k < 3; k++) {
            d[k] = f->scene[k] * am[k] + f->emis[k] * em[k];
        }
        float power = f->spec_p[2] - 2 * f->spec_p[0];
        power = power >= 1 && power <= 256 ? power : 16;
        for (int i = 0; i < 8; i++) {
            const FfLight *l = &f->light[i];
            unsigned type = (f->lmask >> (2 * i)) & 3;
            if (!type) {
                continue;
            }
            float dir[3], half[3], a = 1;
            if (type == 1) {
                memcpy(dir, l->dir, sizeof(dir)), memcpy(half, l->half, sizeof(half));
                ff_norm(dir);
            } else {
                float ew = p[3] != 0 ? p[3] : 1;
                for (int k = 0; k < 3; k++) {
                    dir[k] = l->pos[k] - p[k] / ew;
                }
                float dist = sqrtf(ff_dot3(dir, dir));
                if (dist > l->range) {
                    continue;
                }
                ff_norm(dir);
                float q = l->att[0] + l->att[1] * dist + l->att[2] * dist * dist;
                a = q > 0 ? 1 / q : 1;
                float ey[3] = {f->eye[0] - p[0] / ew, f->eye[1] - p[1] / ew, f->eye[2] - p[2] / ew};
                ff_norm(ey);
                half[0] = dir[0] + ey[0], half[1] = dir[1] + ey[1], half[2] = dir[2] + ey[2];
                if (type == 3) { /* foco: spot trae la dirección escalada y el borde en w */
                    float len = sqrtf(ff_dot3(l->spot, l->spot)), t = ff_dot3(l->spot, dir) + l->spot[3];
                    if (len > 0) {
                        a *= ff_sat(t);
                    }
                }
            }
            ff_norm(half);
            float nl = ff_dot3(n, dir), nh = ff_dot3(n, half);
            float pf = nl > 0 && nh > 0 ? powf(nh, power) : 0;
            nl = nl > 0 ? nl : 0;
            for (int k = 0; k < 3; k++) {
                d[k] += a * (l->amb[k] * am[k] + nl * l->dif[k] * dm[k]);
                s[k] += a * pf * l->spe[k] * sm[k];
            }
        }
        for (int k = 0; k < 3; k++) {
            o->d0[k] = d[k] + (light_ctl & 1 ? 0 : s[k]);
            o->d1[k] = light_ctl & 1 ? s[k] : 0;
        }
        o->d0[3] = dm == one ? f->mat_alpha : dm[3];
    }
    for (int k = 0; k < 4; k++) {
        o->d0[k] = ff_sat(o->d0[k]), o->d1[k] = ff_sat(o->d1[k]);
    }

    for (int s = 0; s < 4; s++) {
        float t[4];
        memcpy(t, in[9 + s], sizeof(t));
        float r[3] = {0, 0, 0};
        for (int k = 0; k < 4; k++) {
            uint32_t g = f->texgen[s][k];
            const float *pl = f->plane[s] + 4 * k;
            if ((g == 0x2402 || g == 0x8512) && r[0] == 0 && r[1] == 0 && r[2] == 0) {
                float u[3] = {p[0], p[1], p[2]};
                ff_norm(u);
                float q = 2 * ff_dot3(u, n);
                r[0] = u[0] - q * n[0], r[1] = u[1] - q * n[1], r[2] = u[2] - q * n[2];
            }
            if (g == 0x2400) {
                t[k] = ff_dot4(pl, p);
            } else if (g == 0x2401) {
                t[k] = ff_dot4(pl, obj);
            } else if (g == 0x2402 && k < 2) {
                float q = 2 * sqrtf(r[0] * r[0] + r[1] * r[1] + (r[2] + 1) * (r[2] + 1));
                t[k] = q > 0 ? r[k] / q + 0.5f : 0.5f;
            } else if (g == 0x8512 && k < 3) {
                t[k] = r[k];
            } else if (g == 0x8511 && k < 3) {
                t[k] = n[k];
            }
        }
        if (f->texm_on[s]) {
            ff_mul(f->texm[s], t, t);
        }
        memcpy(o->tex[s], t, sizeof(t));
    }
    switch (fog_gen) {
    case 1: *o->fog = sqrtf(ff_dot3(p, p)); break;
    case 2: *o->fog = ff_dot3(f->fog_plane, p) + f->fog_plane[3]; break;
    case 3: *o->fog = fabsf(ff_dot3(f->fog_plane, p) + f->fog_plane[3]); break;
    case 6: *o->fog = in[5][0]; break;
    default: *o->fog = vs[3]; break;
    }
}

#endif
