/*
 * XboxNX — sacar una ISO de un .zip o de un .7z (v0.20.45).
 *
 * Todo va de corrido, sin tener nunca el archivo entero en la memoria:
 *   zip: guardado, deflate y deflate64 (el que usa Windows con más de 2 GB), y zip64
 *   7z:  LZMA, LZMA2, copiado, deflate y deflate64 (con la biblioteca LZMA SDK de
 *        Igor Pavlov, de dominio público: source/7z)
 * Se comprueba el CRC de cada archivo. Con contraseña o en partes, no.
 */
#ifndef XBOXNX_DESCOMPRIME_H
#define XBOXNX_DESCOMPRIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ArcFuente {
    void *u;
    uint64_t largo;
    bool (*lee)(void *u, uint64_t off, void *b, size_t n); /* los n bytes, o false */
} ArcFuente;

typedef struct ArcSalida {
    void *u;
    /* Un archivo de adentro: 1 se saca, 0 no interesa, -1 hasta aquí. */
    int (*quiere)(void *u, const char *nombre, uint64_t largo);
    bool (*pone)(void *u, const uint8_t *b, size_t n); /* false: hasta aquí */
    bool (*acaba)(void *u, bool bien);                 /* bien: está completo y es igual al original */
    bool (*sigue)(void *u);                            /* de vez en cuando; false: hasta aquí */
} ArcSalida;

typedef enum {
    ARC_BIEN,
    ARC_NADA,   /* no hay adentro nada que interese */
    ARC_MAL,    /* dañado, con contraseña o de una forma que no se conoce */
    ARC_PARADO  /* lo dijo la salida */
} ArcRes;

/* mal: por qué no, para la pantalla. */
ArcRes arc_saca(const ArcFuente *f, const ArcSalida *s, char *mal, size_t cap);
/* ¿Está hasta el final? (por FTP no se sabe cuánto medía) */
bool arc_completo(const ArcFuente *f);
/* .zip o .7z */
bool arc_nombre(const char *n);

#endif
