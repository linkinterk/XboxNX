/*
 * XboxNX — los fondos de las pantallas (v0.20.81)
 *
 * Hechos con cuentas, sin imágenes: ondas de luz, una noche de neón y una aurora.
 * O una imagen del usuario (JPG, PNG o BMP), que se recorta a la pantalla, se
 * oscurece un poco para que se lean las letras y queda guardada ya lista.
 */
#ifndef XBOXNX_FONDO_H
#define XBOXNX_FONDO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { FONDO_LISO, FONDO_ONDAS, FONDO_NEON, FONDO_AURORA, FONDO_IMAGEN, FONDO_N } Fondo;

/* Dibuja el fondo en toda la pantalla (gfx_target). ms: cuánto lleva moviéndose.
 * aparte: detrás de una pantalla con texto: quieto y más oscuro. liso: el color. */
void fondo_dibuja(Fondo f, uint32_t ms, bool aparte, uint32_t liso);

/* Una imagen ya abierta en memoria (el archivo entero), para FONDO_IMAGEN. */
bool fondo_lee(const uint8_t *archivo, size_t n);
/* Lo mismo desde un archivo; cache: dónde queda lista para la próxima vez (o NULL). */
bool fondo_abre(const char *ruta, const char *cache);
bool fondo_hay(void);
/* ¿Es un nombre de imagen que se pueda leer? */
bool fondo_nombre(const char *n);
/* En qué altura está el horizonte de FONDO_NEON. */
#define FONDO_HORIZONTE 352

#endif
