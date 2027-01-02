/*
 * XboxNX — el APU del MCPX (0xFE800000, IRQ 5). Ver apu/apu.c.
 */
#ifndef XBOXNX_APU_H
#define XBOXNX_APU_H

#include <stdbool.h>
#include <stdint.h>

struct Kernel;

typedef struct ApuStats {
    uint64_t frames, ep_frames, writes;
    uint64_t ns_busy;   /* v0.18.68: tiempo haciendo cuadros (VP + DSP) */
    uint64_t ns_vp;     /* v0.18.70: de eso, las voces */
    uint64_t skipped;   /* cuadros que no se hicieron por ir más de 100 ms atrasado */
    uint64_t lag_ns;    /* lo atrasado que iba la última vez (tiempo del juego) */
    unsigned logs;
    bool gp_running, ep_running;
    uint64_t de_mas, ya_hechos; /* v0.20.67: cuadros hechos sin esperar al juego, y los que por eso no se repitieron */
    uint64_t queued; /* v0.22.15: órdenes que quedaron en la cola (antes esperaban el candado) */
} ApuStats;

/* La salida: cada cuadro del EP, n muestras estéreo de 16 bits a 48 kHz. */
typedef void (*ApuOutFn)(void *ctx, const int16_t *stereo, unsigned n);

/* Los cuadros en su propio hilo (true en la Switch) o en el del intérprete. */
void apu_set_threaded(bool on);
/* al salir de la app: termina el hilo de los cuadros */
void apu_exit(void);
bool apu_init(struct Kernel *k);
/* v0.20.11: la cola que llena el código traducido (cpu.h). */
struct CpuPio *apu_pio(void);
uint32_t apu_read(struct Kernel *k, uint32_t off, int size);
void apu_write(struct Kernel *k, uint32_t off, int size, uint32_t v);
/* Corre los cuadros que tocan hasta el tiempo virtual del kernel. */
void apu_tick(struct Kernel *k);
bool apu_next_frame(uint64_t *ns);
bool apu_irq(void);
bool apu_busy(void);
bool apu_gp_espera(uint32_t pa);   /* v0.20.48: el juego da vueltas mirando pa: ¿es del DSP de los efectos? (y que se apure) */
uint64_t apu_espera(uint64_t max); /* espera de verdad a que el hilo del sonido termine lo que tiene; devuelve cuánto */
/* Los DSP completos (true: los efectos del juego, muy lento en la Switch) o
 * la mezcla directa de las voces. Vale desde el próximo apu_init. */
void apu_set_dsp(bool on);
const ApuStats *apu_stats(void);
/* v0.20.55: cómo está el chip (registros, listas de voces, últimas órdenes),
 * para el informe de una parada; y cuántas voces sueltas aparecieron. */
void apu_diag(char *o, unsigned n);
unsigned apu_sueltas(const char **foto);
void apu_set_output(ApuOutFn fn, void *ctx);
/* v0.20.67: cuántas muestras le faltan a la salida para no quedarse sin sonido
 * (negativo: le sobran; 0: está bien). Con esto el chip va a su ritmo aunque el
 * juego se atrase. Se llama desde el hilo de los cuadros. NULL: con el juego. */
typedef int (*ApuRitmoFn)(void);
void apu_set_ritmo(ApuRitmoFn fn);
/* v0.20.68: desde la última vez: cuadros con el volumen bajado por un pico, el más
 * alto (100: el máximo), huecos en una voz y veces que se la esperó. */
typedef struct ApuPicos { unsigned bajados, pico, huecos, esperas; } ApuPicos;
void apu_picos(ApuPicos *p);
void apu_calla(void); /* antes de soltar la RAM del juego */

#endif
