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

#define RES_N 6 /* 640x480, y a lo ancho de la pantalla: 480, 600, 720, 900 y 1080 líneas */
#define RES_MANO 3
#define RES_BASE 5

/* La escala de un paso, a lo ancho y a lo alto (ancha: la imagen va a 16:9). */
static inline void res_escala(int paso, bool ancha, float *sx, float *sy)
{
    static const float lineas[RES_N] = {480, 480, 600, 720, 900, 1080};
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
