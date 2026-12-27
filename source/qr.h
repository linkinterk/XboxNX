/*
 * XboxNX — un código QR para la dirección de "Pasar juegos" (v0.20.48).
 * Solo lo que hace falta: versión 2 (25x25), corrección L, bytes, hasta 32.
 */
#ifndef XBOXNX_QR_H
#define XBOXNX_QR_H

#include <stdbool.h>
#include <stdint.h>

#define QR_N 25
#define QR_MAX 32 /* bytes */

/* q[fila][columna]: true = negro. false si el texto no cabe. */
bool qr_hacer(const char *texto, bool q[QR_N][QR_N]);

#endif
