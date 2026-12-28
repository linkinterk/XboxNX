/* v0.20.50: la velocidad del JIT con un programa que se parece a un juego:
 * miles de funciones de decenas de instrucciones (campos de objetos, pila,
 * coma flotante, saltos que dependen de los datos), llamadas entre sí desde
 * muchos sitios y ninguna mucho más que otra.
 * Uso: juego_bench [funciones] [objetos en KB] [segundos] */
#include "cpu.h"
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CODE 0x00100000u
#define CODE_N 0x00800000u
#define DATA 0x00A00000u
#define FUEL (DATA + 0x00)
#define NUM (DATA + 0x200)
#define PILA 0x00B00000u
#define OBJ 0x01000000u
#define NIV 14
#define FMAX 30000

static uint64_t g_s = 88172645463325252ull;
static uint32_t rnd(void)
{
    g_s ^= g_s << 13, g_s ^= g_s >> 7, g_s ^= g_s << 17;
    return (uint32_t)(g_s >> 16);
}
static uint32_t rn(uint32_t n) { return rnd() % n; }
static uint8_t g_code[CODE_N];
static uint32_t g_pc, g_f[FMAX], g_nf, g_mask;
static struct { uint32_t at, f; } g_fix[FMAX * 8];
static uint32_t g_nfix;
static void b1(unsigned v) { g_code[g_pc++] = (uint8_t)v; }
static void bs(const char *h)
{
    for (; *h; h += h[2] ? 3 : 2) {
        b1((unsigned)strtoul((char[3]){h[0], h[1], 0}, NULL, 16));
    }
}
static void d4(uint32_t v) { b1(v), b1(v >> 8), b1(v >> 16), b1(v >> 24); }

static void op(void)
{
    unsigned o = 4 * rn(24), p = 4 * rn(24), q = 4 * rn(6);
    switch (rn(14)) {
    case 0: bs("8B 46"); b1(o); break;                    /* mov eax, [esi + o] */
    case 1: bs("89 4E"); b1(o); break;                    /* mov [esi + o], ecx */
    case 2: bs("8B 4D"); b1(0xE0 + q); break;             /* mov ecx, [ebp - x] */
    case 3: bs("89 45"); b1(0xE0 + q); break;             /* mov [ebp - x], eax */
    case 4: bs("03 C1"); break;
    case 5: bs("33 46"); b1(o); break;                    /* xor eax, [esi + o] */
    case 6: bs("8D 4C 01"); b1(o); break;                 /* lea ecx, [ecx + eax + o] */
    case 7: bs("C1 C0 05"); break;
    case 8: case 9:                                       /* fld; fmul; fadd; fstp */
        bs("D9 46"); b1(o); bs("D8 0D"); d4(NUM + 4 * rn(16)); bs("D8 46"); b1(p); bs("D9 5D"); b1(0xE0 + q); break;
    case 10: bs("F3 0F 10 46"); b1(o); bs("F3 0F 59 05"); d4(NUM + 4 * rn(16)); bs("F3 0F 11 45"); b1(0xE0 + q); break;
    case 11: case 12:                                     /* test al, bit; je unas cuantas */
        b1(0xA8), b1(1u << rn(8)), b1(0x74), b1(5), b1(0x05), d4(rnd()); break;
    default: bs("3B 46"); b1(o); bs("7D 03 8B 4E"); b1(p); break; /* cmp eax, [esi + o]; jge; mov ecx, [esi + p] */
    }
}

static void llama(unsigned nivel)
{
    uint32_t por = g_nf / NIV, f = nivel * por + rn(por);
    bs("50 51 E8"); /* push eax; push ecx; call f */
    g_fix[g_nfix].at = g_pc, g_fix[g_nfix++].f = f;
    d4(0);
    bs("83 C4 08"); /* add esp, 8 */
}

static void funcion(uint32_t f)
{
    unsigned nivel = f / (g_nf / NIV);
    while (g_pc & 15) {
        b1(0xCC);
    }
    g_f[f] = CODE + g_pc;
    bs("55 8B EC 83 EC 20 53 56 57 8B 45 08 8B 4D 0C"); /* lo de siempre; eax y ecx, los argumentos */
    bs("69 F0"); d4(rnd() | 1); bs("81 E6"); d4(g_mask); bs("81 C6"); d4(OBJ); /* esi = un objeto */
    bs("FF 0D"); d4(FUEL); bs("0F 88");
    uint32_t js = g_pc;
    d4(0);
    unsigned ncall = nivel + 1 < NIV ? 1 + rn(4) : 0;
    for (unsigned n = 5 + rn(25); n; n--) {
        op();
        if (ncall && rn(n) < ncall) {
            llama(nivel + 1);
            ncall--;
        }
    }
    uint32_t v = g_pc - js - 4;
    memcpy(g_code + js, &v, 4);
    bs("5F 5E 5B 8B E5 5D C3");
}

static double seg(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    static Vm vm;
    static Cpu c;
    g_nf = argc > 1 ? (uint32_t)atoi(argv[1]) : 8000;
    g_nf = g_nf > FMAX ? FMAX : g_nf < NIV * 2 ? NIV * 2 : g_nf;
    uint32_t kb = argc > 2 ? (uint32_t)atoi(argv[2]) : 512;
    double dura = argc > 3 ? atof(argv[3]) : 2.0;
    g_nf -= g_nf % NIV;
    g_mask = (kb * 1024 - 1) & ~127u;
    uint32_t main_va = CODE;
    bs("BE"); d4(0x7FFFFFFF); /* mov esi, muchas */
    uint32_t l = g_pc;
    bs("C7 05"); d4(FUEL); d4(g_nf * 4);
    bs("56 8B C6 31 C9"); /* push esi; mov eax, esi; xor ecx, ecx */
    for (int i = 0; i < 200; i++) {
        llama(0);
    }
    bs("5E 4E 0F 85"); d4(l - (g_pc + 4));
    b1(0xF4);
    for (uint32_t f = 0; f < g_nf; f++) {
        if (g_pc + 1024 > CODE_N) {
            printf("no cabe\n");
            return 1;
        }
        funcion(f);
    }
    for (uint32_t i = 0; i < g_nfix; i++) {
        uint32_t v = g_f[g_fix[i].f] - (CODE + g_fix[i].at + 4);
        memcpy(g_code + g_fix[i].at, &v, 4);
    }
    if (!vm_init(&vm) || !vm_alloc_at(&vm, CODE, (g_pc + 4095) & ~4095u) || !vm_alloc_at(&vm, DATA, 0x2000) ||
        !vm_alloc_at(&vm, PILA, 0x20000) || !vm_alloc_at(&vm, OBJ, (kb * 1024 + 8191) & ~4095u)) {
        printf("sin memoria\n");
        return 1;
    }
    for (uint32_t i = 0; i < g_pc; i++) {
        *vm_host(&vm, CODE + i) = g_code[i];
    }
    for (uint32_t i = 0; i < kb * 1024; i += 4) {
        vm_wr32(&vm, OBJ + i, (rnd() & 0x007FFFFF) | 0x3F000000u);
    }
    for (uint32_t i = 0; i < 16; i++) {
        vm_wr32(&vm, NUM + 4 * i, 0x3F800000u + rn(1 << 20));
    }
    cpu_init(&c, &vm);
    c.use_blocks = true;
    c.jit_hot = 2;
    c.fpu_cw = 0x027F;
    c.r[R_ESP] = PILA + 0x1E000; /* la última página no: la que sigue no existe */
    c.eip = main_va;
    double t0 = seg();
    while (seg() - t0 < dura) { /* que se traduzca */
        if (cpu_run(&c, 2000000) != CPU_LIMIT) {
            break;
        }
    }
    uint64_t i0 = c.icount;
    CpuStop p = CPU_LIMIT;
    double t1 = seg();
    while (seg() - t1 < dura && p == CPU_LIMIT) {
        p = cpu_run(&c, 2000000);
    }
    double t2 = seg();
    CpuJitStats s;
    cpu_jit_stats(&s);
    printf("%u funciones, %u KB del x86, %u KB de objetos: %.0f M instrucciones por segundo (%s; %llu bloques, %.1f MB que corren; %u sin grupos, %u por x87, %u por flags; %.1f búsquedas cada 1000)\n",
           (unsigned)g_nf, (unsigned)(g_pc >> 10), (unsigned)kb, (double)(c.icount - i0) / 1e6 / (t2 - t1), cpu_stop_text(p),
           (unsigned long long)s.compiled, (double)s.corre / 1048576.0, c.st_nogrp, c.st_x87miss, c.st_flret, 1000.0 * (double)c.st_busca / (double)c.icount);
    if (getenv("VOLCAR")) { /* el código, para mirarlo */
        uintptr_t rx;
        size_t n;
        cpu_jit_range(&rx, &n);
        FILE *f = fopen(getenv("VOLCAR"), "wb");
        fwrite((void *)rx, 1, 1 << 20, f);
        fclose(f);
        f = fopen("/tmp/vm86.bin", "wb");
        fwrite(g_code, 1, g_pc, f);
        fclose(f);
    }
    return p != CPU_LIMIT;
}
