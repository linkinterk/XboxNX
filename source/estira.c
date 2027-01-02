/* XboxNX v0.20.29 — ver estira.h. SPDX-License-Identifier: GPL-3.0-or-later */
#include "estira.h"

#include <math.h>
#include <string.h>

#define MEZ 240         /* lo que dura un empalme: 5 ms; siempre quedan guardadas para poder hacerlo */
#define PMIN 120        /* el ciclo más corto que se repite: 2,5 ms (400 Hz) */
#define PMAX 1200       /* el más largo: 25 ms (40 Hz) */
#define ANTES 240       /* lo ya oído que también se compara */
#define ATRAS (PMAX + ANTES + 8) /* lo ya oído que se guarda */
#define POCO 600u       /* si lo mínimo guardado baja de esto (12 ms), se repite */
#define ARRANCA 1680u   /* después de un silencio, se junta esto (35 ms) */
/* v0.20.51: cuánto se quiere tener guardado (lo mínimo de 128 ms). Un juego que va
 * bien, 20 ms. Los atrasos de un juego vienen en tandas (en Burnout Revenge, varios
 * cuadros seguidos de 25 ms): cada vez que casi se acaba se guarda más, para que la
 * próxima tanda quepa, y si no vuelve a pasar se va soltando. */
#define META_MIN 960.f  /* 20 ms */
#define META_MAX 5280.f /* 110 ms */
#define META_MAS 960.f  /* lo que sube cada vez */
#define META_BAJA 0.16f /* lo que baja en cada tramo: 20 ms en medio minuto */
#define CAMBIO 480u     /* a 10 ms de lo que se quiere, ya va a lo máximo: 3,5 % más despacio */
#define SOBRA 1200u     /* 25 ms de más: más rápido, hasta 2 % */
#define SALTA 2400u     /* 50 ms de más: se salta */
#define PARADO 4800u    /* repitiendo lo último, sin que llegue nada (0,1 s): se va apagando */

/* Lo que se puede tocar sin quedarse sin con qué empalmar. */
static unsigned guardado(const Estira *e) { return e->wr - e->rd > MEZ ? e->wr - e->rd - MEZ : 0; }

unsigned estira_queda(const Estira *e) { return guardado(e); }

void estira_nuevo(Estira *e)
{
    memset(e, 0, sizeof(*e));
    e->espera = true;
    e->vel = 1;
    e->meta = META_MIN;
}

unsigned estira_cabe(Estira *e)
{
    if (e->rd > ATRAS + 4096u) { /* lo ya oído, fuera del principio */
        unsigned q = e->rd - ATRAS;
        memmove(e->x, e->x[q], (e->wr - q) * sizeof(e->x[0]));
        e->wr -= q, e->rd -= q;
    }
    return EST_CAP - e->wr;
}

int16_t *estira_donde(Estira *e) { return e->x[e->wr]; }

void estira_puso(Estira *e, unsigned n)
{
    e->wr += n;
    e->seguido = n ? 0 : e->seguido;
}

static float parecido(const Estira *e, int a, int b, int n, int paso)
{
    float ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < n; i += paso) {
        float p = (float)(e->x[a + i][0] + e->x[a + i][1]), q = (float)(e->x[b + i][0] + e->x[b + i][1]);
        ab += p * q, aa += p * p, bb += q * q;
    }
    float d = sqrtf(aa * bb);
    return d < 1e4f * (float)(n / paso) ? 1.0f : ab / d; /* casi silencio: cualquiera sirve */
}

/* El mejor salto desde rd: hacia atrás (signo -1) o adelante (1); 0 si no cabe. */
static int busca(const Estira *e, int signo, int pmax, float *ro)
{
    int a = (int)e->rd - ANTES, n = ANTES + MEZ;
    if (a < 0) {
        n += a, a = 0;
    }
    if (signo < 0 && pmax > a) {
        pmax = a;
    }
    if (signo > 0 && pmax > (int)e->wr - (int)e->rd - MEZ) {
        pmax = (int)e->wr - (int)e->rd - MEZ;
    }
    if (pmax < PMIN) {
        return 0;
    }
    float mejor = -9, r;
    int mp = 0;
    for (int p = PMIN; p <= pmax; p += 4) {
        r = parecido(e, a, a + signo * p, n, 6) + 0.2f * (float)p / (float)PMAX; /* entre iguales, el largo: menos empalmes */
        if (r > mejor) {
            mejor = r, mp = p;
        }
    }
    int c = mp;
    mejor = -9;
    for (int p = c - 4 < PMIN ? PMIN : c - 4; p <= c + 4 && p <= pmax; p++) {
        r = parecido(e, a, a + signo * p, n, 1);
        if (r > mejor) {
            mejor = r, mp = p;
        }
    }
    *ro = mejor;
    return signo * mp;
}

static void empalma(Estira *e, int salto, float ro)
{
    e->salto = salto;
    e->mezcla = MEZ;
    e->ro = ro < 0 ? 0 : ro > 1 ? 1 : ro;
    e->empalmes++;
    if (salto < 0) {
        e->repetidas += (uint64_t)-salto;
        e->seguido += (unsigned)-salto;
    } else {
        e->saltadas += (uint64_t)salto;
    }
}

/* v0.20.50: a qué velocidad tocar con m guardadas; cambia de a poco (el 3,5 % en 0,25 s) */
static void ritmo(Estira *e, unsigned m)
{
    float t = 1, falta = e->meta - (float)m;
    if (falta > 0) {
        t = 1 - 0.035f * (falta < CAMBIO ? falta / CAMBIO : 1);
    } else if (-falta > SOBRA) {
        t = 1 + 0.02f * (-falta < SALTA ? (-falta - SOBRA) / (SALTA - SOBRA) : 1);
    }
    t = fabsf(t - 1) < 1e-3f ? 1 : t;
    float d = t - e->vel;
    e->vel += d > 7e-4f ? 7e-4f : d < -7e-4f ? -7e-4f : d;
    e->cerca = t == 1 && fabsf(e->vel - 1) < 5e-4f;
    if (e->cerca) {
        e->vel = e->fr != 0 ? 0.9996f : 1;
    }
}

/* Entre las muestras i e i + 1 (cúbica) */
static inline float entre(const Estira *e, unsigned i, float f, int h)
{
    float a = (float)e->x[i ? i - 1 : 0][h], b = (float)e->x[i][h], c = (float)e->x[i + 1][h], d = (float)e->x[i + 2][h];
    return b + 0.5f * f * (c - a + f * (2 * a - 5 * b + 4 * c - d + f * (3 * (b - c) + d - a)));
}

static inline int16_t corto(float v) { return (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int)lrintf(v)); }

/* ¿Hace falta repetir o saltar un ciclo? */
static void decide(Estira *e)
{
    unsigned g = guardado(e), m = g;
    e->niv[e->ni] = g;
    e->ni = (e->ni + 1) % EST_NIV;
    for (unsigned i = 0; i < EST_NIV; i++) {
        m = e->niv[i] < m ? e->niv[i] : m;
    }
    if (e->calma) {
        e->calma--;
    } else if (m < POCO) { /* casi se acaba: la próxima, con más (una vez por tanda) */
        e->meta = e->meta + META_MAS < META_MAX ? e->meta + META_MAS : META_MAX;
        e->calma = 2 * EST_NIV;
    } else {
        e->meta = e->meta - META_BAJA > META_MIN ? e->meta - META_BAJA : META_MIN;
    }
    ritmo(e, m);
    const unsigned mucho = (unsigned)e->meta + SALTA;
    int s = 0;
    float ro = 0, pide;
    if (m < POCO) {
        /* con tiempo se espera un buen lugar; si apura, cualquiera */
        pide = 0.92f - 0.9f * (float)(POCO - m) / (float)POCO;
        s = busca(e, -1, PMAX, &ro);
    } else if (m > mucho) {
        pide = m > mucho * 2 ? 0 : 0.92f - 0.6f * (float)(m - mucho) / (float)mucho;
        s = busca(e, 1, m - POCO > PMAX ? PMAX : (int)(m - POCO), &ro);
    }
    if (s && ro >= pide) {
        empalma(e, s, ro);
        for (unsigned i = 0; i < EST_NIV; i++) { /* lo guardado cambió en eso */
            int v = (int)e->niv[i] - s;
            e->niv[i] = v < 0 ? 0 : (unsigned)v;
        }
    }
}

void estira_saca(Estira *e, int16_t *out)
{
    if (e->espera) {
        memset(out, 0, EST_TRAMO * 4u);
        if (guardado(e) >= ARRANCA) {
            e->espera = false;
            e->gan = 0;
            for (unsigned i = 0; i < EST_NIV; i++) {
                e->niv[i] = guardado(e);
            }
            e->vel = 1, e->fr = 0;
        }
        return;
    }
    if (!e->mezcla) {
        decide(e);
    }
    unsigned k = 0;
    int16_t *o = out;
    while (k < EST_TRAMO) {
        if (!e->mezcla) {
            unsigned n = EST_TRAMO - k, g = guardado(e);
            if (g && (e->vel != 1 || e->fr != 0)) { /* v0.20.50: un poco más despacio o más rápido */
                for (; k < EST_TRAMO && guardado(e); k++, o += 2) {
                    o[0] = corto(entre(e, e->rd, e->fr, 0)), o[1] = corto(entre(e, e->rd, e->fr, 1));
                    e->fr += e->vel;
                    unsigned pasa = (unsigned)e->fr;
                    e->rd += pasa, e->fr -= (float)pasa;
                    e->alarga += 1.0 - (double)e->vel;
                    if (e->cerca && !pasa) { /* quedó a menos de una milésima de la siguiente */
                        e->rd++, e->fr = 0, e->vel = 1;
                        k++, o += 2;
                        break;
                    }
                }
                continue;
            }
            if (g) { /* tal cual */
                n = n < g ? n : g;
                memcpy(o, e->x[e->rd], n * 4u);
                e->rd += n, o += 2 * n, k += n;
                continue;
            }
            /* no queda: repetir lo último */
            float ro = 0;
            int s = busca(e, -1, PMAX, &ro);
            if (!s) {
                memset(o, 0, (EST_TRAMO - k) * 4u);
                e->espera = true;
                break;
            }
            empalma(e, s, ro);
            e->forzados++;
        }
        unsigned n = e->mezcla < EST_TRAMO - k ? e->mezcla : EST_TRAMO - k;
        for (unsigned i = 0; i < n; i++, o += 2) {
            float t = (float)(MEZ - e->mezcla + i + 1) / (float)(MEZ + 1);
            t = t * t * (3 - 2 * t);
            float a = 1 - t, c = 1 / sqrtf(a * a + t * t + 2 * e->ro * a * t); /* que no baje el volumen si se parecen poco */
            const unsigned p = e->rd + i, q = (unsigned)((int)(e->rd + i) + e->salto);
            for (int h = 0; h < 2; h++) {
                float x = e->fr != 0 ? entre(e, p, e->fr, h) : (float)e->x[p][h], y = e->fr != 0 ? entre(e, q, e->fr, h) : (float)e->x[q][h];
                o[h] = corto((a * x + t * y) * c);
            }
        }
        e->rd += n, k += n, e->mezcla -= n;
        if (!e->mezcla) {
            e->rd = (unsigned)((int)e->rd + e->salto);
        }
    }
    /* sin nada nuevo hace rato (el juego parado, cargando): se apaga despacio */
    float g1 = e->seguido > PARADO ? e->gan * 0.7f : e->gan + 0.25f > 1 ? 1 : e->gan + 0.25f;
    if (e->gan != 1 || g1 != 1) {
        for (unsigned i = 0; i < EST_TRAMO; i++) {
            float g = e->gan + (g1 - e->gan) * (float)i / (float)EST_TRAMO;
            out[2 * i] = (int16_t)lrintf((float)out[2 * i] * g);
            out[2 * i + 1] = (int16_t)lrintf((float)out[2 * i + 1] * g);
        }
        e->gan = g1;
        if (e->seguido > PARADO && g1 < 0.01f) {
            e->espera = true;
        }
    }
}
