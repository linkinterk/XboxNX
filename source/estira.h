/* XboxNX v0.20.29 — el sonido cuando el juego va un poco lento. SPDX-License-Identifier: GPL-3.0-or-later
 *
 * El APU entrega el sonido al ritmo del juego, y la consola lo gasta al suyo. Si
 * el juego va al 95 %, faltan 50 ms de cada segundo. Lo que llega se copia tal
 * cual; cuando lo guardado baja, se repite una vez un ciclo de la onda (de 2,5 a
 * 25 ms, donde mejor empalma), y cuando sobra, se salta uno. Entre empalme y
 * empalme el sonido es el del juego, muestra por muestra.
 * v0.20.50: antes de empalmar, se toca un poco más despacio (hasta un 3 %; o un 2 %
 * más rápido si sobra). Con el juego al 98 % ya no hay empalmes: muchos seguidos, en
 * un motor o una canción, se oyen como una voz de robot. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define EST_TRAMO 256u      /* muestras por canal en cada llamada */
#define EST_CAP 24576u      /* lo que cabe: 0,5 s */
#define EST_NIV 24u         /* 128 ms de niveles */

typedef struct Estira {
    int16_t x[EST_CAP][2];
    unsigned wr, rd;        /* cuántas hay; la siguiente que toca */
    unsigned niv[EST_NIV], ni;
    int salto;              /* empalme en marcha: a dónde se va (rd + salto), y por dónde va */
    unsigned mezcla;
    float ro;               /* cuánto se parecen los dos lados */
    float gan;              /* 0 callado .. 1 */
    unsigned seguido;       /* lo repetido desde que llegó algo por última vez */
    bool espera;            /* callado, juntando para empezar */
    float meta;             /* v0.20.51: cuánto se quiere tener guardado; sube con cada apuro */
    unsigned calma;         /* tramos que faltan para poder subirla otra vez */
    float vel, fr;          /* v0.20.50: a qué velocidad se toca (1: tal cual) y por dónde va entre dos muestras */
    bool cerca;             /* casi tal cual: en cuanto caiga justo en una muestra, tal cual */
    double alarga;          /* las muestras de más (o de menos) que salieron por eso */
    uint64_t repetidas, saltadas, empalmes, forzados; /* para el registro */
} Estira;

void estira_nuevo(Estira *e);
/* Cuántas caben; y dónde escribirlas (después, estira_puso). */
unsigned estira_cabe(Estira *e);
int16_t *estira_donde(Estira *e);
void estira_puso(Estira *e, unsigned n);
/* v0.20.67: lo que queda por tocar sin tener que repetir nada. */
unsigned estira_queda(const Estira *e);
/* EST_TRAMO muestras estéreo. */
void estira_saca(Estira *e, int16_t *out);
