/*
 * XboxNX — los relojes de la Switch (CPU, memoria, GPU) mientras corre la app.
 */
#ifndef XBOXNX_CLOCKS_H
#define XBOXNX_CLOCKS_H

#include <stdbool.h>

/* Sube CPU a 1785 MHz, memoria a 1600 MHz y GPU a lo de los juegos. */
void clocks_raise(void);
/* Los deja como estaban al abrir la app. */
/* v0.22.9: mirarlos y volverlos a subir si el sistema los bajó (a lo sumo una vez por segundo). */
void clocks_hold(void);
void clocks_restore(void);
/* v0.20.69: los escalones del procesador que usa el reloj automático (de menor a
 * mayor, en MHz) y cuál poner. v0.20.75: si sys-clk u Horizon OC lo tienen más alto,
 * se les pide a ellos (un valor temporal). clocks_otro: ni así baja: se deja. */
int clocks_escalones(const unsigned **mhz);
void clocks_cpu(int escalon);
bool clocks_otro(void);
/* v0.20.78: lo mismo, la gráfica (los escalones cambian en la base y en la mano) */
int clocks_escalones_gpu(const unsigned **mhz);
void clocks_gpu(int escalon);
bool clocks_otro_gpu(void);
/* "CPU 1785 MHz · memoria 1600 MHz · GPU 460 MHz" (para la pantalla) */
const char *clocks_info(void);
const char *clocks_short(void); /* v0.22.10: para la pantalla */

#endif
