/* XboxNX v0.20.28 — agacharse caminando en Halo 2. SPDX-License-Identifier: GPL-3.0-or-later */
#include "agacha.h"

/* El juego empieza a contar desde 9000 de 32767, y su límite es la mitad de lo que
 * queda: ~20900. Por debajo de esto se agacha solo, y no hace falta tocarlo. */
#define LIBRE 16000
/* El juego lee el control una vez por cuadro, y el dato le llega unos ms después
 * (el USB): con dos cuadros mostrados, y un cuadro y medio de tiempo, cabe al
 * menos una lectura. El tope, por si no está mostrando cuadros. */
#define CUADROS 2u
#define DURA_MIN 16000000u
#define DURA_MAX 80000000u
#define MAX_NS 200000000u

bool agacha_tick(Agacha *a, bool l3, int x, int y, uint32_t cuadros, uint64_t ns)
{
    if (cuadros != a->c_ult) {
        uint64_t d = a->ns_ult ? (ns - a->ns_ult) / (cuadros - a->c_ult) : DURA_MAX;
        a->dura = d < DURA_MIN ? DURA_MIN : d > DURA_MAX ? DURA_MAX : d;
        a->c_ult = cuadros;
        a->ns_ult = ns;
    }
    if (l3 && !a->antes && (int64_t)x * x + (int64_t)y * y > (int64_t)LIBRE * LIBRE) {
        a->quieto = true;
        a->cuadros = cuadros;
        a->ns = ns;
    }
    a->antes = l3;
    if (a->quieto) {
        uint64_t van = ns - a->ns;
        if (!l3 || van > MAX_NS || (cuadros - a->cuadros >= CUADROS && van >= a->dura * 3 / 2)) {
            a->quieto = false;
        }
    }
    return a->quieto;
}
