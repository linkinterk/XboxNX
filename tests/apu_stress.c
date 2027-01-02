/* XboxNX — el APU con su hilo y un "DirectSound" que lo usa sin parar:
 * enciende y apaga voces, atiende las trampas de voz parada, detiene el FE y
 * copia efectos al GP. Comprueba que nada se pierde ni se queda esperando. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "apu/apu.h"
#include "apu/apu_regs.h"
#include "kernel.h"

#define VBASE 0x100000u
#define NBASE 0x200000u
#define SGE 0x300000u
#define NV 60
static Kernel *K;
static Vm VM;
static uint64_t T0, worst, total, calls;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void acc(uint64_t t) { t = now() - t; total += t; calls++; if (t > worst) worst = t; }
static void W(uint32_t o, uint32_t v) { uint64_t t = now(); apu_write(K, o, 4, v); acc(t); }
static uint32_t R(uint32_t o) { uint64_t t = now(); uint32_t v = apu_read(K, o, 4); acc(t); return v; }
static uint32_t rd(uint32_t a) { return __atomic_load_n((uint32_t *)(void *)(VM.ram + a), __ATOMIC_SEQ_CST); }
static void wr(uint32_t a, uint32_t v) { __atomic_store_n((uint32_t *)(void *)(VM.ram + a), v, __ATOMIC_SEQ_CST); }
static int on[NV]; /* 0 libre, 1 suena, 2 apagada y en la lista */
static int noff;
static uint64_t since[NV], traps, fixes;
static void P(uint32_t m, uint32_t v) { W(0x20000 + m, v); }
static void tick(void) { K->now_ns = now() - T0; apu_tick(K); }
static void unlink_voice(uint32_t v)
{
    W(NV_PAPU_FECTL, (R(NV_PAPU_FECTL) & ~0x60u) | 0x80); /* como 38450B */
    uint32_t p = R(NV_PAPU_TVL2D);
    if (p == v) {
        W(NV_PAPU_TVL2D, rd(VBASE + v * 128 + 0x7C) & 0xFFFF);
    } else {
        while (p != 0xFFFF) {
            uint32_t a = VBASE + p * 128 + 0x7C, n = rd(a) & 0xFFFF;
            if (n == v) { wr(a, (rd(a) & 0xFFFF0000u) | (rd(VBASE + v * 128 + 0x7C) & 0xFFFF)); break; }
            p = n;
        }
        if (p == 0xFFFF) { printf("la voz %u no estaba en la lista\n", v); exit(1); }
    }
    W(NV_PAPU_FECTL, R(NV_PAPU_FECTL) & 0xFFFFFF1F);
}
/* Como el DirectSound de Max Payne (37F5F8): lee ISTS, lo confirma y, si trae el
 * aviso de la trampa y el motivo de FECTL es el suyo, atiende la voz de
 * FEDECPARAM sin preguntar más: una que ya soltó no está en su tabla (NULL). */
static uint64_t isrs, vacias, propias;
static void isr(void)
{
    if (!apu_irq()) return;
    uint32_t st = R(NV_PAPU_ISTS);
    isrs++;
    W(NV_PAPU_ISTS, st);
    if (!(st & NV_PAPU_ISTS_FETINTSTS)) { vacias++; return; }
    uint32_t f = R(NV_PAPU_FECTL), m = R(NV_PAPU_FEDECMETH), v = R(NV_PAPU_FEDECPARAM);
    if ((f & 0xF00) == 0xF00 && (m & 0xFFFF) == 0x8000) {
        if (v >= NV) { printf("trampa rara: %x %x\n", m, v); exit(1); }
        traps++;
        if (on[v] == 2) { unlink_voice(v); on[v] = 0; noff--; }
        else { printf("trampa de una voz que suena o libre: %u (%d), trampas %llu, FECTL %x ISTS %x\n", v, on[v], (unsigned long long)traps, f, st); exit(1); }
    }
    W(NV_PAPU_FECTL, (R(NV_PAPU_FECTL) & ~0x60u) | 0x80);
    W(NV_PAPU_FECTL, R(NV_PAPU_FECTL) & 0xFFFFFF1F);
}
/* v0.20.67: la salida pide 20 ms de más y después le sobran 20 (el chip a su ritmo) */
static int pide(void) { return now() / 20000000u % 2 ? 256 : -256; }
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    srand(argc > 2 ? atoi(argv[2]) : 1);
    K = calloc(1, sizeof(*K));
    if (!vm_init(&VM)) return 1;
    K->vm = &VM;
    apu_set_threaded(true);
    if (!apu_init(K)) return 1;
    if (argc > 3) apu_set_ritmo(pide);
    for (int i = 0; i < 64; i++) wr(SGE + i * 8, 0x400000 + i * 4096);
    for (int i = 0; i < 0x40000; i += 4) wr(0x400000 + i, rand());
    W(NV_PAPU_VPVADDR, VBASE); W(NV_PAPU_VPSGEADDR, SGE); W(NV_PAPU_VPSSLADDR, 0x380000);
    W(NV_PAPU_FENADDR, NBASE);
    for (int i = 0; i < 3; i++) W(NV_PAPU_TVL2D + i * 0xC, 0xFFFF);
    W(NV_PAPU_FETFORCE1, NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE);
    W(NV_PAPU_IEN, 0xFFFFFFFF); W(NV_PAPU_SECTL, 0x18); W(NV_PAPU_FECTL, 0);
    T0 = now();
    total = calls = worst = 0;
    uint64_t end = T0 + (uint64_t)secs * 1000000000ull, ops = 0, gpw = 0;
    static uint32_t sh[0x1000];
    while (now() < end) {
        tick(); isr();
        uint32_t v = rand() % NV;
        if (on[v] == 0) {
            P(NV1BA0_PIO_SET_CURRENT_VOICE, v);
            P(NV1BA0_PIO_VOICE_LOCK, 1);
            P(NV1BA0_PIO_SET_VOICE_CFG_FMT, 0x42000000 | (rand() % 6));
            P(NV1BA0_PIO_SET_VOICE_TAR_VOLA, rand() & 0x0FF00FF0);
            P(NV1BA0_PIO_SET_VOICE_TAR_PITCH, (uint32_t)(rand() % 2000) << 16);
            wr(VBASE + v * 128 + 0x5C, 4000 + rand() % 20000); /* EBO */
            P(NV1BA0_PIO_VOICE_LOCK, 0);
            P(NV1BA0_PIO_SET_ANTECEDENT_VOICE, 0x10000 | 0xFFFF);
            on[v] = 1;
            P(NV1BA0_PIO_VOICE_ON, v);
            if (!(rd(VBASE + v * 128 + 0x54) & (1u << 21))) { /* encendida ya, para el que la mira */
                static int n; if (n++ < 3) printf("aviso: la voz %u no quedo activa\n", v);
            }
        } else if (on[v] == 1 && noff < 6 && rand() % 40 == 0) { /* como un juego: pocas a la vez */
            noff++;
            on[v] = 2; since[v] = now();
            P(NV1BA0_PIO_VOICE_OFF, v);
        } else if (on[v] == 1) {
            P(NV1BA0_PIO_SET_CURRENT_VOICE, v);
            P(NV1BA0_PIO_VOICE_LOCK, 1);
            P(NV1BA0_PIO_SET_VOICE_TAR_VOLA, rand() & 0x0FF00FF0);
            P(NV1BA0_PIO_VOICE_LOCK, 0);
        } else if (now() - since[v] > 2000000000ull) {
            printf("la voz %u lleva 2 s apagada sin aviso (FECTL %x ISTS %x)\n", v, R(NV_PAPU_FECTL), R(NV_PAPU_ISTS));
            const ApuStats *q = apu_stats();
            printf("vueltas %llu trampas %llu cuadros %llu saltados %llu; lista:", (unsigned long long)ops, (unsigned long long)traps, (unsigned long long)q->frames, (unsigned long long)q->skipped);
            uint32_t p = R(NV_PAPU_TVL2D);
            for (int i = 0; p != 0xFFFF && i < 70; i++) { printf(" %u(%d)", p, on[p]); p = rd(VBASE + p * 128 + 0x7C) & 0xFFFF; }
            printf("\n");
            return 1;
        }
        if (ops % 512 == 0) { /* suelta por su cuenta una voz apagada: su aviso, si ya venía, no vale */
            for (uint32_t i = 0; i < NV; i++) {
                if (on[i] == 2) { unlink_voice(i); on[i] = 0; noff--; propias++; break; }
            }
        }
        if (ops % 16 == 0) { /* SetEffectData */
            uint32_t a = rand() % 0xB00;
            for (int i = 0; i < 128; i++) { sh[a + i] = rand() & 0xFFFFFF; W(0x30000 + (a + i) * 4, sh[a + i]); gpw++; }
            uint32_t b = a + rand() % 128;
            if (ops % 256 == 0 && R(0x30000 + b * 4) != sh[b]) { printf("GP X[%x] distinto\n", b); return 1; }
            wr(0x500000, 0); W(NV_PAPU_FEMEMADDR, 0x500000); W(NV_PAPU_FEMEMDATA, (uint32_t)ops | 1);
            if (rd(0x500000) != ((uint32_t)ops | 1)) { printf("FEMEMDATA no llego\n"); return 1; }
        }
        ops++;
        for (volatile int i = 0; i < 2000; i++) { }
    }
    for (int i = 0; i < 0xC00; i++) if (sh[i] && R(0x30000 + i * 4) != sh[i]) { printf("GP X[%x] distinto al final\n", i); return 1; }
    const ApuStats *s = apu_stats();
    printf("todo bien: %llu vueltas, %llu trampas, %llu palabras al GP, %llu cuadros (saltados %llu), en cola %llu · juego %.0f ns por acceso, peor %.0f us\n",
           (unsigned long long)ops, (unsigned long long)traps, (unsigned long long)gpw, (unsigned long long)s->frames,
           (unsigned long long)s->skipped, (unsigned long long)s->queued, (double)total / calls, worst / 1e3);
    printf("interrupciones %llu, sin trampa %llu, soltadas sin aviso %llu\n", (unsigned long long)isrs, (unsigned long long)vacias, (unsigned long long)propias);
    if (argc > 3) {
        printf("a su ritmo: %llu cuadros de más, %llu ya hechos\n", (unsigned long long)s->de_mas, (unsigned long long)s->ya_hechos);
        if (!s->de_mas || !s->ya_hechos) return 1;
    }
    (void)fixes;
    return traps > 20 ? 0 : 1;
}
