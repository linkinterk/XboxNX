/* v0.20.49: la función fija como vertex program (source/nv2a_ffprog.h) da lo
 * mismo que en la CPU (source/nv2a_ff.h), con estados al azar. */
#include <stdio.h>
#include <stdlib.h>

#include "../source/nv2a_ffprog.h"
#include "../source/vsh_xform.h"

static float az(float a, float b) { return a + (b - a) * (float)rand() / (float)RAND_MAX; }
static void llena(float *p, int n, float a, float b)
{
    while (n--) *p++ = az(a, b);
}

static int cerca(const float *a, const float *b, int n, float rel, float abs_)
{
    for (int i = 0; i < n; i++) {
        float d = fabsf(a[i] - b[i]), m = fmaxf(fabsf(a[i]), fabsf(b[i]));
        if (!(d <= abs_ + rel * m)) {
            return i + 1;
        }
    }
    return 0;
}

int main(void)
{
    int mal = 0, largos = 0, maximo = 0, probados = 0;
    for (int caso = 0; caso < 40000; caso++) {
        srand((unsigned)caso);
        static FfState f;
        memset(&f, 0, sizeof(f));
        for (int m = 0; m < 4; m++) {
            llena(f.mv[m], 12, -2, 2), llena(f.imv[m], 12, -1, 1), llena(f.texm[m], 16, -2, 2), llena(f.plane[m], 16, -1, 1);
            f.mv[m][12] = f.mv[m][13] = f.mv[m][14] = 0, f.mv[m][15] = 1;
        }
        llena(f.comp, 16, -100, 100);
        llena(f.fog_plane, 4, -1, 1);
        llena(f.scene, 3, 0, 0.5f), llena(f.eye, 3, -3, 3), llena(f.emis, 3, 0, 0.3f);
        f.eye[3] = 1;
        f.mat_alpha = az(0, 1);
        f.spec_p[2] = az(1, 60);
        f.color_mat = (uint32_t)rand() & 0xFF;
        for (int i = 0; i < 8; i += 2) { /* 3 no existe */
            if ((f.color_mat >> i & 3) == 3) f.color_mat &= ~(3u << i);
        }
        f.lighting = rand() % 4 != 0;
        f.skin = rand() % 3 ? 0 : (uint32_t)rand() % 7;
        f.norm = rand() & 1;
        for (int i = 0; i < 8; i++) {
            FfLight *l = &f.light[i];
            if (rand() % 3) continue;
            f.lmask |= (1u + (uint32_t)rand() % 3) << (2 * i);
            llena(l->amb, 3, 0, 0.3f), llena(l->dif, 3, 0, 0.6f);
            if (rand() & 1) llena(l->spe, 3, 0, 0.5f);
            l->range = rand() & 1 ? 1e6f : az(1, 6);
            llena(l->half, 3, -1, 1), llena(l->dir, 3, -1, 1), llena(l->pos, 3, -5, 5);
            if (rand() % 4) llena(l->spot, 4, -1, 1);
            if (rand() % 4) llena(l->att, 3, 0, 1);
        }
        static const uint32_t gen[] = {0, 0, 0, 0x2400, 0x2401, 0x2402, 0x8512, 0x8511};
        for (int s = 0; s < 4; s++) {
            bool g = rand() % 3 == 0;
            for (int c = 0; c < 4; c++) f.texgen[s][c] = g ? gen[rand() % 8] : 0;
            f.texm_on[s] = rand() & 1;
        }
        uint32_t fog = (uint32_t)rand() % 7, ctl = (uint32_t)rand() & 1;
        float vp[4] = {320, 240, 0, 0};
        FfKey k;
        FfProg p;
        ff_key(&f, ctl, fog, 15, &k);
        if (!ff_program(&k, &p)) {
            largos++;
            continue;
        }
        probados++;
        maximo = (int)p.n > maximo ? (int)p.n : maximo;
        static float c[192][4];
        memset(c, 0, sizeof(c));
        ff_consts(&f, &k, vp, c);
        static Nv2aVshProgram pr;
        if (nv2a_vsh_parse_program(&pr, p.w, p.n) != NV2AVPR_SUCCESS) {
            printf("FALLA %d: el programa no es válido\n", caso);
            return 1;
        }
        for (int v = 0; v < 4; v++) {
            float in[16][4], o[29], q[29];
            for (int a = 0; a < 16; a++) llena(in[a], 4, 0, 1);
            llena(in[0], 3, -4, 4), in[0][3] = 1;
            llena(in[2], 3, -1, 1);
            if (caso % 50 == 0) memset(in[2], 0, 12); /* sin normales */
            float r = in[1][0] + in[1][1] + in[1][2] + in[1][3];
            for (int a = 0; a < 4; a++) in[1][a] /= r;
            memset(q, 0, sizeof(q));
            FfOut fo = {q, q + 4, q + 8, {q + 12, q + 16, q + 20, q + 24}, q + 28};
            ff_vertex(&f, vp, ctl, fog, (const float(*)[4])in, &fo);
            vsh_xform(&pr, &c[0][0], (const float(*)[4])in, o);
            for (int a = 4; a < 12; a++) o[a] = ff_sat(o[a]);
            int e[4] = {cerca(o, q, 4, 2e-3f, 2e-2f), cerca(o + 4, q + 4, 8, 0, 4e-3f), cerca(o + 12, q + 12, 16, 1e-3f, 1e-2f),
                        cerca(o + 28, q + 28, 1, 1e-3f, 1e-3f)};
            if (e[0] || e[1] || e[2] || e[3]) {
                /* cerca de w = 0 el resultado se dispara: ahí no se compara */
                if (fabsf(q[3]) < 1 && !e[1] && !e[2] && !e[3]) continue;
                if (mal++ < 12) {
                    printf("FALLA caso %d v %d: pos %d col %d tex %d niebla %d · luz %u mask %04X mat %02X hueso %u\n", caso, v, e[0], e[1], e[2],
                           e[3], f.lighting, f.lmask, f.color_mat, f.skin);
                    if (e[1]) printf("   color %g, en la CPU %g\n", o[3 + e[1]], q[3 + e[1]]);
                    if (e[2]) printf("   tex %g, en la CPU %g\n", o[11 + e[2]], q[11 + e[2]]);
                    if (e[0]) printf("   pos %g, en la CPU %g\n", o[e[0] - 1], q[e[0] - 1]);
                }
            }
        }
        nv2a_vsh_program_destroy(&pr);
    }
    printf("función fija: %d programas, %d no caben, el más largo %d; %d distintos\n", probados, largos, maximo, mal);
    printf(mal ? "MAL\n" : "todo bien\n");
    return mal != 0;
}
