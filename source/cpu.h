/*
 * XboxNX — intérprete x86 de 32 bits (etapa 2b, primera parte).
 *
 * Ejecuta el código del juego instrucción por instrucción sobre la memoria
 * del Xbox (vm.c). Es lento a propósito: sirve para validar el arranque y
 * después para comparar contra el traductor FEX. Se detiene en cada llamada
 * al kernel (int 0x3F de los trampolines) y en lo que todavía no sabe hacer.
 */
#ifndef XBOXNX_CPU_H
#define XBOXNX_CPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vm.h"

enum { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_TF 0x0100u
#define F_IF 0x0200u
#define F_DF 0x0400u
#define F_OF 0x0800u
#define F_ARITH (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)

typedef enum {
    CPU_RUNNING = 0,
    CPU_KCALL,    /* int 0x3F: llamada al kernel (kcall_ordinal) */
    CPU_HLT,
    CPU_BREAK,    /* int3 */
    CPU_UNIMPL,   /* instrucción que el intérprete aún no tiene */
    CPU_FAULT,    /* acceso a memoria sin mapear (fault_addr) */
    CPU_DIVIDE,   /* división por cero o desbordada */
    CPU_LIMIT,    /* se acabó el presupuesto de instrucciones */
} CpuStop;

#define CPU_TRACE 16

typedef union X128 {
    float f[4];
    uint32_t u[4];
    uint64_t q[2];
} X128;

/* Estado de coma flotante: x87 (en double), MMX y SSE. */
typedef struct CpuFp {
    double st[8];        /* registros físicos del x87 */
    uint8_t top;         /* ST(0) = st[top] */
    uint8_t empty;       /* bit i: st[i] vacío */
    bool mmx;            /* en modo MMX (hasta emms) */
    uint64_t mm[8];
    X128 xmm[8];
} CpuFp;

/* v0.20.11: la cola de órdenes del procesador de voces (0xFE820000: la usa
 * DirectSound sin parar). El código traducido deja la orden aquí sin salir del
 * bloque mientras h no llegue a lim; quien las hace es apu.c. */
#define CPU_PIO_BASE 0xFE820000u
#define CPU_PIO_FREE 0xFE820010u /* lugar en la cola: siempre 0x80 */
#define CPU_PIO_LEN 1024u
typedef struct CpuPio {
    uint32_t h;   /* las que se dejaron (solo el hilo del juego) */
    uint32_t lim; /* hasta dónde se puede dejar sin pasar por apu_write */
    uint32_t pad[2];
    struct { uint32_t off, v; } q[CPU_PIO_LEN];
} CpuPio;
/* Las que hay que hacer en el momento: el juego mira enseguida lo que cambian. */
static inline bool cpu_pio_now(uint32_t m)
{
    return m == 0x124 || m == 0x128 || m == 0x12C || m == 0x140 || m == 0x2FC; /* VOICE_ON, OFF, RELEASE, PAUSE, LOCK */
}

#define CPU_PV 256u /* v0.20.50: casillas de vuelta (potencia de 2) */

typedef struct Cpu {
    uint32_t r[8];
    uint32_t eip;
    uint32_t flags;
    uint32_t fs_base;
    uint16_t fpu_cw, fpu_sw;
    uint32_t mxcsr;
    CpuFp fp;
    uint64_t icount;
    Vm *vm;
    CpuPio *pio;              /* nunca NULL */

    CpuStop stop;
    uint32_t stop_eip;        /* la instrucción donde paró */
    uint8_t stop_bytes[8];    /* sus bytes */
    uint32_t fault_addr;
    bool fault_write;
    unsigned kcall_ordinal;
    /* etapa 5: llamadas al kernel que se pueden contestar sin salir de
     * cpu_run (true: ya hecha, con eax/edx, eip y esp de la vuelta) */
    bool (*kfast)(struct Cpu *c, unsigned ordinal);
    char why[64];             /* detalle (qué instrucción falta) */

    uint32_t trace[CPU_TRACE]; /* las últimas EIP */
    unsigned trace_pos;

    /* el hardware (hw.c): registros de los chips, puertos de E/S y el reloj */
    bool (*mmio)(void *dev, uint32_t addr, int size, bool write, uint32_t *value);
    uint32_t (*port_in)(void *dev, uint16_t port, int size);
    void (*port_out)(void *dev, uint16_t port, int size, uint32_t value);
    void *dev;
    const uint64_t *clock_ns;   /* tiempo virtual (para rdtsc), hasta clock_icount */
    uint64_t clock_icount;
    uint32_t tsc_n;             /* v0.20.49: veces que el juego leyó su reloj con rdtsc */
    unsigned ns_per_instr;      /* el tiempo virtual de cada instrucción (0: 1 ns) */
    uint8_t lf_op, lf_sz, lf_cin, lf_pad; /* flags perezosos (cpu.c): la última operación (el JIT escribe los 4 de una vez) */
    uint32_t lf_a, lf_b, lf_res;
    bool use_blocks;            /* cpu_run por bloques decodificados (etapa 2d.1) */
    const volatile uint8_t *yield; /* si vale 1, cpu_run vuelve al terminar el bloque (una interrupción) */
    uint8_t jit_hot;
    bool idle;                  /* cpu_run paró en un bucle que solo espera (lee y compara) */
    bool idle_own;              /* v0.22.10: ese bucle solo mira variables del juego (ni registros ni memoria que escriba la GPU) */
    uint32_t idle_ea;           /* v0.20.48: la dirección que mira, si es de la memoria contigua o de más arriba (0: ninguna) */
    uint32_t spin_eip, spin_n, spin_r[8];            /* JIT a ARM64 (2d.2): veces que corre un bloque antes de traducirlo; 0 sin JIT */
    void *blocks;               /* su tabla (cpu.c) */
    uint32_t fetch_page;        /* la página del código en curso (cpu.c) */
    const uint8_t *fetch_host;
    /* dónde se va el tiempo (para la pantalla): cuentas y, en 1 de cada 64
     * vueltas (1 de cada 64) de run_blocks, el tiempo de cada parte (ticks del reloj) */
    uint64_t st_disp, st_jit, st_steps, st_runs;
    uint64_t st_ccall, st_cfb;          /* el JIT llamó a C: lentas / de respaldo */
    uint64_t st_t_all, st_t_jit, st_t_int, st_t_step, st_t_get;
    uint64_t st_t_iter; /* principio de la vuelta medida de run_blocks (0: no se mide) */
    uint64_t st_t_dec; /* de st_t_get, lo que fue decodificar (bloque nuevo o pisado) */
    uint32_t st_nogrp, st_x87miss, st_flret; /* v0.22.14: bloques traducidos otra vez: sin accesos en grupo, con el
                                              * x87 como estaba, y por devolver flags */
    uint32_t jit_stop_eip;              /* JIT: la instrucción en que paró */
    uint64_t jit_nz;                    /* v0.22.14: NZCV mientras corre una función de C */
    uint64_t jit_b0;                    /* v0.22.14: el presupuesto con que se entró al JIT */
    uint64_t st_busca;                  /* v0.20.50: saltos a un EIP variable que hubo que buscar en la tabla */
    /* v0.20.50: a dónde vuelve cada call (la dirección del x86 y la del código
     * traducido), en la casilla que dice ESP: el ret la encuentra con el mismo ESP */
    struct {
        uint64_t host;
        uint32_t eip, pad;
    } pv[CPU_PV];
    uint32_t pv_epoch;                  /* el código al que apuntan (g_jit.epoch) */
    const uint32_t *volatile jit_cur;   /* etapa 5: al EIP del bloque del JIT que corre ahora (NULL: fuera); lo muestrea sampler.c */
} Cpu;

void cpu_init(Cpu *c, Vm *vm);
/* Libera los bloques decodificados (antes de otro cpu_init). */
void cpu_free(Cpu *c);
/* Al salir de la app (con la CPU parada): suelta el búfer del JIT. */
void cpu_jit_exit(void);
/* Ejecuta hasta max instrucciones o hasta parar; devuelve el motivo. */
CpuStop cpu_run(Cpu *c, uint64_t max);
/* v0.20.52: lo mismo, de a una instrucción, anotando las de coma flotante que dan
 * un número inválido con datos que sí lo eran (una rueda sin posición, un punto de
 * una curva que falta): cuáles, cuántas veces, y con qué. Lento: un rato y a pedido. */
#define CPU_INV_MAX 24u
typedef struct CpuInv {
    unsigned n;
    uint64_t total, instr;
    struct {
        uint32_t eip, veces, r[8], mem; /* los registros de la primera vez, y lo que había en [memoria] */
        uint8_t b[8];
        double st0, st1;
        uint16_t cw;
    } q[CPU_INV_MAX];
} CpuInv;
CpuStop cpu_run_mira(Cpu *c, uint64_t max, CpuInv *v);
/* Un paso; para pruebas. */
CpuStop cpu_step(Cpu *c);
const char *cpu_stop_text(CpuStop s);

/* El JIT (2d.2): bloques traducidos, búfer usado y cuántas veces se vació. */
typedef struct CpuJitStats {
    bool on;
    uint64_t compiled;
    size_t used, size;
    uint64_t corre, aparte; /* v0.20.40: bytes de lo que corre y del resto (desde el principio) */
    bool grandes;           /* v0.20.40: el búfer, en múltiplos de 2 MB (páginas grandes) */
    uint32_t flushes;
    uint64_t decodes;  /* bloques decodificados (con o sin JIT) */
    uint64_t dec_ticks, dec_max; /* v0.18.68: su tiempo (todas) y la más lenta, en ticks */
    uint64_t blocks;   /* bloques guardados en la tabla */
    uint64_t chained;  /* de ellos, los que comparten casilla (antes se echaban) */
    uint64_t compile_ticks, ticks_per_s; /* tiempo traduciendo */
} CpuJitStats;
void cpu_jit_stats(CpuJitStats *s);
#define CPU_PROF_TOP 14
typedef struct CpuProfile {
    uint64_t insns, blocks, slow;   /* instrucciones, bloques y las lentas (fuera del JIT) */
    unsigned n;
    uint32_t op[CPU_PROF_TOP];      /* la forma (prof_key: prefijos, opcode, modrm) */
    uint64_t count[CPU_PROF_TOP];
} CpuProfile;
/* Las instrucciones lentas más usadas (recorre todos los bloques: no en cada cuadro). */
void cpu_profile(Cpu *c, CpuProfile *p);
/* Lo mismo pesado por el tiempo de cada bloque (weight: muestras por EIP del
 * bloque; insns = todas las muestras, slow = las de bloques con alguna lenta). */
void cpu_profile_w(Cpu *c, CpuProfile *p, uint32_t (*weight)(uint32_t eip));
void cpu_profile_name(uint32_t key, char *out, size_t n);
/* Dónde está el código traducido (para el informe de un cierre). */
void cpu_jit_range(uintptr_t *rx, size_t *size);

#endif
