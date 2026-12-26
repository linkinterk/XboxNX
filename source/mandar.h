/*
 * XboxNX — pasar un juego de esta Switch a otra (v0.20.38).
 *
 * La otra tiene abierta "Pasar juegos por Wi-Fi" (recibir.c): ésta hace lo
 * mismo que la página del navegador. Pregunta cuánto hay ya, compara lo último
 * que llegó, y manda la ISO por tramos; si se corta, vuelve a intentar sola y
 * sigue donde iba. Las que están en partes (juego.1.iso, juego.2.iso...) van
 * como una sola, y la otra las guarda como le sirva a su tarjeta.
 */
#ifndef XBOXNX_MANDAR_H
#define XBOXNX_MANDAR_H

#include <stdbool.h>
#include <stdint.h>

#include "recibir.h"

typedef enum { MAN_NADA, MAN_YENDO, MAN_ESPERA, MAN_LISTO, MAN_MAL, MAN_PARADO } ManEstado;

typedef struct ManInfo {
    ManEstado estado;      /* ESPERA: se cortó y se vuelve a intentar */
    char nombre[REC_NOMBRE];
    uint64_t total, hecho;
    double mbs;            /* MB por segundo */
    char nota[120];
} ManInfo;

/* Empieza a mandar la ISO ruta a la consola ip:puerto (si iba otra, primero la para). */
bool mandar_abre(const char *ruta, const char *ip, int puerto);
void mandar_info(ManInfo *o);
bool mandar_yendo(void);
/* Deja de mandar (lo que ya llegó queda guardado en la otra). */
void mandar_para(void);

/* Para las pruebas en la PC: cuánto mide cada tramo. */
void mandar_prueba(uint64_t tramo);

#endif
