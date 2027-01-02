/*
 * XboxNX — juegos en una memoria USB (v0.20.79)
 *
 * Una memoria, un disco o un lector de tarjetas en el puerto USB-C (con un
 * adaptador OTG) o en los de la base: FAT32, exFAT o NTFS, siempre solo para
 * leer. Las partidas guardadas siguen en la SD. Lo que habla con el aparato es
 * libusbhsfs (source/usbms).
 *
 * La consola, al dormir, le quita la corriente: al despertar es como si la
 * hubieran desconectado y vuelto a conectar (disc.h, XDiscUsb).
 */
#ifndef XBOXNX_MEMUSB_H
#define XBOXNX_MEMUSB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MemusbIso {
    char dir[224];   /* "ums0:/juegos" */
    char file[256];
    uint64_t size;
} MemusbIso;

void memusb_abre(void);
void memusb_cierra(void);

/* Cambia cada vez que se conecta o se quita una. */
unsigned memusb_cambios(void);
/* Cuántas particiones hay para leer. */
int memusb_n(void);
/* "exFAT, 128 GB" de la memoria de esa ruta (vacío: no es de USB). */
const char *memusb_cual(const char *ruta, char *out, size_t cap);

/* Las de XDiscUsb. */
unsigned memusb_sello(const char *ruta);
bool memusb_busca(char *ruta, size_t cap, uint64_t size);

/* Las .iso y .xiso de todas las memorias, en cualquier carpeta (hasta la
 * tercera); primero las carpetas que suenan a juegos. Devuelve cuántas. */
int memusb_isos(MemusbIso *out, int max);
/* Lo mismo bajo una carpeta cualquiera (pruebas). */
int memusb_recorre(const char *raiz, MemusbIso *out, int max);

#endif
