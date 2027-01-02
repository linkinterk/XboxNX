/*
 * XboxNX — lector de XDVDFS (sistema de archivos del disco de Xbox).
 *
 * Adaptado de hakuX (native/core/xdvdfs.c, GPL-3.0-or-later,
 * https://github.com/rfandango/hakuX): sin la capa de mods, sobre FILE*
 * para que funcione igual en la Switch (newlib) y en la PC (pruebas).
 */
#ifndef XBOXNX_DISC_H
#define XBOXNX_DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define XDISC_SECTOR 2048u

typedef struct XDisc {
    FILE *f;
    int fd;                /* el de f: se lee directo, sin stdio */
    /* v0.18.87: imágenes partidas (juego.1.iso + juego.2.iso..., para tarjetas
     * FAT32, que no admiten archivos de más de 4 GB): los trozos, uno tras otro */
    FILE *more[7];
    int nmore;
    uint64_t size[8];      /* de cada trozo (0: el de f) */
    uint64_t part_off;     /* donde empieza la partición del juego */
    uint32_t root_sector;
    uint32_t root_size;
    unsigned id;           /* v0.20.79: distinto en cada apertura (las carpetas guardadas) */
    /* v0.20.79: en una memoria USB (ver XDiscUsb) */
    unsigned sello;        /* el de la memoria de donde se abrió (0: no es USB) */
    bool dejado;           /* ya no se espera por ella */
    char ruta[512];
} XDisc;

/* v0.20.79: las memorias USB se quitan, y al dormir la consola se van y vuelven
 * solas: lo abierto deja de servir. Con esto, una lectura espera a que la memoria
 * esté otra vez, abre la misma ISO y sigue donde iba. Lo pone memusb.c. */
typedef struct XDiscUsb {
    /* La memoria de esa ruta, con un número distinto cada vez que se conecta; 0:
     * no es de USB o no está. */
    unsigned (*sello)(const char *ruta);
    /* La misma ISO (ruta dentro de la memoria y tamaño) en lo que esté puesto
     * ahora; cambia ruta. */
    bool (*busca)(char *ruta, size_t cap, uint64_t size);
    /* No está: se llama cada vez, duerme un rato, y false es dejarlo. */
    bool (*espera)(void);
    /* Terminó de esperar, bien o mal. */
    void (*ya)(void);
    /* Este hilo está parado hasta que otro termine de leer (y ese puede estar
     * esperando a la memoria): se llama cada tanto. */
    void (*atiende)(void);
} XDiscUsb;
void xdisc_usb(const XDiscUsb *u);
void xdisc_atiende(void);
/* Cuánto se leyó de la USB y en cuánto tiempo, la lectura más larga (sin contar las
 * esperas) y cuántas veces se abrió otra vez (usb.txt) */
typedef struct XDiscUsbCuenta {
    uint64_t lecturas, bytes, ns, ns_max;
    unsigned vueltas;
} XDiscUsbCuenta;
extern XDiscUsbCuenta xdisc_usb_cuenta;

typedef struct XDiscFile {
    uint32_t sector;
    uint32_t size;
    uint8_t attr;          /* 0x10: carpeta */
} XDiscFile;

/* Abre una XISO o un volcado completo (offsets XGD1/XGD2/XGD3); si el nombre
 * termina en .1.iso / .1.xiso, también sus trozos .2, .3... */
/* ¿Es el trozo 2 o posterior de una imagen partida? (no va en la biblioteca) */
bool xdisc_is_tail_part(const char *name);
bool xdisc_open(XDisc *d, const char *path);
/* v0.20.3: un archivo suelto, leído como si fuera un disco con solo eso */
bool xdisc_open_file(XDisc *d, const char *path, XDiscFile *out);
void xdisc_close(XDisc *d);

/* Busca "default.xbe" o "media\\x.bin" (cualquier barra, sin distinguir
 * mayúsculas). */
bool xdisc_find(const XDisc *d, const char *path, XDiscFile *out);

/* Lee len bytes en el offset off de un archivo. */
bool xdisc_read(const XDisc *d, const XDiscFile *f, uint64_t off, void *buf, size_t len);

/* v0.18.69 (la caché de lecturas): dónde empieza un archivo en la imagen,
 * leer de la imagen por offset absoluto, y su tamaño (0: no se sabe). */
uint64_t xdisc_abs(const XDisc *d, const XDiscFile *f);
bool xdisc_read_abs(const XDisc *d, uint64_t abs, void *buf, size_t len);
uint64_t xdisc_image_size(const XDisc *d);

/* Recorre una carpeta (en orden del árbol). Devuelve cuántas entradas vio, o
 * -1 si no se pudo leer. */
int xdisc_list(const XDisc *d, const XDiscFile *dir,
               void (*fn)(void *ctx, const char *name, uint32_t size, bool is_dir), void *ctx);

/* v0.20.30: hasta dónde llega el último archivo, en la imagen (0: no se pudo
 * leer). Si la imagen mide menos, está incompleta. */
uint64_t xdisc_fin(const XDisc *d);

/* La carpeta raíz como XDiscFile. */
XDiscFile xdisc_root(const XDisc *d);

/* Tipo de imagen según el offset de la partición. */
const char *xdisc_kind(const XDisc *d);

#endif
