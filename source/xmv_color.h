/* v0.20.43. Los videos de la XDK (XMV): pasar de YUV a RGB, hecho aquí. */
#ifndef XBOXNX_XMV_COLOR_H
#define XBOXNX_XMV_COLOR_H
#include "vm.h"
#include <stdbool.h>
#include <stdint.h>

#define XMV_COLOR_ORD 0x3E0u /* int 0x3F con este número (ver VIGIA_ORD y kernel.h) */
#define XMV_COLOR_POP 0x1Cu  /* lo que saca de la pila: 7 argumentos */

/* Busca la función en el juego recién cargado y la cambia por la de aquí. Dónde
 * estaba, o 0 (el juego no la tiene, o es otra versión). */
uint32_t xmv_color_poner(Vm *vm, uint32_t base, uint32_t span);

/* Un macrobloque: 16x16 puntos. a: y, u, v, paso de y, paso de u y v, destino, paso del destino. */
void xmv_color_bloque(Vm *vm, const uint32_t a[7]);

/* Dos renglones de 16 puntos con el mismo renglón de color. */
void xmv_color_renglones(const uint8_t *y0, const uint8_t *y1, const uint8_t *u, const uint8_t *v, uint32_t *d0, uint32_t *d1);
#endif
