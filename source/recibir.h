/*
 * XboxNX — pasar juegos a la consola por Wi-Fi (v0.20.30).
 *
 * Mientras la pantalla "Pasar juegos" está abierta, la consola atiende dos
 * puertos de la red de la casa y guarda lo que llega en sd:/xbox:
 *
 *   8080: una página para el navegador (computadora o teléfono), sin instalar nada
 *   5000: FTP, para quien ya usa un programa así
 *
 * v0.20.38: y dice por UDP que está ahí, para que otra Switch con la misma
 * pantalla abierta la encuentre y le mande un juego (mandar.c).
 *
 * Solo acepta .iso y .xiso (y desde la v0.20.45, .zip y .7z: les saca la ISO y
 * los borra), y solo escribe en esa carpeta. Lo que va llegando
 * se llama juego.iso.parte: si se corta, al volver a enviarlo sigue donde iba.
 * En una tarjeta FAT32 (archivos de menos de 4 GB) queda en juego.1.iso,
 * juego.2.iso..., que la biblioteca ya sabe leer.
 */
#ifndef XBOXNX_RECIBIR_H
#define XBOXNX_RECIBIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REC_WEB 8080
#define REC_FTP 5000
#define REC_VOZ 8081 /* UDP: las consolas con esta pantalla abierta se encuentran solas */
#define REC_OTRAS 4
#define REC_ITEMS 6
#define REC_NOMBRE 200

typedef enum { REC_LLEGANDO, REC_CORTADO, REC_LISTO, REC_MAL, REC_ABRIENDO /* v0.20.45: sacando la ISO de un .zip o .7z */ } RecEstado;

typedef struct RecItem {
    char nombre[REC_NOMBRE];
    uint64_t total, hecho; /* total 0: no se sabe (FTP) */
    double mbs;            /* MB por segundo */
    RecEstado estado;
    unsigned quieto;       /* medios segundos sin que siga */
    char nota[120];
} RecItem;

/* v0.20.38: otra Switch con "Pasar juegos" abierto, en el mismo Wi-Fi */
typedef struct RecOtra {
    char ip[24], nombre[40], version[16];
    int puerto;
} RecOtra;

typedef struct RecInfo {
    char ip[24];           /* "": sin red */
    char nombre[40];       /* el de esta consola, como la ven las otras */
    int notras;
    RecOtra otra[REC_OTRAS];
    char error[96];
    uint64_t libre;        /* en la tarjeta */
    unsigned datos;        /* v0.20.33: cuántos datos de Insignia llegaron */
    int n;
    RecItem item[REC_ITEMS]; /* lo último, primero */
} RecInfo;

/* Empieza a atender; dir: donde quedan los juegos.
 * insignia (v0.20.33): la carpeta de XboxNX, o NULL. Con ella, la página
 * /insignia puede dejar ahí la EEPROM, la cuenta y las claves del usuario
 * (solo esos nombres y tamaños; lo que había queda con .anterior). Nunca se
 * puede leer nada de eso por la red. */
bool recibir_abre(const char *dir, const char *version, const char *insignia);
bool recibir_abierto(void);
void recibir_info(RecInfo *o);
/* Deja de atender (lo que estaba a medias queda guardado). Devuelve cuántos juegos llegaron. */
int recibir_cierra(void);

/* v0.20.81: dónde quedan las imágenes de fondo que se mandan desde la página (antes de
 * abrir; NULL: no se aceptan), y la última que llegó (una sola vez cada una). */
void recibir_fondos(const char *dir);
bool recibir_fondo(char *o, size_t n);

/* Un nombre de archivo que sirva para la tarjeta, o false (no es .iso, .xiso, .zip ni .7z). */
bool recibir_nombre(const char *s, char *o);

/* Para las pruebas en la PC: los puertos, el tamaño de los trozos y hacer como en FAT32. */
void recibir_prueba(int web, int ftp, uint64_t trozo, bool fat32);
void recibir_prueba_voz(int puerto, const char *difusion, const char *nombre);

/* Una línea en recibir.txt. */
void recibir_apunta(const char *f, ...) __attribute__((format(printf, 1, 2)));

#endif
