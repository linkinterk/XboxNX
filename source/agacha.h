/* XboxNX v0.20.28 — agacharse caminando en Halo 2. SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Halo 2 mira el joystick en el cuadro en que se aprieta: si va a más de la mitad,
 * no se agacha (para que no pase sin querer). Se queda agachado, y camina así, si
 * estaba quieto en ese cuadro. Con esto, al apretarlo caminando el juego lo ve
 * quieto dos cuadros y luego otra vez como está. No se cambia nada del juego.
 *
 * En cada lectura del control: ¿el joystick izquierdo va quieto? l3: apretado;
 * x, y: dónde está (-32768..32767); cuadros: los que mostró el juego; ns: la hora. */
typedef struct Agacha {
    bool antes, quieto;
    uint32_t cuadros;
    uint64_t ns;
    uint32_t c_ult;          /* para medir cuánto dura un cuadro */
    uint64_t ns_ult, dura;
} Agacha;
bool agacha_tick(Agacha *a, bool l3, int x, int y, uint32_t cuadros, uint64_t ns);
