/* XboxNX — v0.20.65: las funciones chicas metidas en quien las llama (cpu.c, hoja)
 * y _ftol2 hecha de una vez, contra el intérprete: programas al azar de funciones que
 * van derecho hasta su ret (con argumentos en la pila, "this" en ecx, x87, SSE, otra
 * función dentro), en la misma página o en otras, llamadas desde bucles. Además: una
 * que cambia su dirección de vuelta, otra que se reescribe entre dos llamadas y la
 * página de una que pasa a ser otra. Uso: hojas_test [programas] [semilla] */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cpu.h"

#define COD 0x00100000u
#define FUN 0x00200000u
#define FUN_N 0x8000u
#define DAT 0x00300000u
#define PILA 0x00400000u
#define NF 60
static uint64_t g_s;
static uint32_t rnd(void)
{
    g_s ^= g_s << 13, g_s ^= g_s >> 7, g_s ^= g_s << 17;
    return (uint32_t)(g_s >> 16);
}
static uint32_t rn(uint32_t n) { return rnd() % n; }
static uint8_t g_c[0x4000], g_f[FUN_N];
static uint8_t *g_p;
static uint32_t g_n;
static void b1(unsigned v) { g_p[g_n++] = (uint8_t)v; }
static void d4(uint32_t v) { memcpy(g_p + g_n, &v, 4), g_n += 4; }
static void bs(const char *h)
{
    for (; *h; h += h[2] ? 3 : 2) {
        b1((unsigned)strtoul((char[3]){h[0], h[1], 0}, NULL, 16));
    }
}
static const char k_ftol2[] =
    "55 8B EC 83 EC 20 83 E4 F0 D9 C0 D9 54 24 18 DF 7C 24 10 DF 6C 24 10 8B 54 24 18 8B 44 24 10 85 C0 74 3C DE E9 85 D2 79 1E D9 1C 24 "
    "8B 0C 24 81 F1 00 00 00 80 81 C1 FF FF FF 7F 83 D0 00 8B 54 24 14 83 D2 00 EB 2C D9 1C 24 8B 0C 24 81 C1 FF FF FF 7F 83 D8 00 8B 54 24 "
    "14 83 DA 00 EB 14 8B 54 24 14 F7 C2 FF FF FF 7F 75 B8 D9 5C 24 18 D9 5C 24 18 C9 C3";

/* ecx = this (en DAT), [esp + 4], [esp + 8]: otros dos; no toca ebx, esi, edi */
static struct { uint32_t at; unsigned arg; bool fp; } g_fun[NF];
static void op(unsigned base)
{
    static const char *const reg[] = {"8B 41", "8B 42", "89 41", "89 42", "03 41", "33 42", "3B 41", "D9 41", "D8 4A", "D9 59"};
    unsigned o = 4 * rn(12);
    (void)base;
    switch (rn(16)) {
    case 0: bs(reg[0]); b1(o); break;
    case 1: bs(reg[2]); b1(o); break;
    case 2: bs(reg[4]); b1(o); break;
    case 3: bs(reg[5]); b1(o); break;
    case 4: bs(reg[6]); b1(o); break; /* cmp: flags que nadie lee */
    case 5: bs("D9 41"); b1(o); bs("D8 4A"); b1(4 * rn(12)); bs("D9 59"); b1(4 * rn(12)); break;
    case 6: bs("D9 41"); b1(o); bs("D9 42"); b1(4 * rn(12)); bs("D8 C1 D9 C9 DD D8 D9 5A"); b1(4 * rn(12)); break;
    case 7: bs("51 89 4C 24 00 8B 44 24 00 59"); break; /* push ecx; mov [esp], ecx; mov eax, [esp]; pop ecx */
    case 8: bs("F3 0F 10 41"); b1(o); bs("F3 0F 58 42"); b1(4 * rn(12)); bs("F3 0F 11 41"); b1(4 * rn(12)); break;
    case 9: bs("56 8B F1 8B 46"); b1(o); bs("5E"); break;
    case 10: bs("25"); d4(rnd()); break;
    case 11: bs("C1 E0"); b1(1 + rn(6)); break;
    case 12: bs("0F B6 41"); b1(o); break;
    case 13: bs("8D 44 08"); b1(rn(100)); break;
    case 14: bs("40"); break;
    default: bs("90"); break;
    }
}
static void funciones(void)
{
    g_p = g_f, g_n = 0;
    memset(g_f, 0xCC, sizeof(g_f));
    for (unsigned f = 0; f < NF; f++) {
        if (f == 0) {
            g_fun[0].at = FUN;
            bs(k_ftol2);
            continue;
        }
        g_n = (g_n + 15) & ~15u;
        if (!rn(5)) { /* a caballo entre dos páginas, o en otra */
            g_n = (g_n + 16 + 4095) & ~4095u;
            g_n -= rn(3) ? 0 : 16;
        }
        if (g_n + 400 > FUN_N) {
            g_fun[f] = g_fun[1 + rn(f - 1)];
            continue;
        }
        g_fun[f].at = FUN + g_n, g_fun[f].arg = rn(3), g_fun[f].fp = !rn(4);
        bs("8B D1"); /* mov edx, ecx */
        if (g_fun[f].arg) {
            bs("8B 54 24 04"); /* mov edx, [esp + 4]: otro objeto */
        }
        unsigned n = 1 + rn(14);
        for (unsigned k = 0; k < n; k++) {
            if (f > 4 && !rn(9)) { /* otra dentro */
                unsigned g = 1 + rn(f - 1);
                bs("51 52"); /* push ecx; push edx */
                for (unsigned a = 0; a < g_fun[g].arg; a++) {
                    bs("52");
                }
                b1(0xE8), d4(g_fun[g].at - (FUN + g_n + 4));
                if (g_fun[g].fp) {
                    bs("DD D8");
                }
                bs("5A 59");
            } else {
                op(0);
            }
        }
        if (g_fun[f].fp) {
            bs("D9 41"); b1(4 * rn(12));
        }
        if (g_fun[f].arg) {
            b1(0xC2), b1(4 * g_fun[f].arg), b1(0);
        } else {
            b1(0xC3);
        }
    }
}
static void programa(unsigned vueltas)
{
    g_p = g_c, g_n = 0;
    bs("BB"); d4(vueltas); /* mov ebx, n */
    uint32_t l = g_n;
    unsigned n = 3 + rn(30);
    for (unsigned k = 0; k < n; k++) {
        unsigned g = rn(NF);
        switch (rn(6)) {
        case 0: op(1); continue;
        case 1: bs("8D 8E"); d4(4 * rn(200)); bs("8D 97"); d4(4 * rn(200)); continue; /* lea ecx, [esi + x]; lea edx, [edi + x] */
        case 2: bs("3B C1 75 03 83 C6 00"); continue; /* cmp; jne +3; add esi, 0 */
        default: break;
        }
        if (g == 0) { /* (int) de algo; a veces con otro x87 vivo debajo */
            unsigned viva = rn(2);
            if (viva) {
                bs("D9 47"); b1(4 * rn(12));
            }
            bs("D9 46"); b1(4 * rn(12));
            b1(0xE8), d4(FUN - (COD + g_n + 4));
            bs("89 47"); b1(4 * rn(12));
            bs("89 57"); b1(4 * rn(12));
            bs("33 C9");
            if (viva) {
                bs("D9 5F"); b1(4 * rn(12));
            }
            bs("8B CE 8B D7");
            continue;
        }
        bs("8D 8E"); d4(4 * rn(200));
        bs("8D 87"); d4(4 * rn(200));
        for (unsigned a = 0; a < g_fun[g].arg; a++) {
            bs("50"); /* push eax */
        }
        b1(0xE8), d4(g_fun[g].at - (COD + g_n + 4));
        if (g_fun[g].fp) {
            bs("D9 5F"); b1(4 * rn(12));
        }
        bs("8B CE 8B D7");
    }
    bs("4B 0F 85"); d4(l - (g_n + 4)); /* dec ebx; jnz l */
    b1(0xF4);
}
static Vm g_vm[2];
static Cpu g_cpu[2];
static bool corre(Cpu *c, uint32_t eip, uint16_t cw)
{
    memset(&c->fp, 0, sizeof(c->fp));
    c->fp.empty = 0xFF, c->fpu_cw = cw, c->fpu_sw = 0;
    for (int k = 0; k < 8; k++) {
        c->r[k] = 0x01010101u * (unsigned)k;
    }
    c->eip = eip, c->r[4] = PILA + 0x3000, c->r[6] = DAT, c->r[7] = DAT + 0x1000, c->r[1] = DAT, c->r[2] = DAT + 0x1000;
    c->stop = CPU_RUNNING;
    CpuStop st = CPU_LIMIT;
    for (int k = 0; k < 4000 && st == CPU_LIMIT; k++) {
        st = cpu_run(c, 997);
    }
    return st == CPU_HLT;
}
static bool igual(const char *que, unsigned n, bool ftol)
{
    Cpu *a = &g_cpu[0], *b = &g_cpu[1];
    static uint8_t x[2][0x4000];
    bool ok = a->fp.top == b->fp.top && a->fp.empty == b->fp.empty && !memcmp(a->fp.xmm, b->fp.xmm, sizeof(a->fp.xmm));
    for (int k = 0; k < 8; k++) {
        ok = ok && a->r[k] == b->r[k];
    }
    for (int k = 0; k < 2; k++) {
        vm_read(&g_vm[k], DAT, x[k], 0x2000);
        vm_read(&g_vm[k], PILA, x[k] + 0x2000, 0x2000);
        vm_read(&g_vm[k], PILA + 0x3000, x[k] + 0x2000, 0x1000); /* por debajo de ESP, _ftol2 escribe lo suyo */
    }
    ok = ok && !memcmp(x[0], x[1], sizeof(x[0]));
    if (!ftol) { /* sin ella, también lo que quedó debajo */
        vm_read(&g_vm[0], PILA + 0x2000, x[0], 0x1000);
        vm_read(&g_vm[1], PILA + 0x2000, x[1], 0x1000);
        ok = ok && !memcmp(x[0], x[1], 0x1000);
    }
    if (!ok) {
        printf("FALLO %s %u: ", que, n);
        for (int k = 0; k < 8; k++) {
            printf("%08X%s%08X ", (unsigned)a->r[k], a->r[k] == b->r[k] ? "=" : "!", (unsigned)b->r[k]);
        }
        printf("top %d %d\n", a->fp.top, b->fp.top);
    }
    return ok;
}
static void los_dos(uint32_t va, const void *p, uint32_t n)
{
    vm_write(&g_vm[0], va, p, n);
    vm_write(&g_vm[1], va, p, n);
}
static int mapa(void)
{
    for (int k = 0; k < 2; k++) {
        Vm *v = &g_vm[k];
        if (!vm_init(v) || !vm_alloc_at(v, COD, 0x4000) || !vm_alloc_at(v, FUN, FUN_N) || !vm_alloc_at(v, DAT, 0x4000) || !vm_alloc_at(v, PILA, 0x4000)) {
            return 0;
        }
        cpu_init(&g_cpu[k], v);
    }
    g_cpu[1].use_blocks = true;
    g_cpu[1].jit_hot = 2;
    return 1;
}
static bool prueba(const char *que, unsigned n, uint16_t cw, bool ftol)
{
    bool a = corre(&g_cpu[0], COD, cw), b = corre(&g_cpu[1], COD, cw);
    if (!a || !b) {
        printf("FALLO %s %u: no terminó (%d %d) eip %08X %08X\n", que, n, a, b, (unsigned)g_cpu[0].eip, (unsigned)g_cpu[1].eip);
        return false;
    }
    return igual(que, n, ftol);
}

int main(int argc, char **argv)
{
    unsigned np = argc > 1 ? (unsigned)atoi(argv[1]) : 400, mal = 0;
    uint64_t sem = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    if (!mapa()) {
        return 1;
    }
    if (getenv("MIDE")) { /* la velocidad: MIDE=vueltas, con y sin CPU_SIN_METER=1 */
        double total = 0;
        uint64_t ins = 0;
        for (unsigned n = 0; n < np; n++) {
            g_s = (sem + n) * 0x9E3779B97F4A7C15ull | 1;
            if (n % 4 == 0) {
                funciones();
                los_dos(FUN, g_f, FUN_N);
            }
            programa(2);
            los_dos(COD, g_c, g_n);
            uint32_t v = (uint32_t)atoi(getenv("MIDE"));
            los_dos(COD + 1, &v, 4);
            static float u[0x800];
            for (unsigned k = 0; k < 0x800; k++) {
                u[k] = (float)rn(100) / 64.0f;
            }
            Cpu *c = &g_cpu[1];
            los_dos(DAT, u, sizeof(u));
            c->fp.empty = 0xFF, c->fp.top = 0, c->fpu_cw = 0x027F;
            c->eip = COD, c->r[4] = PILA + 0x3000, c->r[6] = DAT, c->r[7] = DAT + 0x1000, c->r[1] = DAT, c->r[2] = DAT + 0x1000, c->stop = CPU_RUNNING;
            struct timespec a, b;
            uint64_t i0 = c->icount;
            clock_gettime(CLOCK_MONOTONIC, &a);
            CpuStop st = CPU_LIMIT;
            while (st == CPU_LIMIT) {
                st = cpu_run(c, 200000);
            }
            clock_gettime(CLOCK_MONOTONIC, &b);
            total += (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
            ins += c->icount - i0;
        }
        printf("%u programas, %.1f M instrucciones en %.3f s: %.0f M por segundo\n", np, (double)ins / 1e6, total, (double)ins / 1e6 / total);
        return 0;
    }
    static float d[0x800];
    static const float raros[] = {0.0f, -0.0f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, 1e10f, -1e10f, 4294967296.0f, -4294967296.0f, 1e19f, -1e19f, 3e30f, 1e-40f, 0.99999994f, -0.99999994f, 2147483648.0f};
    for (unsigned n = 0; n < np && mal < 5; n++) {
        g_s = (sem + n) * 0x9E3779B97F4A7C15ull | 1;
        if (n % 4 == 0) {
            funciones();
            los_dos(FUN, g_f, FUN_N);
        }
        programa(2 + rn(12));
        los_dos(COD, g_c, g_n);
        for (unsigned k = 0; k < 0x800; k++) {
            d[k] = rn(6) ? ((float)rnd() / 65536.0f - 32768.0f) / (float)(1u << rn(20)) : raros[rn(sizeof(raros) / sizeof(raros[0]))];
        }
        los_dos(DAT, d, sizeof(d));
        static const uint8_t cero[0x4000];
        los_dos(PILA, cero, sizeof(cero));
        static const uint16_t cws[] = {0x027F, 0x007F, 0x027F, 0x0C7F & 0xF3FF, 0x067F, 0x0A7F};
        mal += !prueba("programa", n, cws[rn(getenv("HOJAS_RC") ? 6 : 4)], true);
    }

    /* _ftol2, valor por valor (con el mismo eip: el JIT ya lo tiene) */
    g_p = g_c, g_n = 0;
    bs("BB"); d4(0x400);
    bs("DD 04 DE"); /* fld qword [esi + ebx * 8] */
    b1(0xE8), d4(FUN - (COD + g_n + 4));
    bs("89 04 DF 89 54 DF 04 33 C9 4B 75"); b1((unsigned)(5 - (int)(g_n + 1)));
    b1(0xF4);
    g_p = g_f, g_n = 0;
    bs(k_ftol2);
    los_dos(COD, g_c, 64);
    los_dos(FUN, g_f, 128);
    for (unsigned n = 0; n < 40; n++) {
        static double v[0x420];
        g_s = (sem + n) * 0xD1342543DE82EF95ull | 1;
        for (unsigned k = 0; k < 0x410; k++) {
            uint64_t u = (uint64_t)rnd() << 32 | rnd();
            int64_t e = (int64_t)(u >> (1 + rn(62)));
            v[k] = (double)e + (double)(int)(rn(5) - 2) * 0.25;
            v[k] = rn(2) ? v[k] : -v[k];
            if (!rn(10)) {
                memcpy(&v[k], &u, 8);
            }
            if (!rn(16)) {
                v[k] = raros[rn(sizeof(raros) / sizeof(raros[0]))];
            }
        }
        v[7] = 9223372036854774784.0, v[8] = -9223372036854775808.0, v[9] = 9223372036854775808.0, v[10] = NAN, v[11] = INFINITY, v[12] = -INFINITY;
        /* DAT no alcanza para los dos: entrada en DAT, salida en DAT + 0x2100 */
        los_dos(DAT, v, 0x2080);
        for (int k = 0; k < 2; k++) {
            Cpu *c = &g_cpu[k];
            memset(&c->fp, 0, sizeof(c->fp));
            c->fp.empty = 0xFF, c->fpu_cw = (uint16_t[]){0x027F, 0x007F, 0x067F, 0x0A7F, 0x0E7F, 0x037F}[n % 6], c->fpu_sw = 0;
            c->eip = COD, c->r[4] = PILA + 0x3000, c->r[6] = DAT, c->r[7] = DAT + 0x2000 - 8 * 0x3F0, c->stop = CPU_RUNNING;
            c->r[7] = PILA; /* la salida, en el principio de la pila (0x2008 bytes) */
            CpuStop st = CPU_LIMIT;
            for (int q = 0; q < 4000 && st == CPU_LIMIT; q++) {
                st = cpu_run(c, 5000);
            }
            if (st != CPU_HLT) {
                printf("FALLO ftol: para %d\n", st);
                mal++;
            }
        }
        static int64_t s[2][0x401];
        vm_read(&g_vm[0], PILA, s[0], sizeof(s[0]));
        vm_read(&g_vm[1], PILA, s[1], sizeof(s[1]));
        for (unsigned k = 1; k <= 0x400; k++) {
            if (s[0][k] != s[1][k]) {
                printf("FALLO ftol cw %u: %.17g da %lld y %lld\n", n % 6, v[k], (long long)s[0][k], (long long)s[1][k]);
                if (++mal > 12) {
                    return 1;
                }
            }
        }
    }

    /* la que cambia a dónde vuelve, la que se reescribe y la página que cambia */
    uint32_t f1 = FUN + 0x3000, f2 = FUN + 0x5000;
    g_p = g_f, g_n = 0;
    bs("8B 04 24 83 C0 03 89 04 24 C3"); /* mov eax, [esp]; add eax, 3; mov [esp], eax; ret */
    los_dos(f1, g_f, g_n);
    g_n = 0;
    bs("83 C7 01 C3 CC CC"); /* add edi, 1; ret */
    los_dos(f2, g_f, g_n);
    g_p = g_c, g_n = 0;
    bs("BB"); d4(20);
    b1(0xE8), d4(f1 - (COD + g_n + 4));
    bs("83 C5 05 45"); /* add ebp, 5 (se lo salta); inc ebp */
    b1(0xE8), d4(f2 - (COD + g_n + 4));
    bs("83 FB 0A 75 0A C6 05"); d4(f2 + 2); bs("07 90 90 90"); /* a la mitad, add edi, 7 */
    bs("4B 75"); b1((unsigned)(5 - (int)(g_n + 1)));
    b1(0xF4);
    los_dos(COD, g_c, g_n);
    static const uint8_t ceros[0x4000];
    los_dos(PILA, ceros, sizeof(ceros));
    los_dos(DAT, ceros, sizeof(ceros));
    for (unsigned n = 0; n < 6; n++) {
        uint8_t uno = 1;
        los_dos(f2 + 2, &uno, 1);
        mal += !prueba("cambia", n, 0x027F, false);
        if (g_cpu[1].r[7] != DAT + 0x1000 + 11 + 9 * 7) {
            printf("FALLO: edi %08X\n", (unsigned)g_cpu[1].r[7]);
            mal++;
        }
        if (n == 3) { /* ahora esa dirección es otra página */
            uint8_t pg[4096];
            for (int k = 0; k < 2; k++) {
                vm_read(&g_vm[k], f2, pg, sizeof(pg));
                vm_unmap(&g_vm[k], f2, 0x1000);
                vm_alloc_at(&g_vm[k], 0x00500000u + 0x1000u * (unsigned)k, 0x1000);
                vm_alloc_at(&g_vm[k], f2, 0x1000);
                pg[2] = 2; /* add edi, 2 */
                vm_write(&g_vm[k], f2, pg, sizeof(pg));
            }
            mal += !prueba("página", n, 0x027F, false);
            if (g_cpu[1].r[7] != DAT + 0x1000 + 11 * 2 + 9 * 7) {
                printf("FALLO: con la página nueva, edi %08X\n", (unsigned)g_cpu[1].r[7]);
                mal++;
            }
            break;
        }
    }
    CpuJitStats js;
    cpu_jit_stats(&js);
    printf("funciones metidas: %u programas, %s\n", np, mal ? "MAL" : "todo bien");
    return mal != 0;
}
