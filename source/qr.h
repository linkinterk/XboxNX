/*
 * XboxNX — códigos QR: la dirección de "Pasar juegos" (v0.20.48) y las de invitar un
 * cafecito (v0.20.63). Solo lo que hace falta: corrección L, bytes, hasta 106.
 */
#ifndef XBOXNX_QR_H
#define XBOXNX_QR_H

#include <stdbool.h>
#include <stdint.h>

#define QR_N 37 /* el lado del más grande */
#define QR_MAX 106 /* letras que caben */

/* q[fila][columna]: true = negro. El lado (25, 29, 33 o 37, el más chico que
 * alcance), o 0 si el texto no cabe. */
int qr_hacer(const char *texto, bool q[QR_N][QR_N]);

#endif
