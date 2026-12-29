/*
 * XboxNX v0.20.26 — la vibración del control del Xbox en el de la Switch.
 */
#ifndef XBOXNX_VIBRA_H
#define XBOXNX_VIBRA_H

#include <stdbool.h>
#include <stdint.h>

enum { VIBRA_NO, VIBRA_SUAVE, VIBRA_NORMAL, VIBRA_FUERTE, VIBRA_N };

/* De los dos motores del Xbox (0..65535: el grande, lento, y el chico, rápido) a
 * la fuerza de las dos bandas de la Switch (0..1). */
void vibra_mapa(unsigned nivel, uint16_t grande, uint16_t chico, float *baja, float *alta);

#ifdef __SWITCH__
/* En cada vuelta de la app, con lo que pide el juego (0, 0 si no se está jugando) al
 * control del jugador (0 a 3; v0.20.60). */
void vibra_tick(unsigned jugador, unsigned nivel, uint16_t grande, uint16_t chico);
/* Un toque corto, para sentir el nivel elegido en el menú. */
void vibra_probar(void);
/* false: la vibración está apagada en los ajustes de la consola. */
bool vibra_permitida(void);
#endif

#endif
