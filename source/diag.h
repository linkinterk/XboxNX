/*
 * XboxNX — v0.20.12: diagnostico.txt, un solo archivo para saber por qué un
 * juego no anda.
 *
 * Con cualquier juego que no sea Halo 2: lo que pide el juego y XboxNX no
 * tiene, una línea cada tanto (cuadros, dibujos, llamadas, lecturas) y el
 * estado completo cuando se detiene, cuando no muestra un cuadro nuevo en
 * 20 s, o al salir. Sin la RAM y sin datos de la cuenta.
 */
#ifndef XBOXNX_DIAG_H
#define XBOXNX_DIAG_H

#include "game.h"
#include "loader.h"
#include "runner.h"

/* Al arrancar un juego (path: el archivo; se escribe desde cero). */
void diag_start(const char *path, const char *version, const Game *g, const LoadReport *load);
/* Seguido, con el juego quieto entre dos turnos; now_ns: el reloj de verdad. */
void diag_tick(const Runner *r, uint64_t now_ns);
/* El estado completo, con el motivo (a lo más 4 por partida). */
void diag_full(const Runner *r, const char *why);
bool diag_on(void);

#endif
