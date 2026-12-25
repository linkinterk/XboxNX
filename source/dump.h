/*
 * XboxNX — volcado del estado para depurar: la RAM del Xbox, su tabla de
 * páginas, los hilos y las llamadas al kernel (texto) y el default.xbe.
 */
#ifndef XBOXNX_DUMP_H
#define XBOXNX_DUMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "disc.h"
#include "game.h"
#include "runner.h"

/* Escribe todo en dir (lo crea). Devuelve false si algo falló; msg dice qué. */
bool dump_state(const Runner *r, const XDisc *disc, const char *dir, char *msg, size_t n);
/* v0.20.5: solo el texto, en un archivo, con el código alrededor de donde paró y de quienes llamaron. Sin la RAM. */
bool dump_text(const Runner *r, const char *path);
void dump_text_to(const Runner *r, FILE *f); /* v0.20.12: lo mismo, en un archivo ya abierto */
/* v0.18.89: en base/<juego>_<TitleID>_<n>/ (out: la carpeta) con identificador.txt;
 * image: el archivo de la imagen. g puede ser NULL. */
bool dump_game(const Runner *r, const Game *g, const char *image, const char *base, char *out, size_t on, char *msg,
               size_t n);

#endif
