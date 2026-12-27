/* Cambios chicos al código de un juego, ya cargado en memoria. SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vm.h"

/* Aplica los del juego que está cargado en [base, base + span). Se busca el
 * código exacto: si no está, o está más de una vez, no se toca nada.
 * Devuelve cuántos aplicó. tick: dónde está KeTickCount. */
unsigned parches_aplicar(Vm *vm, uint32_t base, uint32_t span, uint32_t tick);

extern bool parches_on;       /* sin_parches.txt lo apaga */
const char *parches_nota(void); /* para el registro ("" si no hay) */
