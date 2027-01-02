/* XboxNX — v0.20.66:
 *  1) cuentas del x87 a 53 bits que acaban guardadas como float (cpu_jit_x87.inc,
 *     fk_solo): programas al azar, el JIT contra el intérprete, bit por bit;
 *  2) las rutinas de cpu_rut.inc (tools/rutinas.c), llamadas como las llama el JIT,
 *     contra las mismas cuentas hechas en C como las hace el x87, y que no toquen
 *     ningún registro que el JIT dé por suyo (solo en ARM64).
 * Uso: rutinas_test [programas] [semilla] */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"

#define COD 0x00100000u
#define DAT 0x00300000u
#define PILA 0x00400000u
static uint64_t g_s;
static uint32_t rnd(void)
{
    g_s ^= g_s << 13, g_s ^= g_s >> 7, g_s ^= g_s << 17;
    return (uint32_t)(g_s >> 16);
}
static uint32_t rn(uint32_t n) { return rnd() % n; }
static uint8_t g_c[0x1000];
static uint32_t g_n;
static void b1(unsigned v) { g_c[g_n++] = (uint8_t)v; }
static void d4(uint32_t v) { memcpy(g_c + g_n, &v, 4), g_n += 4; }
static void mem(unsigned op, unsigned reg) /* op /reg [esi + disp8], alineado a 4 */
{
    b1(op), b1(0x46 | reg << 3), b1(4 * rn(30));
}

/* Un trozo de x87 que no se pasa de la pila (h: cuántos hay) */
static void cuentas(unsigned n)
{
    static const uint8_t ari[6] = {0, 1, 4, 5, 6, 7};
    unsigned h = 0;
    for (unsigned k = 0; k < n; k++) {
        unsigned q = rn(20), a = ari[rn(6)];
        if (h == 0 || (q < 6 && h < 6)) {
            unsigned t = rn(12);
            t < 9 ? mem(0xD9, 0) : t == 9 ? mem(0xDD, 0) : t == 10 ? mem(0xDB, 0) : (b1(0xD9), b1(rn(2) ? 0xE8 : 0xEE));
            h++;
        } else if (q < 10) {
            rn(8) ? mem(0xD8, a) : mem(0xDC, a);
        } else if (q < 13 && h > 1) { /* f..p st(i), st */
            b1(0xDE), b1(0xC0 | a << 3 | (1 + rn(h - 1))), h--;
        } else if (q == 13 && h > 1) {
            b1(rn(2) ? 0xD8 : 0xDC), b1(0xC0 | a << 3 | rn(h));
        } else if (q == 14 && h > 1) {
            b1(0xD9), b1(0xC8 | (1 + rn(h - 1)));
        } else if (q == 15) {
            b1(0xD9), b1(rn(2) ? 0xE0 : 0xE1);
            if (rn(3) == 0) {
                b1(0xD9), b1(0xE1), b1(0xD9), b1(0xFA); /* fabs, fsqrt */
            }
        } else if (q == 16) {
            rn(3) ? mem(0xD9, 2) : mem(0xDD, 2);
        } else if (q == 17 && h < 6) {
            b1(0xD9), b1(0xC0 | rn(h)), h++;
        } else if (q == 18) { /* algo de enteros en medio: mov eax, [edi + x]; mov [edi + y], eax; inc ecx */
            b1(0x8B), b1(0x47), b1(4 * rn(30)), b1(0x89), b1(0x47), b1(4 * rn(30)), b1(0x41);
        } else {
            rn(9) ? mem(0xD9, 3) : mem(0xDD, 3);
            h--;
        }
    }
    while (h--) { /* lo que quede, entero: también se compara */
        rn(2) ? mem(0xD9, 3) : mem(0xDD, 3);
    }
}

static Vm g_vm[2];
static Cpu g_cpu[2];
static bool corre(Cpu *c)
{
    memset(&c->fp, 0, sizeof(c->fp));
    c->fp.empty = 0xFF, c->fpu_cw = 0x027F, c->fpu_sw = 0;
    memset(c->r, 0, sizeof(c->r));
    c->eip = COD, c->r[4] = PILA + 0x3000, c->r[6] = DAT, c->r[7] = DAT + 0x800;
    c->stop = CPU_RUNNING;
    CpuStop st = CPU_LIMIT;
    for (int k = 0; k < 400 && st == CPU_LIMIT; k++) {
        st = cpu_run(c, 5000);
    }
    return st == CPU_HLT;
}
static uint32_t un_float(void)
{
    union { float f; uint32_t u; } x;
    switch (rn(10)) {
    case 0: return rnd() & 0x80000000u;
    case 1: x.u = rnd(); x.u = (x.u & 0x7F800000u) == 0x7F800000u ? x.u ^ 0x40000000u : x.u; return x.u;
    case 2: x.f = (float)((int)rn(9) - 4); return x.u;
    default: x.f = (float)((int)rnd() >> rn(24)) / 777.0f; return x.u;
    }
}
static unsigned x87(unsigned np, uint64_t sem)
{
    unsigned mal = 0;
    for (int k = 0; k < 2; k++) {
        if (!vm_init(&g_vm[k]) || !vm_alloc_at(&g_vm[k], COD, 0x4000) || !vm_alloc_at(&g_vm[k], DAT, 0x4000) || !vm_alloc_at(&g_vm[k], PILA, 0x4000)) {
            return 1;
        }
        cpu_init(&g_cpu[k], &g_vm[k]);
    }
    g_cpu[1].use_blocks = true;
    g_cpu[1].jit_hot = 1;
    for (unsigned n = 0; n < np && mal < 5; n++) {
        g_s = (sem + n) * 0x9E3779B97F4A7C15ull | 1;
        g_n = 0;
        b1(0xBB), d4(4); /* mov ebx, 4 */
        uint32_t l = g_n;
        cuentas(4 + rn(50));
        b1(0x83), b1(0xC6), b1(16); /* add esi, 16 */
        b1(0x4B), b1(0x0F), b1(0x85), d4(l - (g_n + 4)), b1(0xF4);
        uint32_t d[0x400];
        for (unsigned k = 0; k < 0x400; k++) {
            d[k] = un_float();
        }
        static uint8_t x[2][0x1000];
        bool ok = true;
        for (int k = 0; k < 2; k++) {
            vm_write(&g_vm[k], COD, g_c, g_n);
            vm_write(&g_vm[k], DAT, d, sizeof(d));
            ok = corre(&g_cpu[k]) && ok;
            vm_read(&g_vm[k], DAT, x[k], sizeof(x[k]));
        }
        if (!ok || memcmp(x[0], x[1], sizeof(x[0])) || g_cpu[0].fp.empty != g_cpu[1].fp.empty) {
            printf("FALLO x87 %u%s: ", n, ok ? "" : " (no terminó)");
            for (unsigned k = 0; k < 0x400; k++) {
                uint32_t a, b;
                memcpy(&a, x[0] + 4 * k, 4), memcpy(&b, x[1] + 4 * k, 4);
                if (a != b) {
                    printf("[%X] %08X %08X ", 4 * k, (unsigned)a, (unsigned)b);
                }
            }
            printf("\n");
            mal++;
        }
    }
    printf("x87 que acaba en float: %u programas, %s\n", np, mal ? "MAL" : "todo bien");
    return mal;
}

#if defined(__aarch64__)
#include <sys/mman.h>
#include "cpu_rut.inc"
enum { MULV3, MULV43, ESCALA, SUMA, RESTA, MUL33, COPIA48, COPIA36, LARGO, NORMAL, RAIZ, RAIZ0, F2H, H2F, INV33, FIJA36, FIJA48,
       PISO, DYN, NOMBRE, MUL44, MUL44S, MUL44O, NRUT };
_Static_assert(sizeof(k_rut_off) / sizeof(k_rut_off[0]) == NRUT, "una prueba para cada rutina");
#define NO (~0ull)
#define MB (1u << 20)
static uint8_t *g_m, g_fs[4096];
static const uint8_t *g_rx;
static unsigned g_mal;
/* Como las llama el JIT: x27 la memoria, x28 las páginas; todo lo demás, con marcas */
static uint64_t rut(int k, uint64_t a, uint64_t b)
{
    static uint64_t g[32], v[64], G[32], V[64];
    for (int i = 0; i < 32; i++) {
        g[i] = 0x1111000000000000ull * (unsigned)(i % 15) + (unsigned)i, v[2 * i] = g[i] ^ 0x5A5A, v[2 * i + 1] = ~g[i];
    }
    g[0] = a, g[1] = b, g[27] = (uint64_t)(uintptr_t)g_m, g[28] = (uint64_t)(uintptr_t)g_fs;
    register const void *f __asm__("x9") = g_rx + 4 * k_rut_off[k];
    register uint64_t *pg __asm__("x10") = g, *pv __asm__("x11") = v, *PG __asm__("x12") = G, *PV __asm__("x13") = V;
    __asm__ volatile(
        "stp x29, x30, [sp, #-32]!\n stp x12, x13, [sp, #16]\n"
        "ldp q0, q1, [x11]\n ldp q2, q3, [x11, #32]\n ldp q4, q5, [x11, #64]\n ldp q6, q7, [x11, #96]\n"
        "ldp q8, q9, [x11, #128]\n ldp q10, q11, [x11, #160]\n ldp q12, q13, [x11, #192]\n ldp q14, q15, [x11, #224]\n"
        "ldp q16, q17, [x11, #256]\n ldp q18, q19, [x11, #288]\n ldp q20, q21, [x11, #320]\n ldp q22, q23, [x11, #352]\n"
        "ldp q24, q25, [x11, #384]\n ldp q26, q27, [x11, #416]\n ldp q28, q29, [x11, #448]\n ldp q30, q31, [x11, #480]\n"
        "ldp x0, x1, [x10]\n ldp x2, x3, [x10, #16]\n ldp x4, x5, [x10, #32]\n ldp x6, x7, [x10, #48]\n ldr x8, [x10, #64]\n"
        "ldr x16, [x10, #128]\n ldp x19, x20, [x10, #152]\n ldp x21, x22, [x10, #168]\n ldp x23, x24, [x10, #184]\n"
        "ldp x25, x26, [x10, #200]\n ldp x27, x28, [x10, #216]\n ldr x29, [x10, #232]\n"
        "blr x9\n"
        "ldp x12, x13, [sp, #16]\n"
        "stp x0, x1, [x12]\n stp x2, x3, [x12, #16]\n stp x4, x5, [x12, #32]\n stp x6, x7, [x12, #48]\n str x8, [x12, #64]\n"
        "str x16, [x12, #128]\n stp x19, x20, [x12, #152]\n stp x21, x22, [x12, #168]\n stp x23, x24, [x12, #184]\n"
        "stp x25, x26, [x12, #200]\n stp x27, x28, [x12, #216]\n str x29, [x12, #232]\n"
        "stp q8, q9, [x13, #128]\n stp q10, q11, [x13, #160]\n stp q12, q13, [x13, #192]\n stp q14, q15, [x13, #224]\n"
        "stp q16, q17, [x13, #256]\n stp q18, q19, [x13, #288]\n stp q20, q21, [x13, #320]\n stp q22, q23, [x13, #352]\n"
        "stp q24, q25, [x13, #384]\n stp q26, q27, [x13, #416]\n stp q28, q29, [x13, #448]\n stp q30, q31, [x13, #480]\n"
        "ldp x29, x30, [sp], #32\n"
        : "+r"(f), "+r"(pg), "+r"(pv), "+r"(PG), "+r"(PV)
        :
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x14", "x15", "x16", "x17", "x19", "x20", "x21", "x22", "x23", "x24",
          "x25", "x26", "x27", "x28", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14",
          "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "memory", "cc");
    static const uint32_t suyos = 0x3FF901FCu; /* x2-x8, x16, x19-x29 */
    for (int i = 0; i < 32; i++) {
        bool x = (suyos >> i & 1) && G[i] != g[i], y = (i >= 8 && V[2 * i] != v[2 * i]) || (i >= 16 && V[2 * i + 1] != v[2 * i + 1]);
        if ((x || y) && g_mal++ < 10) {
            printf("FALLO: la rutina %d cambió %s%d\n", k, x ? "x" : "v", i);
        }
    }
    return G[0];
}
static float *P(uint32_t a) { return (float *)(void *)(g_m + a); }
static uint32_t *U(uint32_t a) { return (uint32_t *)(void *)(g_m + a); }
static uint32_t fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t db(double f) { uint64_t u; memcpy(&u, &f, 8); return u; }
static float bf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
/* el x87 a 53 bits: cada cuenta se redondea a double */
static double mu(double a, double b) { volatile double r = a * b; return r; }
static double su(double a, double b) { volatile double r = a + b; return r; }
static float tabla_y(uint32_t x, uint32_t t) { return bf(((0xBE7FFFFFu - x) >> 1 & 0xFF800000u) | (uint32_t)g_m[t + (x >> 16 & 255)] << 15); }
static float raiz(uint32_t xb, uint32_t t)
{
    double x = bf(xb), y = tabla_y(xb, t);
    return (float)su(mu(1.5, y), -mu(mu(mu(mu(x, 0.5), y), y), y));
}
static bool ig(float a, float b) { return fb(a) == fb(b) || (a != a && b != b); }
static void cmp(const char *q, unsigned n, const float *a, const float *b, unsigned k)
{
    for (unsigned i = 0; i < k; i++) {
        if (!ig(a[i], b[i]) && g_mal++ < 10) {
            printf("FALLO %s %u [%u]: %08X, debía %08X\n", q, n, i, (unsigned)fb(a[i]), (unsigned)fb(b[i]));
        }
    }
}
static void vale(const char *q, unsigned n, uint64_t a, uint64_t b)
{
    double x, y;
    memcpy(&x, &a, 8), memcpy(&y, &b, 8);
    if (a != b && !(x != x && y != y && a != NO && b != NO) && g_mal++ < 10) {
        printf("FALLO %s %u: %016llX, debía %016llX\n", q, n, (unsigned long long)a, (unsigned long long)b);
    }
}
static void por_matriz(float *r, const float *v, const float *m, bool t)
{
    for (int j = 0; j < 3; j++) {
        double s = su(su(mu(v[0], m[j]), mu(v[1], m[3 + j])), mu(v[2], m[6 + j]));
        r[j] = (float)(t ? su(s, m[9 + j]) : s);
    }
}
static void rutinas(unsigned np, uint64_t sem)
{
    uint8_t *e = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(e, k_rut, sizeof(k_rut));
    mprotect(e, 65536, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)e, (char *)e + sizeof(k_rut));
    g_rx = e;
    g_m = calloc(1, 16 * MB);
    memset(g_fs + 0x800, 15, 0x800); /* de 8 MB en adelante no hay memoria */
    g_fs[0x7FF] = 12;                /* la última: no se puede cruzar */
    g_fs[0x300] = 10, g_fs[0x2FF] = 8; /* una con código: escribir, por el lento */
    const uint32_t V = 0x10000, M = 0x20000, T = 0x30000, TAB = 0x40000;
    g_s = sem * 0x9E3779B97F4A7C15ull | 1;
    for (int i = 0; i < 256; i++) {
        g_m[TAB + i] = (uint8_t)rnd();
    }
    for (unsigned n = 0; n < np; n++) {
        const uint32_t v = V + 4 * rn(3000), m = M + 4 * rn(3000);
        float a[12], b[12], r[12], k = bf(un_float());
        for (int i = 0; i < 12; i++) {
            U(v)[i] = un_float(), U(m)[i] = un_float();
        }
        memcpy(a, P(v), 48), memcpy(b, P(m), 48);
#define PON() (memcpy(P(v), a, 48))
#define HAZ(q, k_, x_, y_, cuantos) do { vale(#q, n, (uint32_t)rut(k_, x_, y_), 0); cmp(#q, n, P(v), r, cuantos); PON(); } while (0)
        memcpy(r, a, 48), por_matriz(r, a, b, false);
        HAZ(mulv3, MULV3, v, m, 12);
        memcpy(r, a, 48), por_matriz(r, a, b, true);
        HAZ(mulv43, MULV43, v, m, 12);
        for (int i = 0; i < 12; i++) {
            r[i] = i < 3 ? (float)mu(a[i], k) : a[i];
        }
        HAZ(escala, ESCALA, v, fb(k), 12);
        for (int i = 0; i < 12; i++) {
            r[i] = i < 3 ? (float)su(a[i], b[i]) : a[i];
        }
        HAZ(suma, SUMA, v, m, 12);
        for (int i = 0; i < 12; i++) {
            r[i] = i < 3 ? (float)su(a[i], -(double)b[i]) : a[i];
        }
        HAZ(resta, RESTA, v, m, 12);
        memcpy(r, a, 48);
        for (int i = 0; i < 3; i++) {
            por_matriz(r + 3 * i, a + 3 * i, b, false);
        }
        HAZ(mul33, MUL33, v, m, 12);
        memcpy(r, b, 48);
        HAZ(copia48, COPIA48, v, m, 12);
        memcpy(r + 9, a + 9, 12);
        HAZ(copia36, COPIA36, v, m, 12);
        /* encimadas: no se tocan */
        const uint32_t cerca = v + 4 * rn(9);
        if (!(uint32_t)rut(MUL33, v, cerca) || !(uint32_t)rut(COPIA36, v, cerca) || !(uint32_t)rut(COPIA48, v, v + 44) || memcmp(P(v), a, 48)) {
            g_mal++, printf("FALLO encimadas %u\n", n);
            PON();
        }
        const float l = (float)su(su(mu(a[2], a[2]), mu(a[1], a[1])), mu(a[0], a[0]));
        vale("largo", n, rut(LARGO, v, TAB), l == 0 ? 0 : db(mu(raiz(fb(l), TAB), l)));
        vale("raiz", n, rut(RAIZ, fb(a[4]), TAB), db(raiz(fb(a[4]), TAB)));
        vale("raiz0", n, rut(RAIZ0, fb(a[4]), TAB), a[4] == 0 ? 0 : db(tabla_y(fb(a[4]), TAB)));
        for (int cero = 0; cero < 2; cero++) {
            volatile double L = sqrt(su(su(mu(a[2], a[2]), mu(a[1], a[1])), mu(a[0], a[0]))), i = 1.0 / L;
            float q = cero && L == 0 ? 0.0f : (float)i;
            for (int j = 0; j < 12; j++) {
                r[j] = j < 3 ? (float)mu(a[j], q) : a[j];
            }
            HAZ(normal, NORMAL, v, (uint32_t)cero, 12);
        }
        { /* medio-flotantes */
            uint32_t f = rn(3) ? (rnd() & 0x807FFFFFu) | (100 + rn(50)) << 23 : rnd(), s = f >> 16 & 0x8000u, h;
            int x = (int)(f >> 23 & 255) - 127;
            uint32_t mt = ((f & 0x7FFFFFu) + 0x1000u) >> 13;
            h = x > 15 ? s + mt + 0x7C00u : x <= -15 ? s + ((mt + 0x400u) >> (-14 - x > 31 ? 31 : -14 - x)) : s + mt + ((uint32_t)(x + 15) << 10);
            U(v)[0] = 0xAAAAAAAAu;
            vale("f2h", n, (uint32_t)rut(F2H, v, f), 0);
            vale("f2h", n, U(v)[0], 0xAAAA0000u | (h & 0xFFFFu));
            h = rnd() & 0xFFFFu;
            U(v)[0] = h;
            int ex = (int)(h >> 10 & 31), ma = (int)(h & 1023);
            double d = ex == 31 ? (ma ? NAN : INFINITY) : ex ? ldexp(1024 + ma, ex - 25) : ldexp(ma, -24);
            vale("h2f", n, rut(H2F, v, 0), db(h & 0x8000 ? -d : d));
            PON();
        }
        { /* la inversa */
#define A(i) ((double)a[i])
            double c0 = su(mu(A(4), A(8)), -mu(A(7), A(5))), c1 = su(mu(A(6), A(5)), -mu(A(3), A(8))), c2 = su(mu(A(7), A(3)), -mu(A(6), A(4)));
            volatile double i = 1.0 / su(su(mu(c2, A(2)), mu(c1, A(1))), mu(c0, A(0)));
            double f = (float)i;
            memcpy(r, a, 48);
            r[0] = (float)mu(i, c0), r[3] = (float)mu(f, c1), r[6] = (float)mu(f, (float)c2);
            r[1] = (float)mu(su(mu(A(7), A(2)), -mu(A(1), A(8))), f), r[4] = (float)mu(su(mu(A(0), A(8)), -mu(A(6), A(2))), f);
            r[7] = (float)mu(su(mu(A(6), A(1)), -mu(A(7), A(0))), f), r[2] = (float)mu(su(mu(A(1), A(5)), -mu(A(2), A(4))), f);
            r[5] = (float)mu(su(mu(A(3), A(2)), -mu(A(0), A(5))), f), r[8] = (float)mu(su(mu(A(4), A(0)), -mu(A(3), A(1))), f);
            HAZ(inv33, INV33, v, 0, 12);
        }
        /* una matriz fija, con su bandera detrás */
        U(m)[9] = 1, memcpy(r, P(m), 36), memcpy(r + 9, a + 9, 12);
        HAZ(fija36, FIJA36, v, m, 12);
        U(m)[9] = U(m)[12] = 2;
        vale("fija36 sin hacer", n, (uint32_t)rut(FIJA36, v, m) != 0 && (uint32_t)rut(FIJA48, v, m) != 0, 1);
        U(m)[12] = 1, memcpy(r, P(m), 48);
        HAZ(fija48, FIJA48, v, m, 12);
        double pi = rn(4) ? (double)(int32_t)rnd() / (double)(1u << rn(31)) : rn(2) ? (double)rnd() * 1e12 : -0.0;
        memcpy(P(v), &pi, 8);
        vale("piso", n, rut(PISO, v, 0), db(floor(pi)));
        pi = rn(2) ? INFINITY : NAN;
        memcpy(P(v), &pi, 8);
        vale("piso", n, rut(PISO, v, 0), NO);
        { /* 4x4: la del x87 y las de SSE; a donde mismo, encima de a, de b, de las dos, o encimada a medias */
            const uint32_t A4 = 0x24000 + 16 * rn(900), B4 = 0x2C000 + 16 * rn(900), O4 = 0x38000 + 16 * rn(900);
            const unsigned caso = rn(6);
            const uint32_t pa = A4, pb = caso == 3 ? A4 : B4, po = caso == 0 || caso == 4 ? O4 : caso == 1 || caso == 3 ? A4 : caso == 2 ? B4 : (rn(2) ? A4 : B4) + 16 * (1 + rn(3));
            float fa[16], fb_[16], q[3][16];
            for (int i = 0; i < 16; i++) {
                U(pa)[i] = un_float();
            }
            for (int i = 0; i < 16 && pb != pa; i++) {
                U(pb)[i] = un_float();
            }
            memcpy(fa, P(pa), 64), memcpy(fb_, P(pb), 64);
            for (int i = 0; i < 16; i++) {
                const float *f = fa + (i & 12), *g = fb_ + (i & 3);
                volatile float s = f[0] * g[0], t = f[1] * g[4];
                s = s + t, t = f[2] * g[8], s = s + t, t = f[3] * g[12], s = s + t;
                q[0][i] = (float)su(su(mu(f[0], g[0]), mu(f[2], g[8])), su(mu(f[1], g[4]), mu(f[3], g[12])));
                q[1][i] = q[2][i] = s;
            }
            for (int k = 0; k < 3; k++) {
                float antes[16];
                memcpy(P(pa), fa, 64), memcpy(P(pb), fb_, 64);
                U(T)[0] = po, U(T)[1] = pa, U(T)[2] = pb;
                memcpy(antes, P(po), 64);
                const uint64_t d = rut(MUL44 + k, T, 0);
                vale("4x4, lo que da", n, d, caso == 5 ? NO : k == 1 ? pa : po);
                cmp("4x4", n, P(po), caso == 5 ? antes : q[k], 16);
            }
            U(T)[0] = 0x2FFFF0; /* una página con código */
            vale("4x4, página", n, rut(MUL44 + (int)rn(3), T, 0), NO);
        }
        /* páginas que no: nada cambia */
        static const uint32_t malas[4] = {0x7FF000, 0x900000, 0x2FFFF0, 0x300100};
        const uint32_t x = malas[rn(4)];
        uint32_t antes[12];
        memcpy(antes, P(x), 48);
        static const int esc[] = {MULV3, MULV43, ESCALA, SUMA, RESTA, MUL33, COPIA48, COPIA36, NORMAL, F2H, INV33, FIJA36};
        const int q = esc[rn(sizeof(esc) / sizeof(esc[0]))];
        vale("página", n, (uint32_t)rut(q, x, m) != 0 && !memcmp(antes, P(x), 48), 1);
        vale("página", n, x < 0x700000 || rut(LARGO, x, TAB) == NO, 1);
    }

    /* dynamic_cast: A; B: A; C: B; D: A2, C (dos bases) y una suelta */
    static uint32_t memo[256][6];
    enum { TA = 0x50000, NT = 6 };
    static const char *const nom[NT] = {".?AVA@@", ".?AVB@@", ".?AVC@@", ".?AVA2@@", ".?AVD@@", ".?AVZ@@"};
#define TIPO(i) (TA + 0x40u * (uint32_t)(i))
    for (int i = 0; i < NT; i++) {
        strcpy((char *)g_m + TIPO(i) + 8, nom[i]);
    }
    /* base: tipo, cuántas tiene dentro, dónde está, -1 (no virtual), 0, atributos */
    uint32_t bp = 0x51000, ap = 0x52000, cp = 0x53000, lp = 0x54000, vp = 0x55000;
    struct { uint32_t vt, off; int cls; } vt[8];
    unsigned nv = 0;
    static const struct { int n; int t[4], cont[4], at[4]; int multi; } J[] = {
        {1, {0}, {0}, {0}, 0}, {2, {1, 0}, {1, 0}, {0, 0}, 0}, {3, {2, 1, 0}, {2, 1, 0}, {0, 0, 0}, 0},
        {0, {0}, {0}, {0}, 0}, {4, {4, 3, 2, 1}, {3, 0, 1, 0}, {0, 0, 8, 8}, 1},
    };
    for (int c = 0; c < 5; c++) {
        if (!J[c].n) {
            continue;
        }
        const uint32_t arr = ap, chd = cp;
        for (int i = 0; i < J[c].n; i++, bp += 0x20, ap += 4) {
            uint32_t *q = U(bp);
            q[0] = TIPO(J[c].t[i]), q[1] = (uint32_t)J[c].cont[i], q[2] = (uint32_t)J[c].at[i], q[3] = ~0u, q[4] = 0, q[5] = 0;
            *U(ap) = bp;
        }
        U(chd)[0] = 0, U(chd)[1] = (uint32_t)J[c].multi, U(chd)[2] = (uint32_t)J[c].n, U(chd)[3] = arr, cp += 16;
        for (uint32_t off = 0; off <= (J[c].multi ? 8u : 0u); off += 8, lp += 0x20, vp += 0x20) {
            uint32_t *q = U(lp);
            q[0] = 0, q[1] = off, q[2] = 0, q[3] = TIPO(c), q[4] = chd;
            *U(vp) = lp;
            vt[nv].vt = vp + 4, vt[nv].off = off, vt[nv++].cls = c;
        }
    }
    for (unsigned n = 0; n < np; n++) {
        const unsigned w = rn(nv);
        const int c = vt[w].cls, dst = (int)rn(NT);
        const uint32_t o = 0x60000 + 16 * rn(100);
        int src = -1, da = -1;
        for (int i = 0; i < J[c].n; i++) {
            src = (uint32_t)J[c].at[i] == vt[w].off && (src < 0 || rn(2)) ? J[c].t[i] : src;
            da = J[c].t[i] == dst && da < 0 ? J[c].at[i] : da;
        }
        uint32_t *s = U(T);
        const uint32_t ref = rn(8) == 0;
        s[0] = rn(20) ? o : 0, s[1] = 0, s[2] = TIPO(src), s[3] = TIPO(dst), s[4] = ref;
        U(o)[0] = vt[w].vt;
        const uint64_t debe = !s[0] ? 0 : da >= 0 ? (uint32_t)(o - vt[w].off + (uint32_t)da) : ref ? NO : 0;
        vale("dynamic_cast", n, rut(DYN, T, (uint64_t)(uintptr_t)memo), debe);
    }
    /* la lista de nombres */
    uint32_t cab = 0x70000, at = 0x70010, ant = 0, dir[40];
    for (int i = 0; i < 40; i++, at += 32) {
        *U(i ? ant + 4 : cab) = at;
        sprintf((char *)g_m + at + 8, "nombre%d", i * 7);
        dir[i] = at + 8, ant = at;
    }
    *U(ant + 4) = at, *U(at + 4) = 0;
    for (unsigned n = 0; n < np / 4; n++) {
        const unsigned q = rn(300);
        sprintf((char *)g_m + V, "nombre%u", q);
        vale("nombre", n, rut(NOMBRE, V, cab), q % 7 == 0 && q / 7 < 40 ? dir[q / 7] : 0);
    }
    printf("rutinas: %d, %u vueltas cada una, %s\n", NRUT, np, g_mal ? "MAL" : "todo bien");
}
#endif

int main(int argc, char **argv)
{
    unsigned np = argc > 1 ? (unsigned)atoi(argv[1]) : 1000, mal;
    uint64_t sem = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    mal = x87(np, sem);
#if defined(__aarch64__)
    rutinas(np * 20, sem);
    mal += g_mal;
#endif
    return mal != 0;
}
