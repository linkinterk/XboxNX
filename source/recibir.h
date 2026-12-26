/*
 * XboxNX — pasar juegos a la consola por Wi-Fi (v0.20.30).
 *
 * Mientras la pantalla "Pasar juegos" está abierta, la consola atiende dos
 * puertos de la red de la casa y guarda lo que llega en sd:/xbox:
 *
 *   8080: una página para el navegador (computadora o teléfono), sin instalar nada
 *   5000: FTP, para quien ya usa un programa así
 *
 * Solo acepta .iso y .xiso, y solo escribe en esa carpeta. Lo que va llegando
 * se llama juego.iso.parte: si se corta, al volver a enviarlo sigue donde iba.
 * En una tarjeta FAT32 (archivos de menos de 4 GB) queda en juego.1.iso,
 * juego.2.iso..., que la biblioteca ya sabe leer.
 */
#ifndef XBOXNX_RECIBIR_H
#define XBOXNX_RECIBIR_H

#include <stdbool.h>
#include <stdint.h>

#define REC_WEB 8080
#define REC_FTP 5000
#define REC_ITEMS 6
#define REC_NOMBRE 200

typedef enum { REC_LLEGANDO, REC_CORTADO, REC_LISTO, REC_MAL } RecEstado;

typedef struct RecItem {
    char nombre[REC_NOMBRE];
    uint64_t total, hecho; /* total 0: no se sabe (FTP) */
    double mbs;            /* MB por segundo */
    RecEstado estado;
    unsigned quieto;       /* medios segundos sin que siga */
    char nota[120];
} RecItem;

typedef struct RecInfo {
    char ip[24];           /* "": sin red */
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

/* Un nombre de archivo que sirva para la tarjeta, o false (no es .iso ni .xiso). */
bool recibir_nombre(const char *s, char *o);

/* Para las pruebas en la PC: los puertos, el tamaño de los trozos y hacer como en FAT32. */
void recibir_prueba(int web, int ftp, uint64_t trozo, bool fat32);

#endif
