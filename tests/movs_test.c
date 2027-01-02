/* XboxNX — v0.20.70: movs y stos sin rep hechas por el JIT (emit_cad_run) contra el
 * intérprete: rachas de 1 a 16, zonas que se enciman, a caballo entre páginas, hacia
 * atrás (std), sobre la página del propio código, desde o hacia páginas que no están
 * (para, y en el mismo lugar), con xmm, x87 y flags vivos en medio.
 * Uso: movs_test [programas] [semilla] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu.h"

#define COD 0x00100000u
#define DAT 0x00300000u /* cuatro páginas; la siguiente no está */
#define PILA 0x00400000u
static uint64_t g_s;
static uint32_t rn(uint32_t n)
{
    g_s ^= g_s << 13, g_s ^= g_s >> 7, g_s ^= g_s << 17;
    return (uint32_t)(g_s >> 16) % n;
}
static uint8_t g_c[0x1000];
static uint32_t g_n;
static void bs(const char *h)
{
    for (; *h; h += h[2] ? 3 : 2) {
        g_c[g_n++] = (uint8_t)strtoul((char[3]){h[0], h[1], 0}, NULL, 16);
    }
}
static void d4(uint32_t v) { memcpy(g_c + g_n, &v, 4), g_n += 4; }
static uint32_t lugar(unsigned raro)
{
    if (raro && !rn(raro)) {
        switch (rn(4)) {
        case 0: return DAT + 0x4000 - 4 * rn(14);      /* el final: lo que sigue no está */
        case 1: return DAT + 0x4000 + 4 * rn(8);
        case 2: return COD + 0xE00 + 4 * rn(80);       /* la página del código (más allá de él) */
        default: return DAT - 4 * (1 + rn(6));
        }
    }
    return DAT + (rn(3) ? 4 * rn(0xF00) : 0x1000 * (1 + rn(3)) - rn(60)); /* o a caballo entre dos páginas, sin alinear */
}
static void programa(unsigned raro)
{
    g_n = 0;
    memset(g_c, 0xF4, sizeof(g_c));
    bs("BB"); d4(3 + rn(12)); /* mov ebx, vueltas */
    uint32_t l = g_n;
    unsigned n = 2 + rn(9);
    for (unsigned k = 0; k < n; k++) {
        uint32_t a = lugar(raro), b = rn(4) ? lugar(raro) : a + 4 * rn(9) - 16; /* encimadas */
        bs("BE"); d4(a);
        bs("BF"); d4(b);
        switch (rn(6)) {
        case 0: bs("F3 0F 58 C1"); break;                 /* addss xmm0, xmm1: sucio en un registro */
        case 1: bs("F3 0F 10 05"); d4(DAT + 4 * rn(64)); break;
        case 2: bs("D9 05"); d4(DAT + 0x3800 + 4 * rn(8)); break; /* fld: queda vivo */
        case 3: bs("3D"); d4(rn(3)); break;               /* cmp eax, n */
        default: break;
        }
        bool atras = !rn(12);
        if (atras) bs("FD");
        for (unsigned j = 1 + rn(rn(3) ? 4 : 16), q = rn(5); j; j--) {
            static const char *const u[] = {"A5", "66 A5", "A4", "AB", "66 AB", "AA"};
            bs(u[q < 3 ? 0 : q == 3 ? rn(3) : rn(6)]); /* movsd; mezcladas; también stos */
        }
        if (atras) bs("FC");
        switch (rn(7)) {
        case 0: bs("0F 94 C2"); break;                    /* sete dl: los flags de antes siguen */
        case 1: bs("F3 0F 11 05"); d4(DAT + 0x3000 + 4 * rn(64)); break;
        case 2: bs("03 C6 2B C7"); break;                 /* add eax, esi; sub eax, edi */
        case 3: bs("8B 46 FC 03 47 F8"); break;           /* mov eax, [esi - 4]; add eax, [edi - 8] */
        case 4: bs("56 57 A5 A5 5F 5E"); break;
        default: break;
        }
        bs("DB E3"); /* fninit */
    }
    bs("4B 0F 85"); d4(l - (g_n + 4));
    bs("F4");
}
static Vm g_vm[2];
static Cpu g_cpu[2];
int main(int argc, char **argv)
{
    unsigned np = argc > 1 ? (unsigned)atoi(argv[1]) : 2000, mal = 0, paro = 0;
    uint64_t sem = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    static uint8_t x[2][0x5000];
    for (unsigned n = 0; n < np && mal < 5; n++) {
        g_s = (sem * 1000003 + n) * 0x9E3779B97F4A7C15ull | 1;
        if (n % 64 == 0) { /* de nuevo: una que escribió en su código no deja basura */
            for (int k = 0; k < 2; k++) {
                if (n) vm_free(&g_vm[k]);
                if (!vm_init(&g_vm[k]) || !vm_alloc_at(&g_vm[k], COD, 0x2000) || !vm_alloc_at(&g_vm[k], DAT, 0x4000) || !vm_alloc_at(&g_vm[k], PILA, 0x2000)) return 1;
                cpu_init(&g_cpu[k], &g_vm[k]);
            }
            g_cpu[1].use_blocks = true, g_cpu[1].jit_hot = 2;
        }
        programa(n % 3 ? 0 : 6);
        static uint32_t d[0x1000];
        for (unsigned k = 0; k < 0x1000; k++) d[k] = k >= 0xE00 ? 0x3F800000u + k : rn(0x3F000000);
        CpuStop st[2];
        for (int k = 0; k < 2; k++) {
            Cpu *c = &g_cpu[k];
            vm_write(&g_vm[k], COD, g_c, sizeof(g_c)), vm_write(&g_vm[k], COD + 0x1000, g_c, 0x100), vm_write(&g_vm[k], DAT, d, sizeof(d));
            memset(&c->fp, 0, sizeof(c->fp));
            c->fp.empty = 0xFF, c->fpu_cw = 0x027F, c->fpu_sw = 0, c->flags = 2, c->lf_op = 0;
            for (int j = 0; j < 8; j++) c->r[j] = 0x01010101u * (unsigned)j;
            c->r[4] = PILA + 0x1800, c->eip = COD, c->stop = CPU_RUNNING, c->icount = 0;
            st[k] = CPU_LIMIT;
            for (int j = 0; j < 400 && st[k] == CPU_LIMIT; j++) st[k] = cpu_run(c, 97);
            vm_read(&g_vm[k], DAT, x[k], 0x4000), vm_read(&g_vm[k], COD, x[k] + 0x4000, 0x1000);
        }
        Cpu *a = &g_cpu[0], *b = &g_cpu[1];
        bool ok = st[0] == st[1] && a->eip == b->eip && a->icount == b->icount && !memcmp(a->r, b->r, sizeof(a->r)) &&
                  !memcmp(a->fp.xmm, b->fp.xmm, sizeof(a->fp.xmm)) && !memcmp(x[0], x[1], sizeof(x[0]));
        paro += st[0] != CPU_HLT;
        if (!ok) {
            mal++;
            printf("FALLO %u: para %d %d, eip %08X %08X, instrucciones %llu %llu\n", n, st[0], st[1], (unsigned)a->eip, (unsigned)b->eip,
                   (unsigned long long)a->icount, (unsigned long long)b->icount);
            for (int k = 0; k < 8; k++) printf(" %08X%s%08X", (unsigned)a->r[k], a->r[k] == b->r[k] ? "=" : "!", (unsigned)b->r[k]);
            for (unsigned k = 0, m = 0; k < sizeof(x[0]) && m < 6; k++) if (x[0][k] != x[1][k]) printf(" [%X]", k), m++;
            printf("\n");
        }
    }
    printf("%u programas con movsd, %u pararon en una página que no está: %s\n", np, paro, mal ? "con fallos" : "todo bien");
    return mal != 0;
}
