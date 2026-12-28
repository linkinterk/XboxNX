/* v0.20.50: la velocidad del JIT con un programa que se parece a un juego:
 * miles de funciones de decenas de instrucciones (campos de objetos, pila,
 * coma flotante, saltos que dependen de los datos), llamadas entre sí desde
 * muchos sitios y ninguna mucho más que otra.
 * Uso: juego_bench [funciones] [objetos en KB] [segundos]
 * COMPARA=semilla: en vez de medir, contra el intérprete (con más formas de
 * cruzar un salto: flags, x87 y SSE vivos, bucles). */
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

static bool g_comp;
/* cosas que quedan vivas donde se juntan dos caminos */
static void op_cruza(void)
{
    unsigned o = 4 * rn(24), p = 4 * rn(24), q = 4 * rn(6);
    switch (rn(9)) {
    case 0: bs("3B C1 74 02 8B C8 0F"); b1(0x90 + rn(16)); bs("C2 0F B6 D2 03 C2"); break; /* cmp; je; mov; setcc dl; movzx; add */
    case 1: b1(0xA9); d4(1u << rn(32)); bs("75 03 83 C1 05 0F"); b1(0x40 + rn(10)); bs("C1"); break; /* test; jne; add ecx, 5; cmovcc eax, ecx */
    case 2: bs("6A"); b1(1 + rn(5)); bs("5A 03 C1 33 46"); b1(o); bs("4A 75 F8"); break; /* push n; pop edx; l: add; xor; dec edx; jnz l */
    case 3: bs("D9 46"); b1(o); b1(0xA8), b1(1u << rn(8)); bs("74 03 D8 4E"); b1(p); bs("D9 5D"); b1(0xE0 + q); break;
    case 4: bs("F3 0F 10 46"); b1(o); b1(0xA8), b1(1u << rn(8)); bs("74 05 F3 0F 59 46"); b1(p); bs("F3 0F 11 45"); b1(0xE0 + q); break;
    case 5: bs("03 C1 72 03 8D 40 07 15"); d4(rnd()); break; /* add; jc; lea (sin flags); adc eax, imm */
    case 6: bs("D9 46"); b1(o); bs("D8 5E"); b1(p); bs("DF E0 F6 C4 41 75 02 03 C8 25 FF FF 00 00"); break; /* fcomp; fnstsw; test ah; jne; add; and */
    case 7: bs("83 E1 0F 7E 08 49 03 46"); b1(o); bs("85 C9 7F F8 EB 02 F7 D8 83 E1 07"); break; /* bucle que cuenta con ecx (acotado abajo) */
    default: bs("3B 46"); b1(o); bs("0F 8C 05 00 00 00 8B 4E"); b1(p); bs("EB 02 F7 D0"); break; /* si / si no */
    }
}

static void op(void)
{
    if (g_comp && !rn(3)) {
        op_cruza();
        return;
    }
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

/* COMPARA: el JIT y el intérprete, por turnos de las mismas instrucciones */
static int compara(Vm *vm, uint32_t main_va, uint32_t objb)
{
    static Cpu c[2];
    size_t n = objb;
    uint8_t *m0 = malloc(n), *m1 = malloc(n), *z = calloc(1, 0x2000 + 0x20000);
    for (size_t i = 0; i < n; i++) {
        m0[i] = m1[i] = *vm_host(vm, OBJ + (uint32_t)i);
    }
    uint8_t d[2][0x2000], *st[2] = {calloc(1, 0x20000), calloc(1, 0x20000)};
    for (uint32_t i = 0; i < 0x2000; i++) {
        d[0][i] = d[1][i] = *vm_host(vm, DATA + i);
    }
    for (int k = 0; k < 2; k++) {
        cpu_init(&c[k], vm);
        c[k].use_blocks = k == 0;
        c[k].jit_hot = k == 0 ? 2 : 0;
        c[k].fpu_cw = 0x027F;
        c[k].r[R_ESP] = PILA + 0x1E000;
        c[k].eip = main_va;
    }
    uint64_t van = 0;
    int mal = 0;
    for (int t = 0; t < 60 && !mal; t++) {
        uint64_t max = t < 20 ? 1 + rnd() % 3000 : 50000 + rnd() % 200000;
        for (int k = 0; k < 2; k++) { /* cada uno con su memoria */
            uint8_t *m = k ? m1 : m0;
            for (uint32_t i = 0; i < n; i += 4096) memcpy(vm_host(vm, OBJ + i), m + i, 4096);
            for (uint32_t i = 0; i < 0x2000; i += 4096) memcpy(vm_host(vm, DATA + i), d[k] + i, 4096);
            for (uint32_t i = 0; i < 0x20000; i += 4096) memcpy(vm_host(vm, PILA + i), st[k] + i, 4096);
            uint64_t a = c[k].icount;
            CpuStop p = cpu_run(&c[k], k ? van : max);
            if (!k) {
                van = c[0].icount - a;
            }
            if (p != CPU_LIMIT && p != CPU_RUNNING) {
                printf("paró (%d): %s en %08X, dirección %08X, %02X %02X %02X %02X\n", k, cpu_stop_text(p), (unsigned)c[k].stop_eip, (unsigned)c[k].fault_addr, c[k].stop_bytes[0], c[k].stop_bytes[1], c[k].stop_bytes[2], c[k].stop_bytes[3]);
                mal = 1;
            }
            for (uint32_t i = 0; i < n; i += 4096) memcpy(m + i, vm_host(vm, OBJ + i), 4096);
            for (uint32_t i = 0; i < 0x2000; i += 4096) memcpy(d[k] + i, vm_host(vm, DATA + i), 4096);
            for (uint32_t i = 0; i < 0x20000; i += 4096) memcpy(st[k] + i, vm_host(vm, PILA + i), 4096);
        }
        bool ig = !memcmp(c[0].r, c[1].r, sizeof(c[0].r)) && c[0].eip == c[1].eip && !memcmp(m0, m1, n) &&
                  !memcmp(d[0], d[1], 0x2000) && !memcmp(st[0], st[1], 0x20000) && c[0].fp.top == c[1].fp.top;
        if (!ig) {
            printf("DISTINTO en el turno %d (%llu instrucciones): eip %08X %08X\n", t, (unsigned long long)c[0].icount,
                   (unsigned)c[0].eip, (unsigned)c[1].eip);
            for (int i = 0; i < 8; i++) {
                printf(" %08X/%08X", (unsigned)c[0].r[i], (unsigned)c[1].r[i]);
            }
            printf("\n");
            mal = 1;
        }
    }
    free(z);
    printf("%s: %.1f M instrucciones comparadas\n", mal ? "FALLO" : "todo bien", (double)c[0].icount / 1e6);
    return mal;
}

int main(int argc, char **argv)
{
    static Vm vm;
    static Cpu c;
    if (getenv("COMPARA")) {
        g_comp = true;
        g_s ^= strtoull(getenv("COMPARA"), NULL, 0) * 0x9E3779B97F4A7C15ull;
    }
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
    if (g_comp) {
        return compara(&vm, main_va, (kb * 1024 + 8191) & ~4095u);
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
