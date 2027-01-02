/*
 * XboxNX — texturas HD (v0.20.74).
 *
 * Cada textura del juego se conoce por la huella de su contenido. Mientras se dibuja
 * con la original, un hilo aparte prepara una más grande y comprimida (BC7, con sus
 * niveles), y desde entonces se dibuja con esa:
 *   - la del paquete del juego, si hay una con su nombre:
 *     sdmc:/switch/XboxNX/texturas/<título>/hd/<huella>*.png
 *   - si no, la misma textura agrandada aquí, siguiendo sus bordes.
 * Con "guardar", las originales quedan en .../originales/<huella>.png para mejorarlas
 * en una computadora. El módulo no sabe de la gráfica: entran y salen píxeles.
 */
#ifndef XBOXNX_HD_H
#define XBOXNX_HD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct HdTex {
    uint64_t key;
    uint32_t w, h, mips;
    uint8_t *data; /* BC7, los niveles uno tras otro */
    size_t size;
    bool paquete;  /* del paquete, no agrandada aquí */
} HdTex;

enum { HD_NO, HD_SI, HD_GUARDA, HD_N }; /* guarda: y además las originales a la SD */

void hd_modo(unsigned modo);
unsigned hd_modo_actual(void);
/* El juego que empieza (0: ninguno). carpeta: dónde están las de todos (NULL: la de siempre) */
void hd_juego(uint32_t titulo, const char *carpeta);
void hd_exit(void);

/* Un lugar para w*h píxeles ARGB (NULL: ahora no), y a la cola. rep: se repite en x
 * (1) y en y (2), para los bordes; 4: sin niveles de lejos. */
uint32_t *hd_hueco(uint32_t w, uint32_t h);
void hd_manda(uint64_t key, uint32_t w, uint32_t h, uint32_t *px, unsigned rep);
/* La que esté lista (false: ninguna); data es de quien la recibe (free) */
bool hd_lista(HdTex *t);

typedef struct HdStats {
    unsigned hechas, paquete, guardadas, en_paquete, en_cola;
    uint64_t ns;
} HdStats;
void hd_stats(HdStats *s);

/* piezas sueltas (y para las pruebas) */
typedef struct HdGasto {
    uint64_t t;
    int64_t tiene;
} HdGasto;
uint64_t hd_reposo(HdGasto *g, uint64_t ahora, uint64_t gasto);
void hd_agranda(const uint32_t *px, uint32_t w, uint32_t h, unsigned rep, uint32_t *out); /* al doble */
uint8_t *hd_bc7(const uint32_t *px, uint32_t w, uint32_t h, uint32_t *mips, size_t *size);
void hd_bc7_bloque(const uint32_t px[16], uint8_t out[16]);
uint32_t *hd_png_lee(const uint8_t *b, size_t n, uint32_t *w, uint32_t *h);
uint8_t *hd_png_hace(const uint32_t *px, uint32_t w, uint32_t h, size_t *n);

#endif
