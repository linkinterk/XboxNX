/*
 * XboxNX — etapa 5: muestreo de dónde se va el tiempo del hilo principal
 * (bloques del JIT calientes), a sdmc:/switch/XboxNX/perfil.txt.
 */
#ifndef XBOXNX_SAMPLER_H
#define XBOXNX_SAMPLER_H

#include <stdint.h>

#include "vm.h"

/* cur: Cpu.jit_cur (apunta al EIP del bloque que corre ahora, NULL fuera del JIT). */
void sampler_start(const uint32_t *const volatile *cur, Vm *vm, const char *version);
/* al salir de la app (antes de liberar la RAM del Xbox) */
void sampler_stop(void);

/* Caja negra: cada segundo el hilo del muestreo pide una línea con el estado
 * (fn) y guarda las últimas en caja_negra.txt. Si la app se cierra sin aviso
 * (sin cierre.txt), ahí queda lo que pasaba justo antes. */
void sampler_set_status(void (*fn)(char *out, unsigned n));
/* La salida fue normal: lo anota al final de la caja negra. */
void sampler_mark_clean(const char *end);
/* Muestras desde el principio en el bloque del JIT que empieza en eip. */
uint32_t sampler_hits(uint32_t eip);
/* Los n bloques con más muestras (de mayor a menor); total: todas las de bloques. */
unsigned sampler_top(unsigned n, uint32_t *eip, uint32_t *cnt, uint64_t *total);

/* v0.20.25: qué hizo el hilo del juego en los últimos ms (hasta 4 s): cuánto en su
 * código, en el kernel y esperando, y sus bloques con más tiempo. Desde
 * cualquier hilo (es para mirar). */
void sampler_reciente(unsigned ms, char *out, unsigned n);

#endif
