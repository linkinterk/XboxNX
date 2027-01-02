/* XboxNX v0.20.51 — ver resauto.h. SPDX-License-Identifier: GPL-3.0-or-later */
#include "resauto.h"

static double puntos(int paso, bool ancha)
{
    float x, y;
    res_escala(paso, ancha, &x, &y);
    return (double)x * y;
}

static void va(ResAuto *a, int paso, uint64_t ahora)
{
    a->paso = paso;
    a->desde = ahora;
    a->mal = a->bien = 0;
    a->cambios++;
}

/* no aguantó: baja, y ese paso no se prueba en un rato */
static void baja(ResAuto *a, unsigned n, bool ancha, uint64_t ahora)
{
    int p = a->paso, q = p;
    unsigned v = a->veces[p] < 4 ? a->veces[p] : 4;
    a->veto[p] = ahora + (20000ull << v);
    a->veces[p]++;
    while (n-- && q > 0) {
        double de = puntos(q, ancha);
        do {
            q--;
        } while (q > 0 && puntos(q, ancha) >= de); /* a 4:3 los dos primeros son iguales */
    }
    a->mira = 0;
    va(a, q, ahora);
}

int res_auto(ResAuto *a, uint64_t ahora, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool ancha, int max)
{
    const uint64_t dt = ahora - a->t;
    if (a->t && dt < 1000) {
        return a->paso;
    }
    const uint32_t n = gpu_n - a->gpu_n;
    const double g = n ? (double)(gpu_ns - a->gpu_ns) / 1e6 / n : 0, f = dt ? (double)(flips - a->flips) * 1000.0 / (double)dt : 0;
    const bool vale = a->t && dt < 3000 && n >= 8 && g > 0 && f >= 8; /* no en las cargas, ni al volver de una pausa */
    a->t = ahora, a->gpu_ns = gpu_ns, a->gpu_n = gpu_n, a->flips = flips;
    if (a->paso > max) { /* se sacó de la base */
        a->mira = 0;
        va(a, max, ahora);
        return a->paso;
    }
    if (!vale) {
        a->mal = a->bien = a->mira = 0;
        return a->paso;
    }
    /* un juego lento por el procesador: que la gráfica dé para 30 */
    const double dura = 1000.0 / f < 33.4 ? 1000.0 / f : 33.4;
    a->ms = g, a->dura = dura;
    if (ahora - a->desde > 90000) {
        a->veces[a->paso] = 0;
    }
    a->mal = g > dura * 0.88 ? a->mal + 1 : 0;
    if (a->paso && a->mal >= 2) {
        baja(a, g > dura * 1.4 ? 2 : 1, ancha, ahora);
        return a->paso;
    }
    if (a->mira) { /* recién subió: ¿el juego va igual? (la memoria es de los dos) */
        a->fps_suma += f;
        if (!--a->mira && a->fps_suma / 3 < a->fps_antes * 0.88 && g > dura * 0.5) {
            baja(a, 1, ancha, ahora);
            return a->paso;
        }
    }
    int sube = a->paso;
    for (int s = a->paso + 1; s <= max && s < RES_N; s++) {
        if (ahora >= a->veto[s] && g * puntos(s, ancha) / puntos(a->paso, ancha) < dura * (s > RES_PANTALLA(max) ? 0.5 : 0.75)) {
            sube = s;
        }
    }
    a->bien = sube > a->paso ? a->bien + 1 : 0;
    if (a->bien >= 4) {
        a->fps_antes = f, a->fps_suma = 0;
        va(a, sube, ahora);
        a->mira = 3;
    }
    return a->paso;
}

bool lim_auto(LimAuto *a, uint64_t ahora, uint64_t juego_ns, uint64_t libre_ns, unsigned flips)
{
    const uint64_t dt = ahora - a->t;
    if (a->t && dt < 1000) {
        return a->en30;
    }
    const bool vale = a->t && dt < 3000 && juego_ns >= a->juego_ns && flips - a->flips >= 8; /* ni cargas ni pausas */
    const double vel = vale ? (double)(juego_ns - a->juego_ns) / 1e6 / (double)dt : 0;
    const double libre = vale ? (double)(libre_ns - a->libre_ns) / 1e6 / (double)dt : 0;
    const double f = vale ? (double)(flips - a->flips) * 1000.0 / (double)dt : 0;
    a->t = ahora, a->juego_ns = juego_ns, a->libre_ns = libre_ns, a->flips = flips;
    if (!vale) {
        a->mal = a->bien = 0;
        return a->en30;
    }
    if (!a->en30) {
        if (ahora - a->desde > 300000) {
            a->espera = 0; /* aguantó cinco minutos */
        }
        a->mal = vel < 0.96 && f > 33 ? a->mal + 1 : 0;
        if (a->mal >= 2) {
            a->en30 = true;
            a->espera = a->espera ? (a->espera < 120000 ? a->espera * 2 : 240000) : 30000;
            a->desde = ahora, a->mal = a->bien = 0, a->cambios++;
        }
    } else {
        a->bien = vel > 0.97 && libre > 0.6 ? a->bien + 1 : 0; /* un cuadro en menos de 13 ms */
        if (a->bien >= 5 && ahora - a->desde > a->espera) {
            a->en30 = false;
            a->desde = ahora, a->mal = a->bien = 0, a->cambios++;
        }
    }
    return a->en30;
}

bool det_auto(DetAuto *a, uint64_t ahora, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool puede_bajar)
{
    const uint64_t dt = ahora - a->t;
    if (a->t && dt < 1000) {
        return !a->apagado;
    }
    const uint32_t n = gpu_n - a->gpu_n;
    const double g = n ? (double)(gpu_ns - a->gpu_ns) / 1e6 / n : 0, f = dt ? (double)(flips - a->flips) * 1000.0 / (double)dt : 0;
    const bool vale = a->t && dt < 3000 && n >= 8 && g > 0 && f >= 8;
    a->t = ahora, a->gpu_ns = gpu_ns, a->gpu_n = gpu_n, a->flips = flips;
    if (!vale) {
        a->mal = a->bien = 0;
        return !a->apagado;
    }
    const double dura = 1000.0 / f < 33.4 ? 1000.0 / f : 33.4;
    if (!a->apagado) {
        if (ahora - a->desde > 300000) {
            a->espera = 0;
        }
        a->mal = g > dura * 0.9 && !puede_bajar ? a->mal + 1 : 0;
        if (a->mal >= 3) {
            a->apagado = true;
            a->espera = a->espera ? (a->espera < 300000 ? a->espera * 2 : 480000) : 60000;
            a->desde = ahora, a->mal = a->bien = 0, a->cambios++;
        }
    } else {
        a->bien = g < dura * 0.6 ? a->bien + 1 : 0;
        if (a->bien >= 4 && ahora - a->desde > a->espera) {
            a->apagado = false;
            a->desde = ahora, a->mal = a->bien = 0, a->cambios++;
        }
    }
    return !a->apagado;
}

int reloj_auto(RelojAuto *a, uint64_t ahora, uint64_t juego, uint64_t libre, const unsigned *mhz, int n)
{
    if (!a->listo) {
        a->listo = true;
        a->nivel = n - 1;
        a->espera = 10000;
        a->desde = ahora;
        a->t = 0;
    }
    const uint64_t dt = ahora - a->t;
    if (a->t && dt < 250) {
        return a->nivel;
    }
    const bool vale = a->t && dt < 2000 && juego > a->juego_ns && libre >= a->libre_ns;
    const double vel = vale ? (double)(juego - a->juego_ns) / 1e6 / (double)dt : 0;
    const double uso = vale ? 1 - (double)(libre - a->libre_ns) / 1e6 / (double)dt : 0;
    a->t = ahora, a->juego_ns = juego, a->libre_ns = libre;
    if (!vale) { /* en pausa, o recién empieza */
        a->mal = a->bien = 0;
        return a->nivel;
    }
    a->mal = uso > 0.88 || vel < 0.97 ? a->mal + 1 : 0;
    if (a->nivel < n - 1 && (a->mal >= 2 || uso > 0.97 || vel < 0.9)) {
        a->nivel = n - 1;
        a->cambios++;
        a->espera = a->espera < 120000 ? a->espera * 2 : 240000;
        a->desde = ahora, a->mal = a->bien = 0;
        return a->nivel;
    }
    if (ahora - a->desde > 180000 && a->espera > 10000) {
        a->espera = 10000;
    }
    const bool cabe = a->nivel > 0 && !a->mal && uso * mhz[a->nivel] / mhz[a->nivel - 1] < 0.72;
    /* para el primero, lo que toca esperar; los que siguen, solo los 3 segundos */
    a->bien = cabe && (a->nivel < n - 1 || ahora - a->desde > a->espera) ? a->bien + 1 : 0;
    if (a->bien >= 12) {
        a->nivel--;
        a->bien = 0;
        a->cambios++;
    }
    return a->nivel;
}

int reloj_gpu(RelojGpu *a, uint64_t ahora, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool tope, const unsigned *mhz, int n)
{
    if (!a->listo || a->nivel >= n) {
        a->listo = true;
        a->nivel = n - 1;
        a->espera = 4000;
        a->desde = ahora;
        a->t = 0;
    }
    const uint64_t dt = ahora - a->t;
    if (a->t && dt < 1000) {
        return a->nivel;
    }
    const uint32_t c = gpu_n - a->gpu_n;
    const double g = c ? (double)(gpu_ns - a->gpu_ns) / 1e6 / c : 0, f = dt ? (double)(flips - a->flips) * 1000.0 / (double)dt : 0;
    const bool vale = a->t && dt < 3000 && c >= 8 && g > 0 && f >= 8; /* ni cargas ni pausas: se queda */
    a->t = ahora, a->gpu_ns = gpu_ns, a->gpu_n = gpu_n, a->flips = flips;
    if (!vale) {
        a->bien = 0;
        return a->nivel;
    }
    const double dura = 1000.0 / f < 33.4 ? 1000.0 / f : 33.4;
    if (a->nivel < n - 1 && (!tope || g > dura * 0.75)) {
        a->nivel = n - 1;
        a->cambios++;
        a->espera = a->espera < 60000 ? a->espera * 2 : 120000;
        a->desde = ahora, a->bien = 0;
        return a->nivel;
    }
    if (ahora - a->desde > 180000 && a->espera > 4000) {
        a->espera = 4000;
    }
    const bool cabe = a->nivel > 0 && tope && g * mhz[a->nivel] / mhz[a->nivel - 1] < dura * 0.6;
    a->bien = cabe && (a->nivel < n - 1 || ahora - a->desde > a->espera) ? a->bien + 1 : 0;
    if (a->bien >= 3) {
        a->nivel--;
        a->bien = 0;
        a->cambios++;
    }
    return a->nivel;
}
