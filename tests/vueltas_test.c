/* v0.20.50: las vueltas de las llamadas en el JIT (c->pv) contra el intérprete:
 * programas al azar con funciones que se llaman entre sí desde muchos sitios
 * (directo, por tabla, por registro, recursivas), que devuelven a otro lado,
 * saltan de cola, vuelven con push + ret, salen de varias de golpe (longjmp),
 * cambian el código al que se va a volver, y dos hilos con su pila que se
 * turnan en cualquier instrucción.
 * Uso: vueltas_test [programas] [semilla] [solo este] [desde qué turno verlo].
 * Solo tiene gracia en ARM64. VELOCIDAD=1: sin comparar ni cambiar código,
 * cuántas instrucciones del x86 hace por segundo. */
#include "cpu.h"
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CODE 0x00100000u
#define CODE_N 0x28000u
#define DATA 0x00200000u
#define FUEL (DATA + 0x00)
#define JB (DATA + 0x10)     /* por hilo: esp, ebp, dónde seguir */
#define TABLA (DATA + 0x100) /* 16 funciones */
#define NUM (DATA + 0x200)
#define PILA 0x00300000u
#define NF 16

static bool g_ver, g_vel;
static double g_seg;
static uint64_t g_s;
static uint32_t rnd(void)
{
    g_s ^= g_s << 13, g_s ^= g_s >> 7, g_s ^= g_s << 17;
    return (uint32_t)(g_s >> 16);
}
static uint32_t rn(uint32_t n) { return rnd() % n; }

static uint8_t g_code[CODE_N];
static uint32_t g_pc;
static void b1(unsigned v) { g_code[g_pc++] = (uint8_t)v; }
static void bs(const char *h)
{
    for (; *h; h += h[2] ? 3 : 2) {
        b1((unsigned)strtoul((char[3]){h[0], h[1], 0}, NULL, 16));
    }
}
static void d4(uint32_t v) { b1(v), b1(v >> 8), b1(v >> 16), b1(v >> 24); }
static uint32_t here(void) { return CODE + g_pc; }

static uint32_t g_f[NF];
static struct { uint32_t at; int f; } g_fix[4096];
static unsigned g_nfix;
static uint32_t g_imm[2048];
static unsigned g_nimm;
static struct { uint32_t at; } g_smc[256];
static unsigned g_nsmc;

static void rel(int f)
{
    g_fix[g_nfix].at = g_pc;
    g_fix[g_nfix++].f = f;
    d4(0);
}

static void op(void)
{
    switch (rn(7)) {
    case 0: case 1: b1(0x05); g_imm[g_nimm++] = here(); d4(rnd()); break; /* add eax, imm32 (se puede cambiar) */
    case 2: bs("31 C1"); break;                                   /* xor ecx, eax */
    case 3: bs("C1 C0 07"); break;                                /* rol eax, 7 */
    case 4: bs("8D 5C 0B 11"); break;                             /* lea ebx, [ebx + ecx + 11h] */
    case 5: bs("01 05"); d4(NUM + 4 * rn(16)); break;             /* add [num], eax */
    default: bs("33 05"); d4(NUM + 4 * rn(16)); break;            /* xor eax, [num] */
    }
}

static void llama(void)
{
    b1(0x50); /* push eax: por si la función saca uno */
    switch (rn(6)) {
    case 0: case 1: case 2: b1(0xE8); rel((int)rn(NF)); break;    /* call f */
    case 3: bs("FF 15"); d4(TABLA + 4 * rn(NF)); break;           /* call [tabla + k] */
    case 4: bs("89 C2 83 E2 0F FF 14 95"); d4(TABLA); break;      /* mov edx, eax; and edx, 15; call [tabla + edx*4] */
    default: bs("89 CA 83 E2 03 8B 14 95"); d4(TABLA + 4 * rn(NF - 4)); bs("FF D2"); break; /* ...; call edx */
    }
    for (int i = 0; i < 16; i++) {
        b1(0x43);      /* inc ebx (una función puede saltárselo; de cola en cola, varios) */
    }
    bs("8D 65 F0");    /* lea esp, [ebp - 16] */
}

static void funcion(int f)
{
    if (rn(3) == 0) {
        g_pc = (g_pc + 0xFFF) & ~0xFFFu; /* en otra página */
        if (rn(2)) { /* v0.20.76: o empieza en una y sigue en la otra, partiendo cualquier instrucción */
            g_pc += 0x1000u - 1 - rn(100);
        }
    } else if (rn(2)) {
        while (g_pc & 15) {
            b1(0xCC);
        }
    }
    g_f[f] = here();
    if (rn(5) == 0) {
        bs("83 04 24 01"); /* add dword [esp], 1: vuelve un byte más allá */
    }
    bs("55 89 E5 83 EC 10 FF 0D"); d4(FUEL); /* push ebp; mov ebp, esp; sub esp, 16; dec [fuel] */
    bs("0F 88"); /* js fin */
    uint32_t js = g_pc;
    d4(0);
    for (unsigned n = 1 + rn(7); n; n--) {
        unsigned k = rn(16);
        if (k < 7) {
            llama();
        } else if (k == 7) {
            bs("E8 00 00 00 00 5A 31 D0"); /* call $+5; pop edx; xor eax, edx */
        } else if (k == 8) { /* si (eax & 3F) == 1: salir de todas */
            bs("89 C2 83 E2 3F 83 FA 01 75 1C 89 E2 C1 EA 0C 83 E2 10"); /* edx = su hilo * 16 */
            bs("8B A2"); d4(JB); bs("8B AA"); d4(JB + 4); bs("FF A2"); d4(JB + 8); b1(0x90), b1(0x90);
        } else if (k == 9 && !g_vel) { /* cambiar código: el imm32 de un add de cualquier función */
            bs("81 05");
            g_smc[g_nsmc++].at = g_pc;
            d4(0);
            d4(rnd());
        } else if (k == 10) {
            bs("A8 01 74 06"); /* test al, 1; je +6 */
            bs("81 C3"); d4(rnd());
        } else {
            op();
        }
    }
    unsigned cola = rn(6);
    if (cola < 2) {
        bs("89 EC 5D"); /* mov esp, ebp; pop ebp */
        if (cola == 0) {
            b1(0xE9), rel((int)rn(NF));                           /* jmp f (de cola) */
        } else {
            b1(0x68);                                             /* push f; ret */
            g_fix[g_nfix].at = g_pc | 0x80000000u;
            g_fix[g_nfix++].f = (int)rn(NF);
            d4(0), b1(0xC3);
        }
    }
    uint32_t v = g_pc - js - 4; /* fin: sin más llamadas */
    memcpy(g_code + js, &v, 4);
    bs("89 EC 5D");
    bs(cola == 2 ? "C2 04 00" : "C3");
}

static uint32_t programa(uint32_t main_va[2])
{
    memset(g_code, 0xCC, sizeof(g_code));
    g_pc = g_nfix = g_nimm = g_nsmc = 0;
    for (uint32_t h = 0; h < 2; h++) { /* los dos hilos: ebp hecho; 40 vueltas y hlt */
        main_va[h] = here();
        bs("BE"); d4(g_vel ? 2000 : 40); /* mov esi, 40 */
        uint32_t l = here();
        bs("89 25"); d4(JB + 16 * h); bs("89 2D"); d4(JB + 16 * h + 4); bs("C7 05"); d4(JB + 16 * h + 8);
        uint32_t cont = g_pc;
        d4(0);
        bs("C7 05"); d4(FUEL); d4(g_vel ? 1000 : 20 + rn(150));
        llama();
        llama();
        uint32_t v = here();
        memcpy(g_code + cont, &v, 4);
        bs("8D 65 F0 4E 0F 85"); d4(l - (here() + 4)); /* lea esp, [ebp - 16]; dec esi; jnz l */
        b1(0xF4);
    }
    for (int f = 0; f < NF; f++) {
        funcion(f);
    }
    for (unsigned i = 0; i < g_nfix; i++) {
        uint32_t at = g_fix[i].at & 0x7FFFFFFFu, t = g_f[g_fix[i].f];
        uint32_t v = g_fix[i].at >> 31 ? t : t - (CODE + at + 4);
        memcpy(g_code + at, &v, 4);
    }
    for (unsigned i = 0; i < g_nsmc; i++) {
        uint32_t v = g_nimm ? g_imm[rn(g_nimm)] : NUM;
        memcpy(g_code + g_smc[i].at, &v, 4);
    }
    return g_pc;
}

typedef struct { uint32_t r[8], eip, flags; bool fin; } Hilo;
static int g_desde, g_solo = -1;
#define TURNOS 400

/* deja en suma[] el estado tras cada turno */
static uint64_t g_van[TURNOS]; /* las instrucciones de cada turno del JIT (se pasa un poco del máximo) */
static uint64_t corre(bool jit, const uint32_t main_va[2], uint64_t sem, uint64_t *suma, uint64_t *instr, uint64_t *busca)
{
    static Vm vm;
    static Cpu c;
    memset(&vm, 0, sizeof(vm));
    if (!vm_init(&vm) || !vm_alloc_at(&vm, CODE, CODE_N) || !vm_alloc_at(&vm, DATA, 0x1000) || !vm_alloc_at(&vm, PILA, 0x20000)) {
        printf("sin memoria\n");
        exit(1);
    }
    for (uint32_t i = 0; i < CODE_N; i += 4096) {
        memcpy(vm_host(&vm, CODE + i), g_code + i, 4096);
    }
    for (int i = 0; i < NF; i++) {
        vm_wr32(&vm, TABLA + 4 * (uint32_t)i, g_f[i]);
    }
    cpu_init(&c, &vm);
    c.use_blocks = jit;
    c.jit_hot = jit ? 1 : 0;
    Hilo h[2];
    memset(h, 0, sizeof(h));
    for (int i = 0; i < 2; i++) {
        h[i].r[R_EBP] = PILA + 0x10000u * (uint32_t)(i + 1) - 0x100;
        h[i].r[R_ESP] = h[i].r[R_EBP] - 16;
        h[i].eip = main_va[i];
        h[i].flags = 0x202;
    }
    uint64_t s = sem, x = 1469598103934665603ull;
    unsigned t = 0;
    for (; t < TURNOS && !(h[0].fin && h[1].fin); t++) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        int k = (int)(s >> 20 & 1);
        k = h[k].fin ? !k : k;
        memcpy(c.r, h[k].r, sizeof(c.r));
        c.eip = h[k].eip;
        c.flags = h[k].flags;
        uint64_t max = g_vel ? 1000000 : (s >> 24 & 7) == 0 ? 20000 : 1 + (s >> 30) % 700;
        if (getenv("CORTA") && (int)t == g_desde) { /* para buscar el primer sitio distinto */
            max = strtoull(getenv("CORTA"), NULL, 0);
        }
        uint64_t antes = c.icount;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CpuStop p = cpu_run(&c, jit ? max : g_van[t]);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        g_seg += (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
        if (jit) {
            g_van[t] = c.icount - antes + (p != CPU_LIMIT && p != CPU_RUNNING ? 1 : 0); /* la que paró no cuenta */
        }
        if (p == CPU_HLT) {
            h[k].fin = true;
        } else if (p != CPU_LIMIT && p != CPU_RUNNING) {
            if (g_ver) printf("paró: %s en %08X %s\n", cpu_stop_text(p), (unsigned)c.stop_eip, c.why);
            if (g_ver && c.stop_eip - CODE < sizeof(g_code) - 8) {
                const uint8_t *q = g_code + (c.stop_eip - CODE);
                printf("  bytes %02X %02X %02X %02X %02X %02X %02X\n", q[0], q[1], q[2], q[3], q[4], q[5], q[6]);
            }
            h[k].fin = true;
        }
        c.stop = CPU_RUNNING;
        memcpy(h[k].r, c.r, sizeof(c.r));
        h[k].eip = c.eip;
        h[k].flags = c.flags;
        for (int i = 0; i < 9; i++) {
            x = (x ^ (i < 8 ? c.r[i] : c.eip)) * 1099511628211ull;
        }
        x = (x ^ c.icount) * 1099511628211ull;
        suma[t] = x;
        if (g_ver && (int)t >= g_desde && (int)t < g_desde + 3) {
            printf("  %d turno %u hilo %d max %llu: %s eip %08X icount %llu", jit, t, k, (unsigned long long)max, cpu_stop_text(p), (unsigned)c.eip, (unsigned long long)c.icount);
            for (int i = 0; i < 8; i++) printf(" %08X", (unsigned)c.r[i]);
            printf("\n");
        }
        if (getenv("CORTA") && (int)t == g_desde) {
            t++;
            break;
        }
    }
    for (uint32_t i = 0; i < 0x1000; i += 4) {
        x = (x ^ vm_rd32(&vm, DATA + i)) * 1099511628211ull;
    }
    for (uint32_t i = t; i < TURNOS + 1; i++) {
        suma[i] = x;
    }
    *instr = c.icount;
#if defined(__aarch64__)
    *busca = c.st_busca;
#else
    *busca = 0;
#endif
    cpu_free(&c);
    vm_free(&vm);
    return x;
}

int main(int argc, char **argv)
{
    unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 200, mal = 0;
    g_vel = getenv("VELOCIDAD") != NULL;
    g_ver = argc > 3;
    g_solo = argc > 3 ? atoi(argv[3]) : -1;
    g_desde = argc > 4 ? atoi(argv[4]) : 0;
    uint64_t sem = argc > 2 ? strtoull(argv[2], NULL, 0) : 1, total = 0, buscados = 0;
    static uint64_t a[TURNOS + 1], b[TURNOS + 1];
    for (unsigned p = 0; p < n; p++) {
        g_s = (sem * 1000003u + p + 1) * 0x9E3779B97F4A7C15ull | 1;
        uint32_t m[2];
        if (g_solo >= 0 && (int)p != g_solo) {
            continue;
        }
        programa(m);
        uint64_t s = g_s, i1, i2, q;
        if (g_vel) {
            corre(true, m, s, b, &i2, &q);
            total += i2;
            buscados += q;
            continue;
        }
        corre(true, m, s, b, &i2, &q); /* primero el JIT: dice cuánto duró cada turno */
        uint64_t q0;
        corre(false, m, s, a, &i1, &q0);
        total += i2;
        buscados += q;
        if (memcmp(a, b, sizeof(a)) || i1 != i2) {
            unsigned t = 0;
            while (t < TURNOS && a[t] == b[t]) {
                t++;
            }
            printf("DISTINTO: programa %u, turno %u (%llu y %llu instrucciones)\n", p, t, (unsigned long long)i1, (unsigned long long)i2);
            mal++;
        }
    }
    if (g_vel) {
        printf("velocidad: %.0f M instrucciones por segundo (%.1f M, %.2f búsquedas cada 1000)\n", (double)total / 1e6 / g_seg,
               (double)total / 1e6, 1000.0 * (double)buscados / (double)total);
        return 0;
    }
    printf("vueltas: %u programas, %.1f M instrucciones, %.2f búsquedas cada 1000; %u distintos\n", n, (double)total / 1e6,
           total ? 1000.0 * (double)buscados / (double)total : 0.0, mal);
    printf(mal ? "%u fallos\n" : "todo bien\n", mal);
    return mal != 0;
}
