/*
 * XboxNX — cierres del propio emulador (un acceso inválido en el código de
 * la Switch o en el traducido por el JIT).
 *
 * El manejador de excepciones de libnx escribe un informe en
 * sdmc:/switch/XboxNX/cierre.txt (dónde falló: pc, lr, la parte que corría,
 * la instrucción x86 del juego) y, si el hilo tenía una guardia puesta,
 * vuelve a ella con longjmp: la app no se cierra y la pantalla muestra el
 * fallo. Solo en la Switch; en la PC las funciones no hacen nada.
 */
#ifndef XBOXNX_CRASH_H
#define XBOXNX_CRASH_H

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct CrashInfo {
    bool valid;
    uint32_t desc;           /* tipo de excepción de Horizon */
    uint64_t pc, lr, sp, far;
    uint64_t base, text_size; /* el código de XboxNX.nro (pc - base = dirección en el .elf) */
    uint64_t jit_rx, jit_size;
    uint32_t guest_eip;
    bool guarded;            /* el hilo tenía guardia: se recuperó */
    const char *part;        /* qué parte corría (prof) */
    uint64_t trace[10];      /* direcciones de vuelta halladas en la pila */
    int ntrace;
    uint64_t gpr[29];
} CrashInfo;

extern CrashInfo g_crash;

/* Si este hilo falla, volver con longjmp(*jb, 1). quiet: sin informe en la SD
 * (la prueba de excepciones). Una guardia por hilo. */
void crash_guard_push(jmp_buf *jb, bool quiet);
void crash_guard_pop(void);
/* Dónde leer la instrucción x86 que corría (para el informe). */
void crash_set_eip(const uint32_t *eip);
/* v0.18.88: dónde empieza la memoria plana (para decir si el fallo fue ahí). */
void crash_set_flat(const void *flat);
/* Una línea para la pantalla con lo que pasó en g_crash. */
void crash_summary(char *out, size_t n);
/* Qué está haciendo la app al salir (va en cierre.txt si algo falla ahí). */
void crash_step(const char *step);
/* La memoria del proceso (MB usados y total; el montón cuenta entero como usado). */
void crash_mem(unsigned *used_mb, unsigned *total_mb);
/* El montón (malloc, y ahí también la memoria de la GPU): MB en uso y total.
 * No usar dentro del manejador de cierres. Guarda el último valor para cierre.txt. */
void crash_heap(unsigned *used_mb, unsigned *total_mb);
/* Las primeras líneas del informe de un cierre anterior; false si no hay. */
bool crash_last(char *out, size_t n);

#endif
