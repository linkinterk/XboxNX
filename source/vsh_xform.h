/* XboxNX — un vértice por el vertex program, en la CPU (nv2a_sw.c, y gpu_vk.c
 * mientras el shader del programa se compila). */
#ifndef XBOXNX_VSH_XFORM_H
#define XBOXNX_VSH_XFORM_H

#include <math.h>
#include <string.h>

#include "vsh/nv2a_vsh_emulator.h"

/* in: v0..v15; o: pos[4], oD0[4], oD1[4], oT0..3[16], oFog (GPU_VERT_FLOATS) */
static inline void vsh_xform(const Nv2aVshProgram *prog, float *consts, const float in[16][4], float o[29])
{
    /* el estado a mano: las constantes son las del GPU, sin copiarlas */
    float inr[16 * 4], out[13 * 4], tmp[12 * 4], a0[4];
    memcpy(inr, in, sizeof(inr));
    memset(out, 0, sizeof(out));
    memset(tmp, 0, sizeof(tmp));
    memset(a0, 0, sizeof(a0));
    for (int r = 0; r < 13; r++) {
        out[r * 4 + 3] = 1.0f;
    }
    out[3 * 4] = NAN; /* para saber si escribió oD0 */
    Nv2aVshExecutionState st = {inr, out, tmp, consts, a0, NULL};
    nv2a_vsh_emu_execute(&st, prog);
    memcpy(o, out, 16);
    if (isnan(out[3 * 4])) {
        o[4] = o[5] = o[6] = o[7] = 1;
    } else {
        memcpy(o + 4, out + 3 * 4, 16);
    }
    memcpy(o + 8, out + 4 * 4, 16);
    memcpy(o + 12, out + 9 * 4, 64);
    o[28] = out[5 * 4];
}

#endif
