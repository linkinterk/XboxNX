/* XboxNX v0.20.51 — la resolución a la que se dibuja, sola. SPDX-License-Identifier: GPL-3.0-or-later
 *
 * El Xbox dibuja a 640x480. La gráfica de la Switch casi siempre tarda mucho menos
 * que el procesador, y ese tiempo que le sobra alcanza para dibujar con más
 * detalle: hasta 720 líneas en la mano y 1080 en la base. Cada segundo se mira
 * cuánto tarda la gráfica en un cuadro contra lo que dura el cuadro: si no llega,
 * baja; si a la medida que sigue le sobraría, sube. La medida que no aguantó se
 * vuelve a probar más tarde, cada vez más tarde, para no estar cambiando. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* 640x480, y a lo ancho de la pantalla: 480, 600, 720, 900, 1080 y 1440 líneas.
 * v0.20.56: también por encima de la pantalla (720 líneas en la mano y 1080 en la
 * base): cada punto que se ve sale de más de uno dibujado, y los bordes dejan de
 * verse en escalera. Eso, solo si a la gráfica le sobra la mitad del cuadro. */
#define RES_N 7
#define RES_MANO 5
#define RES_BASE 6
#define RES_PANTALLA(max) ((max) >= RES_BASE ? 5 : 3)

/* La escala de un paso, a lo ancho y a lo alto (ancha: la imagen va a 16:9). */
static inline void res_escala(int paso, bool ancha, float *sx, float *sy)
{
    static const float lineas[RES_N] = {480, 480, 600, 720, 900, 1080, 1440};
    paso = paso < 0 ? 0 : paso >= RES_N ? RES_N - 1 : paso;
    *sy = lineas[paso] / 480.0f;
    *sx = paso && ancha ? *sy * 4.0f / 3.0f : *sy;
}
static inline unsigned res_lineas(int paso)
{
    float x, y;
    res_escala(paso, false, &x, &y);
    return (unsigned)(y * 480.0f + 0.5f);
}

typedef struct ResAuto {
    int paso;
    uint64_t t, gpu_ns, desde; /* la última cuenta; desde cuándo está en este paso */
    uint32_t gpu_n;
    unsigned flips;
    unsigned mal, bien;        /* segundos seguidos sin alcanzar, y sobrando */
    uint64_t veto[RES_N];      /* hasta cuándo no se prueba */
    unsigned veces[RES_N];     /* cuántas veces no aguantó */
    unsigned mira;             /* segundos que faltan por mirar después de subir */
    double fps_antes, fps_suma;
    double ms, dura;           /* lo que tardó la gráfica y lo que dura un cuadro (ms) */
    unsigned cambios;
} ResAuto;

/* Se llama seguido (cuenta sola cada segundo). gpu_ns y gpu_n: lo que lleva
 * trabajando la gráfica y en cuántos cuadros; flips: los cuadros del juego; max: el
 * paso más alto. Devuelve el paso. */
int res_auto(ResAuto *a, uint64_t ahora_ms, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool ancha, int max);

/* v0.20.53: el límite de 30 FPS, solo cuando hace falta. Para juegos que calculan
 * cada cuadro con el tiempo que pasó (Max Payne): si el procesador no llega a la
 * velocidad del Xbox a 60, el juego va en cámara lenta y el sonido se estira ("como
 * robot"); con la mitad de los cuadros va a su velocidad. Cuando le vuelve a sobrar,
 * regresa a 60; si no aguanta, cada vez espera más para probar. */
typedef struct LimAuto {
    bool en30;
    uint64_t t, juego_ns, libre_ns, desde, espera;
    unsigned flips, mal, bien, cambios;
} LimAuto;

/* Se llama seguido (cuenta sola cada segundo). juego_ns: el reloj del juego;
 * libre_ns: lo que se ha dormido por ir adelantado. true: a 30. */
bool lim_auto(LimAuto *a, uint64_t ahora_ms, uint64_t juego_ns, uint64_t libre_ns, unsigned flips);

/* v0.20.56: el filtro que deja nítidas las texturas que se ven de lado (el piso, la
 * pista). Encendido en todos los juegos; si la gráfica no alcanza ni a la resolución
 * más baja (o a la que se pidió), se apaga solo y se vuelve a probar más tarde. */
typedef struct DetAuto {
    bool apagado;
    uint64_t t, gpu_ns, desde, espera;
    uint32_t gpu_n;
    unsigned flips, mal, bien, cambios;
} DetAuto;

/* puede_bajar: la resolución todavía puede bajar sola (primero eso). */
bool det_auto(DetAuto *a, uint64_t ahora_ms, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool puede_bajar);

/* v0.20.69: el reloj del procesador, solo lo que hace falta. Lo que duerme el juego
 * por ir adelantado dice cuánto le sobra: si con el escalón de abajo todavía le
 * sobraría un 28 %, baja uno (de a poco: tres segundos seguidos); si deja de
 * alcanzar, sube de una vez al más alto, y cada vez espera más para volver a bajar. */
typedef struct RelojAuto {
    bool listo;
    int nivel;
    uint64_t t, juego_ns, libre_ns, desde, espera;
    unsigned mal, bien, cambios;
} RelojAuto;

/* Se llama seguido (cuenta sola cada cuarto de segundo). juego_ns y libre_ns, como
 * en lim_auto. mhz: los escalones, de menor a mayor. Devuelve cuál (0 a n - 1). */
int reloj_auto(RelojAuto *a, uint64_t ahora_ms, uint64_t juego_ns, uint64_t libre_ns, const unsigned *mhz, int n);

/* v0.20.78: y el de la gráfica. Se queda con el más bajo con el que un cuadro le ocupa
 * menos de 6 de cada 10 partes de lo que dura; si pasa de 3 de cada 4, al más alto de una
 * vez, y cada vez espera más para volver a bajar. tope: la resolución ya es la más alta que
 * se quiere (si no, lo que le sobre es para subirla). */
typedef struct RelojGpu {
    bool listo;
    int nivel;
    uint64_t t, gpu_ns, desde, espera;
    uint32_t gpu_n;
    unsigned flips, bien, cambios;
} RelojGpu;
int reloj_gpu(RelojGpu *a, uint64_t ahora_ms, uint64_t gpu_ns, uint32_t gpu_n, unsigned flips, bool tope, const unsigned *mhz, int n);
