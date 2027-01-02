/*
 * XboxNX — pruebas en PC del kernel: etapa 3a (memoria y objetos) y 3b
 * (hilos, esperas, tiempo, temporizadores y DPC con código x86 de verdad).
 */
#include <math.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../source/cpu.h"
#include "../source/kernel.h"
#include "../source/disc.h"
#include "../source/hw.h"
#include "../source/nv2a_sw.h"
#include "../source/apu/apu.h"
#include "../source/runner.h"
#include "../source/prof.h"
#include "../source/dump.h"
#include "../source/xmv_color.h"
#include "diag.c" /* v0.20.12: aquí, para no cambiar las órdenes de compilar */
#include "parches.c" /* v0.20.42: igual */

/* v0.18.79: con el push buffer en su hilo (XBOXNX_PFIFO_HILO=1), cada escritura
 * espera a que el hilo termine lo pedido (las pruebas miran el resultado ya) */
static bool hw_mmio_sync(void *k, uint32_t a, int size, bool w, uint32_t *v)
{
    bool r = hw_mmio(k, a, size, w, v);
    if (w) {
        hw_pfifo_hold(true);
        hw_pfifo_hold(false);
    }
    return r;
}
#define hw_mmio hw_mmio_sync

static int g_fail;
#define CHECK(c)                                                 \
    do {                                                         \
        if (!(c)) {                                              \
            printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); \
            g_fail++;                                            \
        }                                                        \
    } while (0)

static Vm vm;
static Kernel k;

#define SCRATCH 0x00F00000u /* parámetros de salida */

static uint64_t call(const char *name, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4)
{
    for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
        const KExport *e = kernel_export(o);
        if (e && !strcmp(e->name, name)) {
            if (!k.impl[o]) {
                printf("FALLO: %s no está implementada\n", name);
                g_fail++;
                return 0xDEAD;
            }
            KCall c = {.k = &k, .vm = &vm, .a = {a0, a1, a2, a3, a4}};
            return k.impl[o](&c);
        }
    }
    printf("FALLO: %s no existe\n", name);
    g_fail++;
    return 0xDEAD;
}

static uint32_t rd(uint32_t va) { return vm_rd32(&vm, va); }
static void wr(uint32_t va, uint32_t v) { vm_wr32(&vm, va, v); }


/* ---- ensamblador mínimo para las pruebas de hilos ---- */
#define CODE 0x00020000u
#include "rsa_vec.inc"
static uint8_t g_code[0x2000];
static uint32_t g_pc;

static uint32_t here(void) { return CODE + g_pc; }
static void b1(uint8_t v) { g_code[g_pc++] = v; }
static void d4(uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        b1((uint8_t)(v >> (8 * i)));
    }
}
static void push(uint32_t v) { b1(0x68); d4(v); }
static void push_mem(uint32_t va) { b1(0xFF); b1(0x35); d4(va); } /* push [va] */
static void store_eax(uint32_t va) { b1(0xA3); d4(va); }           /* mov [va], eax */
static void kcall(const char *name)
{
    for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
        const KExport *e = kernel_export(o);
        if (e && !strcmp(e->name, name)) {
            b1(0xB8);
            d4(k.tramp_va[o]); /* mov eax, trampolín */
            b1(0xFF);
            b1(0xD0); /* call eax */
            return;
        }
    }
    printf("FALLO: %s no existe\n", name);
    g_fail++;
}

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t create(const char *name, uint32_t access, uint32_t disposition, uint32_t options, uint32_t *st);
static Runner g_run;
static LoadReport g_load;

/* Reinicia el kernel, copia el código y arranca un hilo en entry. */
static void boot(uint32_t entry)
{
    hw_pfifo_detach(); /* como main.c: el hilo del push buffer, antes de soltar la RAM */
    vm_free(&vm);
    memset(&k, 0, sizeof(k));
    CHECK(vm_init(&vm));
    CHECK(kernel_init(&k, &vm));
    CHECK(vm_alloc_at(&vm, SCRATCH, 0x1000));
    CHECK(vm_alloc_at(&vm, CODE, sizeof(g_code)));
    CHECK(vm_write(&vm, CODE, g_code, g_pc));
    memset(&g_load, 0, sizeof(g_load));
    g_load.entry = entry;
    CHECK(runner_boot(&g_run, &vm, &k, &g_load));
}

static unsigned count_calls(const char *name)
{
    unsigned n = 0, num;
    for (unsigned j = 0; j < runner_log_len(&g_run); j++) {
        const KCallRec *r = runner_log_at(&g_run, j, &num);
        n += r && !strcmp(r->name, name);
    }
    return n;
}

/* v0.18.87: funciones del kernel que usan otros juegos (kextra.inc y las de
 * temporizadores con handle), llamadas desde código x86 como hace un juego. */
static void mov_ecx(uint32_t v) { b1(0xB9); d4(v); }
static void mov_edx(uint32_t v) { b1(0xBA); d4(v); }
static void add_esp(uint8_t n) { b1(0x83); b1(0xC4); b1(n); }
static void extra_tests(void)
{
    const uint32_t S = SCRATCH;
    g_pc = 0;
    uint32_t main_va = here();
    /* RtlSprintf(S+0x100, fmt, -42, "ab", 0x1F, L"wz") (cdecl) */
    push(S + 0x60); push(0x1F); push(S + 0x50); push((uint32_t)-42); push(S + 0x20); push(S + 0x100);
    kcall("RtlSprintf");
    add_esp(24);
    store_eax(S + 0x300);
    /* RtlSnprintf(S+0x180, 4, "%d", 123456) -> -1 */
    push(123456); push(S + 0x70); push(4); push(S + 0x180);
    kcall("RtlSnprintf");
    add_esp(16);
    store_eax(S + 0x304);
    /* SList: push a, push b, pop -> b */
    mov_ecx(S + 0x200); mov_edx(S + 0x210);
    kcall("InterlockedPushEntrySList");
    mov_ecx(S + 0x200); mov_edx(S + 0x220);
    kcall("InterlockedPushEntrySList");
    mov_ecx(S + 0x200);
    kcall("InterlockedPopEntrySList");
    store_eax(S + 0x308);
    mov_ecx(0x11223344);
    kcall("RtlUlongByteSwap");
    store_eax(S + 0x30C);
    /* la lista doble: cabeza S+0x240 (vacía), insertar al final dos y sacar la primera */
    mov_ecx(S + 0x240); mov_edx(S + 0x250);
    kcall("ExfInterlockedInsertTailList");
    mov_ecx(S + 0x240); mov_edx(S + 0x260);
    kcall("ExfInterlockedInsertTailList");
    mov_ecx(S + 0x240);
    kcall("ExfInterlockedRemoveHeadList");
    store_eax(S + 0x310);
    /* RtlExtendedLargeIntegerDivide(0x1_00000007, 16, &rem) */
    push(S + 0x318); push(16); push(1); push(7);
    kcall("RtlExtendedLargeIntegerDivide");
    store_eax(S + 0x314);
    /* un temporizador con handle: 2 ms y esperarlo */
    push(0); push(0); push(S + 0x280);
    kcall("NtCreateTimer");
    store_eax(S + 0x320);
    push(0); push(0); push(0); push(0); push(0); push(0); push(S + 0x288); push_mem(S + 0x280);
    kcall("NtSetTimerEx");
    store_eax(S + 0x324);
    push(0); push(0); push_mem(S + 0x280);
    kcall("NtWaitForSingleObject");
    store_eax(S + 0x328);
    push(S + 0x2A0);
    kcall("KeQuerySystemTime");
    push(9);
    kcall("HalReturnToFirmware");
    boot(main_va);
    static const char fmt1[] = "%d|%s|%04X|%ws|";
    CHECK(vm_write(&vm, S + 0x20, fmt1, sizeof(fmt1)));
    CHECK(vm_write(&vm, S + 0x50, "ab", 3));
    CHECK(vm_write(&vm, S + 0x60, "w\0z\0\0", 6));
    CHECK(vm_write(&vm, S + 0x70, "%d", 3));
    wr(S + 0x240, S + 0x240);
    wr(S + 0x244, S + 0x240);
    wr(S + 0x288, (uint32_t)-20000);
    wr(S + 0x28C, 0xFFFFFFFFu); /* 2 ms relativos */
    uint64_t t0 = k.now_ns;
    uint32_t esp0 = g_run.cpu.r[4];
    CHECK(runner_slice(&g_run, 5000000) == RUN_SYSTEM_STOP);
    char out[64] = "";
    vm_read(&vm, S + 0x100, out, sizeof(out) - 1);
    CHECK(!strcmp(out, "-42|ab|001F|wz|") && rd(S + 0x300) == 15);
    CHECK(rd(S + 0x304) == 0xFFFFFFFFu);
    CHECK(rd(S + 0x308) == S + 0x220 && rd(S + 0x200) == S + 0x210);
    CHECK(rd(S + 0x30C) == 0x44332211u);
    CHECK(rd(S + 0x310) == S + 0x250 && rd(S + 0x240) == S + 0x260 && rd(S + 0x264) == S + 0x240);
    CHECK(rd(S + 0x314) == 0x10000000u && rd(S + 0x318) == 7);
    CHECK(rd(S + 0x320) == 0 && rd(S + 0x324) == 0 && rd(S + 0x328) == 0);
    CHECK(k.now_ns - t0 >= 2000000u);
    CHECK(g_run.cpu.r[4] == esp0 - 4 || g_run.cpu.r[4] == esp0 - 8 || g_run.cpu.r[4] == esp0);
    CHECK(g_run.simulated == 0);
    printf("6 kernel para otros juegos: \"%s\", temporizador %llu ns\n", out, (unsigned long long)(k.now_ns - t0));
}

static void thread_tests(void)
{
    /* 1) dos hilos: el principal crea otro, que duerme 1 ms, escribe su
     *    contexto y vuelve; el principal espera a que termine. */
    g_pc = 0;
    uint32_t worker = 0, main_va;
    /* trabajador: KeDelayExecutionThread(0, 0, &-10000) */
    worker = here();
    push(SCRATCH + 0x100);
    push(0);
    push(0);
    kcall("KeDelayExecutionThread");
    b1(0x8B); b1(0x44); b1(0x24); b1(0x04); /* mov eax, [esp+4] */
    store_eax(SCRATCH + 4);
    b1(0xB8); d4(0x77); /* mov eax, 0x77 (estado de salida) */
    b1(0xC2); b1(0x04); b1(0x00); /* ret 4 */
    main_va = here();
    /* PsCreateSystemThreadEx(&h, 0, 0x4000, 0, 0, worker, 0x55, 0, 0, 0) */
    push(0); push(0); push(0); push(0x55); push(worker); push(0); push(0); push(0x4000); push(0);
    push(SCRATCH);
    kcall("PsCreateSystemThreadEx");
    store_eax(SCRATCH + 0x10);
    push(0); push(0); push_mem(SCRATCH);
    kcall("NtWaitForSingleObject");
    store_eax(SCRATCH + 8);
    push(7);
    kcall("HalReturnToFirmware");
    b1(0xEB); b1(0xFE);
    boot(main_va);
    wr(SCRATCH + 0x100, (uint32_t)-10000); /* -1 ms en unidades de 100 ns */
    wr(SCRATCH + 0x104, 0xFFFFFFFFu);
    wr(SCRATCH + 4, 0);
    wr(SCRATCH + 8, 0xFFFF);
    RunState st = runner_slice(&g_run, 100000);
    CHECK(st == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x10) == 0);
    CHECK(rd(SCRATCH + 4) == 0x55);
    CHECK(rd(SCRATCH + 8) == 0);
    CHECK(k.now_ns >= 1000000u);       /* saltó el milisegundo */
    CHECK(k.switches >= 2);
    CHECK(kps_alive(&k) == 1);
    CHECK(k.threads[1].state == KT_DEAD && k.threads[1].exit_status == 0x77);
    printf("3b hilos: %u cambios, %llu ns virtuales, fin: %s\n", k.switches, (unsigned long long)k.now_ns,
           g_run.end);

    { /* v0.20.8: las firmas de los paquetes de Xbox Live */
        uint32_t at = SCRATCH + 0x400;
        uint8_t z = k_rsa_sig[5] ^ 1;
        vm_write(&vm, at, k_rsa_pub, sizeof(k_rsa_pub)), vm_write(&vm, at + 0x100, k_rsa_sig, sizeof(k_rsa_sig)), vm_write(&vm, at + 0x200, k_rsa_dig, 20);
        CHECK((call("XcVerifyPKCS1Signature", at + 0x100, at, at + 0x200, 0, 0) & 0xFF) == 1);
        vm_write(&vm, at + 0x105, &z, 1);
        CHECK((call("XcVerifyPKCS1Signature", at + 0x100, at, at + 0x200, 0, 0) & 0xFF) == 0);
        CHECK((call("XcVerifyPKCS1Signature", at + 0x100, at + 0x100, at + 0x200, 0, 0) & 0xFF) == 0);
        CHECK(strstr(k.sigs, "1024 bits") && strstr(k.sigs, ": vale") && strstr(k.sigs, "NO vale") && strstr(k.sigs, "sin clave"));
    }
    /* v0.20.7: un hilo que sube el IRQL, llama al kernel y lo baja, sin
     * parar: el turno le vence siempre arriba. El DPC en cola y el otro hilo
     * tienen que correr igual (antes, nunca). */
    for (int slow = 0; slow < 2; slow++) {
        g_pc = 0;
        uint32_t dpc = here();
        b1(0xC7); b1(0x05); d4(SCRATCH + 0x20); d4(1); /* mov [S+20], 1 */
        b1(0xC2); b1(0x10); b1(0x00);                  /* ret 16 */
        uint32_t other = here();
        b1(0xC7); b1(0x05); d4(SCRATCH + 0x24); d4(1);
        b1(0x31); b1(0xC0); b1(0xC2); b1(0x04); b1(0x00);
        main_va = here();
        push(0); push(dpc); push(SCRATCH + 0x40);
        kcall("KeInitializeDpc");
        push(0); push(0); push(0); push(0); push(other); push(0); push(0); push(0x4000); push(0); push(SCRATCH);
        kcall("PsCreateSystemThreadEx");
        kcall("KeRaiseIrqlToDpcLevel");
        push(0); push(0); push(SCRATCH + 0x40);
        kcall("KeInsertQueueDpc");
        b1(0x31); b1(0xC9); /* xor ecx, ecx */
        kcall("KfLowerIrql");
        uint32_t loop = here();
        kcall("KeRaiseIrqlToDpcLevel");
        for (int i = 0; i < 4; i++) {
            push(SCRATCH + 0x60);
            kcall("KeResetEvent");
        }
        b1(0x31); b1(0xC9);
        kcall("KfLowerIrql");
        b1(0xA1); d4(SCRATCH + 0x20);             /* mov eax, [S+20] */
        b1(0x23); b1(0x05); d4(SCRATCH + 0x24);   /* and eax, [S+24] */
        b1(0x85); b1(0xC0); b1(0x0F); b1(0x84);   /* test eax, eax; jz loop */
        d4(loop - (here() + 4));
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(SCRATCH + 0x20, 0);
        wr(SCRATCH + 0x24, 0);
        if (slow) {
            g_run.cpu.kfast = NULL; /* la normal, sin la rápida */
        }
        CHECK(runner_slice(&g_run, 40000000) == RUN_SYSTEM_STOP);
        CHECK(rd(SCRATCH + 0x20) == 1 && rd(SCRATCH + 0x24) == 1);
        printf("3b IRQL alto (%s): %u llamadas hasta que corrieron el DPC y el otro hilo\n", slow ? "normal" : "rápida", g_run.ncalls);
    }

    { /* v0.20.10: una lectura síncrona de la SD detiene solo al hilo que la pide */
        const uint32_t BUF = 0x02000000u, N = 1u << 20;
        g_pc = 0;
        uint32_t other = here();
        b1(0xA1); d4(SCRATCH + 0x28); store_eax(SCRATCH + 0x2C); /* la cuenta del otro, antes */
        push(SCRATCH + 0x50); push(N); push(BUF); push(SCRATCH + 0x58); push(0); push(0); push(0);
        b1(0xFF); b1(0x35); d4(SCRATCH + 0x30); /* push [handle] */
        kcall("NtReadFile");
        store_eax(SCRATCH + 0x34);
        b1(0xA1); d4(SCRATCH + 0x28); store_eax(SCRATCH + 0x38); /* y después */
        b1(0xC7); b1(0x05); d4(SCRATCH + 0x24); d4(1);
        b1(0x31); b1(0xC0); b1(0xC2); b1(0x04); b1(0x00);
        main_va = here();
        push(0); push(0); push(0); push(0); push(other); push(0); push(0); push(0x4000); push(0); push(SCRATCH);
        kcall("PsCreateSystemThreadEx");
        uint32_t loop = here();
        b1(0xFF); b1(0x05); d4(SCRATCH + 0x28);           /* inc [S+28] */
        b1(0x83); b1(0x3D); d4(SCRATCH + 0x24); b1(0x00); /* cmp [S+24], 0 */
        b1(0x0F); b1(0x84); d4(loop - (here() + 4));
        push(7);
        kcall("HalReturnToFirmware");
        static XDisc nada;
        static uint8_t ref[1u << 20], got[1u << 20];
        for (uint32_t i = 0; i < N; i++) {
            ref[i] = (uint8_t)(i * 2654435761u >> 11);
        }
        CHECK(!system("mkdir -p build-test/hdd/Partition1/TDATA"));
        FILE *hf = fopen("build-test/hdd/Partition1/TDATA/hilo.bin", "wb");
        CHECK(hf && fwrite(ref, 1, N, hf) == N && fclose(hf) == 0);
        boot(main_va);
        kio_set_media(&k, &nada, "build-test/hdd");
        CHECK(vm_alloc_at(&vm, BUF, N));
        uint32_t st, h = create("\\Device\\Harddisk0\\Partition1\\TDATA\\hilo.bin", 0x80100000u, 1, 0x60, &st);
        CHECK(st == ST_SUCCESS && h);
        for (uint32_t o = 0x20; o < 0x60; o += 4) {
            wr(SCRATCH + o, 0);
        }
        wr(SCRATCH + 0x30, h);
        for (int i = 0; i < 20000 && runner_slice(&g_run, 200000) == RUN_ACTIVE; i++) {}
        CHECK(g_run.state == RUN_SYSTEM_STOP && rd(SCRATCH + 0x34) == 0 && rd(SCRATCH + 0x58) == 0 && rd(SCRATCH + 0x5C) == N);
        CHECK(vm_read(&vm, BUF, got, N) && !memcmp(got, ref, N));
        CHECK(k.reads_wait == 1 && rd(SCRATCH + 0x38) > rd(SCRATCH + 0x2C)); /* el otro siguió mientras */
        CHECK(create("\\Device\\Harddisk0\\Partition1\\TDATA\\hilo.bin", 0x80100000u, 1, 0x60, &st) && st == ST_SUCCESS);
        kio_set_media(&k, &nada, "build-test/hdd");
        kio_register(&k); /* otro ejecutable con el archivo abierto dos veces: no se cierra dos veces */
        printf("3c lectura de 1 MB: el otro hilo dio %u vueltas mientras tanto\n", rd(SCRATCH + 0x38) - rd(SCRATCH + 0x2C));
        remove("build-test/hdd/Partition1/TDATA/hilo.bin");
    }

    { /* v0.20.13: Conker llena sus texturas por la ventana de la GPU: 0xF0000000 + física */
        uint32_t pa = vm_phys(&vm, SCRATCH) & ~0xFFFu, w = 0xF0000000u | (pa + 0x800), m8 = 0x80000000u | (pa + 0x800);
        g_pc = 0;
        main_va = here();
        b1(0xBF); d4(w);                          /* mov edi, ventana */
        b1(0xB9); d4(32);                         /* mov ecx, 32 */
        uint32_t loop = here();
        b1(0x0F); b1(0x6E); b1(0xC1);             /* movd mm0, ecx */
        b1(0x0F); b1(0x62); b1(0xC0);             /* punpckldq mm0, mm0 */
        b1(0x0F); b1(0x7F); b1(0x07);             /* movq [edi], mm0 */
        b1(0x0F); b1(0xE7); b1(0x47); b1(0x08);   /* movntq [edi+8], mm0 */
        b1(0x83); b1(0xC7); b1(0x10);             /* add edi, 16 */
        b1(0x49);                                 /* dec ecx */
        b1(0x0F); b1(0x85); d4(loop - (here() + 4));
        b1(0xC7); b1(0x07); d4(0x04030201);       /* mov [edi], bytes */
        b1(0xC7); b1(0x47); b1(0x04); d4(0x08070605);
        b1(0xB8); d4(0x80007F80u);                /* máscara: bytes 0 y 3 */
        b1(0x0F); b1(0x6E); b1(0xC8);             /* movd mm1, eax */
        b1(0x0F); b1(0x76); b1(0xD2);             /* pcmpeqd mm2, mm2 (todo unos) */
        b1(0x0F); b1(0xF7); b1(0xD1);             /* maskmovq mm2, mm1 */
        b1(0x0F); b1(0x77);                       /* emms */
        b1(0xA1); d4(w);                          /* mov eax, [ventana]: leer también */
        b1(0xA3); d4(SCRATCH + 0x20);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        CHECK(runner_slice(&g_run, 1000000) == RUN_SYSTEM_STOP && g_run.cpu.stop != CPU_FAULT);
        unsigned mal = 0;
        for (uint32_t i = 0; i < 128; i++) {
            mal += rd(m8 + 4 * i) != 32 - i / 4;
        }
        CHECK(mal == 0 && rd(SCRATCH + 0x20) == 32);
        CHECK(rd(m8 + 512) == 0xFF0302FFu && rd(m8 + 516) == 0x08070605u);
        CHECK(vm_phys(&vm, w) == pa + 0x800);
        printf("5 la RAM por la ventana de la GPU: bien\n");
    }

    { /* v0.20.11: las órdenes de sonido, directo a su cola; con la cola llena, por el camino de siempre */
        static CpuPio mine;
        for (int llena = 0; llena < 2; llena++) {
            memset(&mine, 0, sizeof(mine));
            g_pc = 0;
            main_va = here();
            b1(0xC7); b1(0x05); d4(SCRATCH + 0x20); d4(0);
            b1(0xB9); d4(800);                        /* mov ecx, 800 */
            uint32_t loop = here();
            b1(0x89); b1(0xC8);                       /* mov eax, ecx */
            b1(0xA3); d4(0xFE820360u);                /* mov [FE820360], eax */
            b1(0x8B); b1(0x15); d4(0xFE820010u);      /* mov edx, [FE820010] */
            b1(0x01); b1(0x15); d4(SCRATCH + 0x20);   /* add [S+20], edx */
            b1(0x49);                                 /* dec ecx */
            b1(0xC7); b1(0x05); d4(0xFE820378u); d4(0x1234); /* entre el dec y el jnz: los flags siguen */
            b1(0x0F); b1(0x85); d4(loop - (here() + 4));
            push(7);
            kcall("HalReturnToFirmware");
            boot(main_va);
            g_run.cpu.pio = &mine;
            mine.lim = llena ? 1600 : 37;
            CHECK(runner_slice(&g_run, 1000000) == RUN_SYSTEM_STOP && rd(SCRATCH + 0x20) == 800 * 0x80);
            CHECK(mine.h == mine.lim);
            unsigned mal = 0;
            for (uint32_t i = mine.h > 1024 ? mine.h - 1024 : 0; i < mine.h; i++) {
                mal += mine.q[i % 1024].off != (i & 1 ? 0x378u : 0x360u) || mine.q[i % 1024].v != (i & 1 ? 0x1234u : 800 - i / 2);
            }
            CHECK(mal == 0);
        }
        printf("5 órdenes de sonido directas: bien (%llu por C)\n", (unsigned long long)(g_run.cpu.st_ccall + g_run.cpu.st_cfb));
    }
    { /* v0.20.12: diagnostico.txt, con la partida de arriba ya detenida */
        const char *p = "build-test/diagnostico.txt";
        diag_start(p, "prueba", NULL, NULL);
        CHECK(diag_on());
        diag_tick(&g_run, 1000000000ull);
        diag_tick(&g_run, 7000000000ull);  /* una línea */
        diag_tick(&g_run, 30000000000ull); /* otra, y 29 s sin cuadros: el estado completo */
        diag_tick(&g_run, 31000000000ull); /* no lo repite */
        for (int i = 0; i < 6; i++) {
            diag_full(&g_run, "prueba");
        }
        FILE *f = fopen(p, "r");
        CHECK(f != NULL);
        static char l[1u << 16];
        unsigned lin = 0, full = 0, hil = 0, cod = 0;
        while (f && fgets(l, sizeof(l), f)) {
            lin += strstr(l, " s · juego ") != NULL;
            full += !strncmp(l, "======== ", 9) && !strstr(l, "fin de:");
            hil += !strncmp(l, "HILOS", 5);
            cod += !strncmp(l, "CÓDIGO", 7);
        }
        if (f) {
            fclose(f);
        }
        CHECK(lin == 2 && full == 4 && hil == 4 && cod == 4);
        static Game h2;
        h2.xbe_rc = XBE_OK;
        h2.xbe.title_id = 0x4D530064;
        diag_start(p, "prueba", &h2, NULL); /* Halo 2: no cuesta nada */
        CHECK(!diag_on());
        printf("5 diagnóstico de un juego: bien\n");
    }

    /* 1') etapa 5: KeQuerySystemTime sin salir de cpu_run: dos lecturas, la
     *     segunda más tarde, y la pila y la vuelta bien */
    g_pc = 0;
    main_va = here();
    push(SCRATCH + 0x200);
    kcall("KeQuerySystemTime");
    store_eax(SCRATCH + 0x210);
    b1(0xB9); d4(5000);         /* mov ecx, 5000 */
    b1(0x49); b1(0x75); b1(0xFD); /* dec ecx; jnz -3 (que pase el tiempo) */
    push(SCRATCH + 0x208);
    kcall("KeQuerySystemTime");
    kcall("KeQueryInterruptTime");
    store_eax(SCRATCH + 0x214);
    b1(0x89); b1(0xE0); /* mov eax, esp */
    store_eax(SCRATCH + 0x218);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    {
        uint32_t esp0 = g_run.cpu.r[4];
        CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
        uint64_t t1 = rd(SCRATCH + 0x200) | (uint64_t)rd(SCRATCH + 0x204) << 32;
        uint64_t t2 = rd(SCRATCH + 0x208) | (uint64_t)rd(SCRATCH + 0x20C) << 32;
        CHECK(t1 > 0 && t2 > t1);
        CHECK(rd(SCRATCH + 0x210) == 0 && rd(SCRATCH + 0x214) > 0);
        CHECK(rd(SCRATCH + 0x218) == esp0);
        CHECK(g_run.kfast == 3 && count_calls("KeQuerySystemTime") == 0);
        printf("5 la hora sin salir de la CPU: %llu y %llu\n", (unsigned long long)t1, (unsigned long long)t2);
    }

    /* 2) evento: el trabajador espera un evento que el principal señala */
    g_pc = 0;
    worker = here();
    push(0); push(0); push_mem(SCRATCH + 0x20);
    kcall("NtWaitForSingleObject");
    store_eax(SCRATCH + 0x24);
    push(0); /* PsTerminateSystemThread(0) */
    kcall("PsTerminateSystemThread");
    main_va = here();
    /* NtCreateEvent(&h, 0, NotificationEvent, FALSE) */
    push(0); push(0); push(0); push(SCRATCH + 0x20);
    kcall("NtCreateEvent");
    push(0); push(0); push(0); push(0x0); push(worker); push(0); push(0); push(0x4000); push(0);
    push(SCRATCH);
    kcall("PsCreateSystemThreadEx");
    kcall("NtYieldExecution"); /* el trabajador corre y se queda esperando */
    push(0); push_mem(SCRATCH + 0x20);
    kcall("NtSetEvent");
    push(0); push(0); push_mem(SCRATCH);
    kcall("NtWaitForSingleObject");
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    wr(SCRATCH + 0x24, 0xFFFF);
    CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x24) == 0);
    CHECK(k.threads[1].state == KT_DEAD);

    /* 3) temporizador con DPC: el DPC escribe su contexto */
    g_pc = 0;
    uint32_t dpc_fn = here();
    b1(0x8B); b1(0x44); b1(0x24); b1(0x08); /* mov eax, [esp+8] (DeferredContext) */
    store_eax(SCRATCH + 0x30);
    b1(0xC2); b1(0x10); b1(0x00); /* ret 16 */
    main_va = here();
    push(SCRATCH + 0x60); push(dpc_fn); push(SCRATCH + 0x40);
    kcall("KeInitializeDpc"); /* (Dpc, Routine, Context) */
    push(0); push(SCRATCH + 0x80);
    kcall("KeInitializeTimerEx");
    /* KeSetTimer(Timer, DueTime = -5 ms por valor, Dpc) */
    push(SCRATCH + 0x40); push(0xFFFFFFFFu); push((uint32_t)-50000); push(SCRATCH + 0x80);
    kcall("KeSetTimer");
    /* KeWaitForSingleObject(Timer, 0, 0, 0, NULL) */
    push(0); push(0); push(0); push(0); push(SCRATCH + 0x80);
    kcall("KeWaitForSingleObject");
    store_eax(SCRATCH + 0x34);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    wr(SCRATCH + 0x34, 0xFFFF);
    CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x30) == SCRATCH + 0x60);
    CHECK(rd(SCRATCH + 0x34) == 0);
    CHECK(k.now_ns >= 5000000u && k.dpcs_run == 1);

    /* 3') el hilo sigue esperando mientras corre un DPC: al volver del DPC no se guarda su CPU en el hilo (v0.17.1
     * quedaba en el stub de vuelta del DPC: int3 en 0x80010F14) */
    g_pc = 0;
    dpc_fn = here();
    b1(0xC2); b1(0x10); b1(0x00); /* ret 16: no despierta a nadie */
    main_va = here();
    push(0); push(0); push(SCRATCH + 0xC0);
    kcall("KeInitializeEvent"); /* (Event, NotificationEvent, FALSE) */
    push(SCRATCH + 0x60); push(dpc_fn); push(SCRATCH + 0x40);
    kcall("KeInitializeDpc");
    push(0); push(SCRATCH + 0x80);
    kcall("KeInitializeTimerEx");
    push(SCRATCH + 0x40); push(0xFFFFFFFFu); push((uint32_t)-50000); push(SCRATCH + 0x80);
    kcall("KeSetTimer");
    push(SCRATCH + 0xD0); push(0); push(0); push(0); push(SCRATCH + 0xC0);
    kcall("KeWaitForSingleObject"); /* evento, 10 ms: sigue esperando cuando corre el DPC (5 ms) */
    store_eax(SCRATCH + 0x38);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    wr(SCRATCH + 0x38, 0xFFFF);
    wr(SCRATCH + 0xD0, (uint32_t)-100000);
    wr(SCRATCH + 0xD4, 0xFFFFFFFFu);
    CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x38) == 0x102); /* STATUS_TIMEOUT */
    CHECK(k.dpcs_run == 1);

    /* 3'') APC de usuario: NtQueueApcThread y NtUserIoApcDispatcher (la vuelta
     * de ReadFileEx) corren en la espera alertable, que devuelve STATUS_USER_APC */
    g_pc = 0;
    uint32_t apc_fn = here();
    b1(0x8B); b1(0x44); b1(0x24); b1(0x04);       /* mov eax, [esp+4] */
    b1(0x01); b1(0x05); d4(SCRATCH + 0x700);      /* add [cuenta], eax */
    b1(0xC2); b1(0x0C); b1(0x00);                 /* ret 12 */
    uint32_t done_fn = here();
    b1(0x8B); b1(0x44); b1(0x24); b1(0x08);       /* mov eax, [esp+8] (bytes) */
    b1(0x01); b1(0x05); d4(SCRATCH + 0x704);
    b1(0x8B); b1(0x44); b1(0x24); b1(0x0C);       /* mov eax, [esp+12] (OVERLAPPED) */
    b1(0xA3); d4(SCRATCH + 0x70C);
    b1(0xC2); b1(0x0C); b1(0x00);
    main_va = here();
    push(0); push(0); push(5); push(apc_fn); push(0xFFFFFFFEu);
    kcall("NtQueueApcThread");
    push(0); push(SCRATCH + 0x710); push(done_fn); push(k.tramp_va[232]); push(0xFFFFFFFEu);
    kcall("NtQueueApcThread");
    push(SCRATCH + 0x720); push(1); push(1);
    kcall("KeDelayExecutionThread"); /* (UserMode, Alertable, 0) */
    store_eax(SCRATCH + 0x708);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    wr(SCRATCH + 0x700, 0);
    wr(SCRATCH + 0x704, 0);
    wr(SCRATCH + 0x710, 0);
    wr(SCRATCH + 0x714, 77); /* IO_STATUS_BLOCK: éxito, 77 bytes */
    wr(SCRATCH + 0x720, 0);
    wr(SCRATCH + 0x724, 0);
    unsigned apcs0 = k.apcs_run;
    CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x700) == 5);
    CHECK(rd(SCRATCH + 0x704) == 77 && rd(SCRATCH + 0x70C) == SCRATCH + 0x710);
    CHECK(rd(SCRATCH + 0x708) == 0xC0);
    CHECK(k.apcs_run == apcs0 + 2);

    /* 4) sección crítica disputada entre dos hilos */
    g_pc = 0;
    worker = here();
    push(SCRATCH + 0x200);
    kcall("RtlEnterCriticalSection"); /* espera: el principal la tiene */
    b1(0xA1); d4(SCRATCH + 0x50);      /* mov eax, [x] */
    b1(0x40);                          /* inc eax */
    store_eax(SCRATCH + 0x50);
    push(SCRATCH + 0x200);
    kcall("RtlLeaveCriticalSection");
    b1(0x31); b1(0xC0);                /* xor eax, eax */
    b1(0xC2); b1(0x04); b1(0x00);
    main_va = here();
    push(SCRATCH + 0x200);
    kcall("RtlInitializeCriticalSection");
    push(SCRATCH + 0x200);
    kcall("RtlEnterCriticalSection");
    push(0); push(0); push(0); push(0); push(worker); push(0); push(0); push(0x4000); push(0);
    push(SCRATCH);
    kcall("PsCreateSystemThreadEx");
    kcall("NtYieldExecution");         /* el trabajador se bloquea en la sección */
    b1(0xC7); b1(0x05); d4(SCRATCH + 0x50); d4(100); /* mov dword [x], 100 */
    push(SCRATCH + 0x200);
    kcall("RtlLeaveCriticalSection");
    push(0); push(0); push_mem(SCRATCH);
    kcall("NtWaitForSingleObject");
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    CHECK(runner_slice(&g_run, 100000) == RUN_SYSTEM_STOP);
    CHECK(rd(SCRATCH + 0x50) == 101);
    CHECK((int32_t)rd(SCRATCH + 0x200 + 0x10) == -1 && rd(SCRATCH + 0x200 + 0x18) == 0);

    /* 5) bloqueo: esperar para siempre un evento que nadie señala */
    g_pc = 0;
    main_va = here();
    push(0); push(1); push(0); push(SCRATCH + 0x20);
    kcall("NtCreateEvent"); /* sincronización, sin señalar */
    push(0); push(0); push_mem(SCRATCH + 0x20);
    kcall("NtWaitForSingleObject");
    b1(0xEB); b1(0xFE);
    boot(main_va);
    CHECK(runner_slice(&g_run, 100000) == RUN_DEADLOCK);

    /* 6) reparto: dos hilos que nunca ceden se turnan por cuanto */
    g_pc = 0;
    worker = here();
    b1(0xFF); b1(0x05); d4(SCRATCH + 0x70); /* inc dword [y] */
    b1(0xEB); b1(0xF8);                      /* jmp worker */
    main_va = here();
    push(0); push(0); push(0); push(0); push(worker); push(0); push(0); push(0x4000); push(0);
    push(SCRATCH);
    kcall("PsCreateSystemThreadEx");
    uint32_t loop = here();
    b1(0xFF); b1(0x05); d4(SCRATCH + 0x74); /* inc dword [z] */
    b1(0xEB); b1((uint8_t)(loop - (here() + 1)));
    boot(main_va);
    CHECK(runner_slice(&g_run, 9000000) == RUN_ACTIVE);
    CHECK(rd(SCRATCH + 0x70) > 1000000 && rd(SCRATCH + 0x74) > 1000000);
    CHECK(count_calls("PsCreateSystemThreadEx") == 1);
}

/* ---- etapa 3c: archivos ---- */

static uint64_t calln(const char *name, unsigned n, const uint32_t *a)
{
    for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
        const KExport *e = kernel_export(o);
        if (e && !strcmp(e->name, name) && k.impl[o]) {
            KCall c = {.k = &k, .vm = &vm};
            memcpy(c.a, a, n * 4);
            return k.impl[o](&c);
        }
    }
    printf("FALLO: %s no está implementada\n", name);
    g_fail++;
    return 0xDEAD;
}

#define OA   (SCRATCH + 0x390)
#define STR  (SCRATCH + 0x380)
#define IOSB (SCRATCH + 0x3A0)
#define BUF  (SCRATCH + 0x800)

/* OBJECT_ATTRIBUTES con el nombre */
static uint32_t oa(const char *name, uint32_t root)
{
    uint16_t len = (uint16_t)strlen(name);
    vm_write(&vm, SCRATCH + 0x400, name, len);
    wr(STR, len | ((uint32_t)(len + 1) << 16));
    wr(STR + 4, SCRATCH + 0x400);
    wr(OA, root);
    wr(OA + 4, STR);
    wr(OA + 8, 0x40);
    return OA;
}

/* NtCreateFile -> handle o 0 */
static uint32_t create(const char *name, uint32_t access, uint32_t disposition, uint32_t options, uint32_t *st)
{
    uint32_t a[9] = {SCRATCH + 0x3B0, access, oa(name, 0), IOSB, 0, 0x80, 0, disposition, options};
    *st = (uint32_t)calln("NtCreateFile", 9, a);
    return *st == ST_SUCCESS ? rd(SCRATCH + 0x3B0) : 0;
}

/* v0.20.43: lo ocupado de una partición se lleva contado (recorrerla entera en la
 * SD en cada pregunta eran cientos de ms): que dé siempre lo mismo que recorrerla. */
static void cierre_tests(void);
static void ocupa_tests(void)
{
    static const char *const base = "\\Device\\Harddisk0\\Partition1\\tdata\\ocupa";
    struct { uint32_t h; int n; } ab[4] = {{0, 0}};
    unsigned s = 12345, mal = 0, hechas[8] = {0};
    CHECK(!system("mkdir -p build-test/hdd/Partition1/TDATA && rm -f build-test/hdd/Partition1/TDATA/ocupa*"));
    kio_olvida();
    CHECK(vm_alloc_at(&vm, 0x02000000u, 0x20000));
    for (int it = 0; it < 1500; it++) {
        s = s * 1103515245u + 12345u;
        unsigned x = s >> 8, op = x % 8, i = (x >> 3) % 4;
        char nm[120];
        uint32_t st = 0;
        snprintf(nm, sizeof(nm), "%s%u.bin", base, (x >> 5) % 5);
        if (op <= 1) { /* abrir: crear, abrir o crear, empezar de cero */
            static const uint32_t disp[4] = {0, 1, 3, 5};
            if (!ab[i].h) {
                ab[i].h = create(nm, 0xC0110000u, disp[(x >> 9) % 4], 0x60, &st);
                hechas[0] += ab[i].h != 0;
            }
        } else if (op <= 3 && ab[i].h) { /* escribir en cualquier lado */
            wr(SCRATCH + 0x3C0, (x >> 4) % 60000), wr(SCRATCH + 0x3C4, 0);
            uint32_t w[8] = {ab[i].h, 0, 0, 0, IOSB, 0x02000000u, (x >> 7) % 70000, SCRATCH + 0x3C0};
            hechas[1] += calln("NtWriteFile", 8, w) == ST_SUCCESS;
        } else if (op == 4 && ab[i].h) { /* fin de archivo */
            wr(SCRATCH + 0x3D0, (x >> 6) % 90000), wr(SCRATCH + 0x3D4, 0);
            uint32_t e[5] = {ab[i].h, IOSB, SCRATCH + 0x3D0, 8, 20};
            hechas[2] += calln("NtSetInformationFile", 5, e) == ST_SUCCESS;
        } else if (op == 5 && ab[i].h) { /* cerrar, a veces borrándolo */
            if (x & 0x4000) {
                wr(SCRATCH + 0x3D0, 1);
                uint32_t d[5] = {ab[i].h, IOSB, SCRATCH + 0x3D0, 1, 13};
                hechas[3] += calln("NtSetInformationFile", 5, d) == ST_SUCCESS;
            }
            call("NtClose", ab[i].h, 0, 0, 0, 0);
            ab[i].h = 0;
        } else if (op == 6) { /* borrar por el nombre */
            uint32_t d[1] = {oa(nm, 0)};
            hechas[4] += calln("NtDeleteFile", 1, d) == ST_SUCCESS;
        } else if (op == 7 && ab[i].h) { /* cambiar de nombre, encima de otro */
            uint32_t in = SCRATCH + 0x1000, str = SCRATCH + 0x1100;
            size_t l = strlen(nm);
            vm_write(&vm, str, nm, l + 1);
            wr(in, 1), wr(in + 4, 0), wr(in + 8, (uint32_t)(l | (l + 1) << 16)), wr(in + 12, str);
            uint32_t r[5] = {ab[i].h, IOSB, in, 16, 10};
            hechas[5] += calln("NtSetInformationFile", 5, r) == ST_SUCCESS;
        }
        if (it % 3 == 0) { /* preguntar cuánto queda */
            uint32_t raiz = create("\\Device\\Harddisk0\\Partition1\\", 0x80100000u, 1, 0x21, &st);
            uint32_t v[5] = {raiz, IOSB, SCRATCH + 0x3E0, 24, 3};
            CHECK(raiz && calln("NtQueryVolumeInformationFile", 5, v) == ST_SUCCESS);
            call("NtClose", raiz, 0, 0, 0, 0);
        }
        const int nom = kio_nombres_error(); /* v0.20.66: lo guardado de las carpetas, igual que ellas */
        if (nom && mal++ < 5) {
            printf("  nombres: paso %d, operación %u: %d\n", it, op, nom);
        }
        int64_t dif = kio_ocupa_error(&k, 1);
        if (dif && mal++ < 5) {
            printf("  ocupa: paso %d, operación %u: %lld\n", it, op, (long long)dif);
        }
    }
    for (int i = 0; i < 4; i++) {
        if (ab[i].h) {
            call("NtClose", ab[i].h, 0, 0, 0, 0);
        }
    }
    CHECK(!mal && !kio_ocupa_error(&k, 1));
    {
        /* carpetas: hacer, meter algo, cambiarla de nombre con mayúsculas, borrar */
        static const char *const d0 = "\\Device\\Harddisk0\\Partition1\\tdata\\ocupaD", *const d1 = "\\Device\\Harddisk0\\Partition1\\TDATA\\OcupaE";
        char nm[160];
        uint32_t st = 0, h;
        for (int v = 0; v < 6; v++) {
            h = create(d0, 0xC0110000u, 2, 0x21, &st);
            CHECK(h && st == ST_SUCCESS);
            for (int f = 0; f < 5; f++) {
                snprintf(nm, sizeof(nm), "%s\\F%d.bin", d0, f);
                uint32_t a = create(nm, 0xC0110000u, 2, 0x60, &st);
                CHECK(a && st == ST_SUCCESS);
                call("NtClose", a, 0, 0, 0, 0);
                snprintf(nm, sizeof(nm), "%s\\f%d.BIN", d0, f);
                a = create(nm, 0xC0110000u, 1, 0x60, &st);
                CHECK(a && st == ST_SUCCESS);
                call("NtClose", a, 0, 0, 0, 0);
                CHECK(!create(nm, 0xC0110000u, 2, 0x60, &st) && st == 0xC0000035u);
            }
            uint32_t in = SCRATCH + 0x1000, str = SCRATCH + 0x1100;
            size_t l = strlen(d1);
            vm_write(&vm, str, d1, l + 1);
            wr(in, 1), wr(in + 4, 0), wr(in + 8, (uint32_t)(l | (l + 1) << 16)), wr(in + 12, str);
            uint32_t r[5] = {h, IOSB, in, 16, 10};
            CHECK(calln("NtSetInformationFile", 5, r) == ST_SUCCESS);
            call("NtClose", h, 0, 0, 0, 0);
            CHECK(!kio_nombres_error());
            for (int f = 0; f < 5; f++) {
                snprintf(nm, sizeof(nm), "%s\\F%d.bin", d0, f);
                CHECK(!create(nm, 0xC0110000u, 1, 0x60, &st) && st == 0xC000003Au);
                snprintf(nm, sizeof(nm), "%s\\F%d.bin", d1, f);
                uint32_t d[1] = {oa(nm, 0)};
                CHECK(calln("NtDeleteFile", 1, d) == ST_SUCCESS);
                CHECK(!create(nm, 0xC0110000u, 1, 0x60, &st) && st == 0xC0000034u);
            }
            uint32_t d[1] = {oa(d1, 0)};
            CHECK(calln("NtDeleteFile", 1, d) == ST_SUCCESS && !kio_nombres_error());
        }
        uint64_t leidas, dadas;
        kio_nombres(&leidas, &dadas);
        printf("3m nombres de las carpetas: %llu leídas, %llu veces sin leerlas\n", (unsigned long long)leidas, (unsigned long long)dadas);
        CHECK(dadas > leidas * 5);
    }
    printf("3m lo ocupado de una partición: %u abiertos, %u escrituras, %u fines, %u y %u borrados, %u nombres: %u distintos\n",
           hechas[0], hechas[1], hechas[2], hechas[3], hechas[4], hechas[5], mal);
    CHECK(hechas[0] > 50 && hechas[1] > 50 && hechas[2] > 20 && hechas[3] > 10 && hechas[4] > 20 && hechas[5] > 20);
    CHECK(!system("rm -f build-test/hdd/Partition1/TDATA/ocupa*"));
    kio_olvida();
}

/* v0.20.44: una caché del disco para cada uno de siete juegos (en la consola, 3) */
static void cache_tests(void)
{
    uint32_t st;
    bool vacia;
    CHECK(rd(kernel_data_va(&k, "HalDiskCachePartitionCount")) == K_CACHES && K_CACHES == 7);
    CHECK(!system("rm -rf build-test/hdd/Partition[3-9] build-test/hdd/raw-partition[3-9].bin"));
    kio_set_media(&k, k.disc, "build-test/hdd");
    CHECK(kio_cache(&vacia) == 0 && !vacia);
    for (int p = 3; p < 3 + K_CACHES; p++) {
        char nm[80];
        snprintf(nm, sizeof(nm), "\\Device\\Harddisk0\\Partition%d\\x.bin", p);
        uint32_t h = create(nm, 0xC0100000u, 2, 0x60, &st);
        CHECK(h && st == ST_SUCCESS && kio_cache(&vacia) == p && !vacia);
        call("NtClose", h, 0, 0, 0, 0);
    }
    CHECK(!create("\\Device\\Harddisk0\\Partition10\\x.bin", 0xC0100000u, 2, 0x60, &st));
    /* XapiFormatFATVolume: el superbloque FATX, en crudo; vacía esa y nada más */
    uint32_t h = create("\\Device\\Harddisk0\\Partition9", 0xC0100000u, 1, 0x10, &st);
    CHECK(h && st == ST_SUCCESS);
    vm_write(&vm, SCRATCH + 0x1000, "FATX\1\2\3\4\40\0\0\0", 12);
    wr(SCRATCH + 0x3C0, 0), wr(SCRATCH + 0x3C4, 0);
    uint32_t w[8] = {h, 0, 0, 0, IOSB, SCRATCH + 0x1000, 512, SCRATCH + 0x3C0};
    CHECK(calln("NtWriteFile", 8, w) == ST_SUCCESS);
    uint32_t v[5] = {h, IOSB, SCRATCH + 0x3E0, 24, 3};
    CHECK(calln("NtQueryVolumeInformationFile", 5, v) == ST_SUCCESS && rd(SCRATCH + 0x3E0) == 0x2EE00000u / 0x4000u);
    call("NtClose", h, 0, 0, 0, 0);
    kio_cache(&vacia);
    CHECK(vacia && access("build-test/hdd/Partition9/x.bin", F_OK) != 0 && access("build-test/hdd/Partition8/x.bin", F_OK) == 0);
    CHECK(!system("rm -rf build-test/hdd/Partition[3-9] build-test/hdd/raw-partition[3-9].bin"));
    kio_set_media(&k, k.disc, "build-test/hdd");
}

static void io_tests(const char *iso)
{
    static XDisc disc;
    vm_free(&vm);
    memset(&k, 0, sizeof(k));
    CHECK(vm_init(&vm));
    CHECK(kernel_init(&k, &vm));
    CHECK(vm_alloc_at(&vm, SCRATCH, 0x2000));
    CHECK(xdisc_open(&disc, iso));
    kio_set_media(&k, &disc, "build-test/hdd");
    uint32_t st;

    /* abrir y leer del disco por D: */
    uint32_t h = create("\\??\\D:\\default.xbe", 0x80100000u, 1, 0x60, &st);
    CHECK(st == ST_SUCCESS && h);
    uint32_t r[8] = {h, 0, 0, 0, IOSB, BUF, 4, 0};
    CHECK(calln("NtReadFile", 8, r) == ST_SUCCESS && rd(IOSB + 4) == 4);
    char magic[5] = {0};
    vm_read(&vm, BUF, magic, 4);
    CHECK(!strcmp(magic, "XBEH"));
    uint32_t q[5] = {h, IOSB, BUF, 0x18, 5};
    CHECK(calln("NtQueryInformationFile", 5, q) == ST_SUCCESS && rd(BUF + 8) > 0x1000);
    CHECK(calln("NtClose", 1, &h) == ST_SUCCESS);
    CHECK(k.files_open == 0);
    /* lo que no está, con su estado */
    create("\\??\\D:\\nada.bin", 0x80000000u, 1, 0, &st);
    CHECK(st == 0xC0000034u);
    create("\\??\\Q:\\x", 0x80000000u, 1, 0, &st);
    CHECK(st == 0xC000003Au);
    /* escribir en el disco: protegido */
    create("\\Device\\CdRom0\\x.txt", 0x40000000u, 2, 0, &st);
    CHECK(st == 0xC00000A2u);

    /* carpeta del disco: listar media\ */
    h = create("\\??\\D:\\media", 0x80000000u, 1, 0x21, &st);
    CHECK(st == ST_SUCCESS);
    uint32_t d[10] = {h, 0, 0, 0, IOSB, BUF, 0x200, 1, 0, 1};
    CHECK(calln("NtQueryDirectoryFile", 10, d) == ST_SUCCESS);
    char name[16] = {0};
    vm_read(&vm, BUF + 0x40, name, rd(BUF + 0x3C) < 15 ? rd(BUF + 0x3C) : 15);
    CHECK(!strcmp(name, "leeme.txt") && rd(BUF + 0x28) == 28);
    d[9] = 0;
    CHECK(calln("NtQueryDirectoryFile", 10, d) == 0x80000006u);
    calln("NtClose", 1, &h);

    /* volumen del disco: GDFX */
    h = create("\\Device\\CdRom0", 0x80000000u, 1, 0x20, &st);
    CHECK(st == ST_SUCCESS);
    uint32_t v[5] = {h, IOSB, BUF, 0x20, 5};
    CHECK(calln("NtQueryVolumeInformationFile", 5, v) == ST_SUCCESS);
    vm_read(&vm, BUF + 12, magic, 4);
    CHECK(!strcmp(magic, "GDFX"));
    calln("NtClose", 1, &h);

    /* disco duro: carpeta, archivo, escribir, leer, renombrar, borrar */
    h = create("\\Device\\Harddisk0\\Partition1\\TDATA", 0xC0000000u, 3, 0x21, &st);
    CHECK(st == ST_SUCCESS);
    calln("NtClose", 1, &h);
    h = create("\\Device\\Harddisk0\\Partition1\\tdata\\prueba.bin", 0xC0000000u, 5, 0x60, &st);
    CHECK(st == ST_SUCCESS && rd(IOSB + 4) != 1);
    vm_write(&vm, BUF, "XboxNX", 6);
    uint32_t w[8] = {h, 0, 0, 0, IOSB, BUF, 6, 0};
    CHECK(calln("NtWriteFile", 8, w) == ST_SUCCESS && rd(IOSB + 4) == 6);
    wr(SCRATCH + 0x3C0, 2);
    wr(SCRATCH + 0x3C4, 0);
    uint32_t r2[8] = {h, 0, 0, 0, IOSB, BUF + 0x100, 16, SCRATCH + 0x3C0};
    CHECK(calln("NtReadFile", 8, r2) == ST_SUCCESS && rd(IOSB + 4) == 4);
    vm_read(&vm, BUF + 0x100, magic, 4);
    CHECK(!memcmp(magic, "oxNX", 4));
    calln("NtClose", 1, &h);
    {
        /* etapa 5: lectura grande directo a la RAM, cruzando páginas (unas
         * seguidas en la RAM física y otras no) */
        const uint32_t BIG = 0x00E00000u, NB = 5 * 4096 + 123;
        CHECK(vm_alloc_at(&vm, BIG, 0x2000));
        CHECK(vm_alloc_at(&vm, BIG + 0x2000, 0x4000));
        static uint8_t pat[5 * 4096 + 123], back[5 * 4096 + 123];
        for (uint32_t i = 0; i < NB; i++) {
            pat[i] = (uint8_t)(i * 7 + (i >> 9));
        }
        uint32_t hb = create("\\Device\\Harddisk0\\Partition1\\tdata\\grande.bin", 0xC0000000u, 5, 0x60, &st);
        CHECK(st == ST_SUCCESS);
        vm_write(&vm, BIG, pat, NB);
        uint32_t wb[8] = {hb, 0, 0, 0, IOSB, BIG, NB, 0};
        CHECK(calln("NtWriteFile", 8, wb) == ST_SUCCESS && rd(IOSB + 4) == NB);
        memset(back, 0, sizeof(back));
        vm_write(&vm, BIG, back, NB);
        wr(SCRATCH + 0x3C0, 0);
        wr(SCRATCH + 0x3C4, 0);
        uint32_t rb[8] = {hb, 0, 0, 0, IOSB, BIG + 5, NB - 5, SCRATCH + 0x3C0};
        CHECK(calln("NtReadFile", 8, rb) == ST_SUCCESS && rd(IOSB + 4) == NB - 5);
        vm_read(&vm, BIG + 5, back, NB - 5);
        CHECK(!memcmp(back, pat, NB - 5));
        calln("NtClose", 1, &hb);
        uint32_t delb[1] = {oa("\\Device\\Harddisk0\\Partition1\\tdata\\grande.bin", 0)};
        CHECK(calln("NtDeleteFile", 1, delb) == ST_SUCCESS);
    }
    {
        /* v0.18.69: la caché de lecturas. Un archivo de 12 MB (más que la
         * caché de la PC: se echan bloques) escrito en trozos de todos los
         * tamaños, leído y reescrito al azar, truncado y alargado: siempre
         * lo mismo que un búfer de referencia. Y lecturas del disco contra
         * xdisc_read directo. */
        const uint32_t WIN = 0x01000000u, WN = 1u << 20, FS = 12u << 20;
        CHECK(vm_alloc_at(&vm, WIN, WN));
        uint8_t *ref = calloc(FS + WN, 1), *tmp = malloc(WN);
        uint32_t seed = 12345;
#define RNDX() (seed = seed * 1103515245u + 12345u, seed >> 8)
        for (uint32_t i = 0; i < FS; i++) {
            ref[i] = (uint8_t)(RNDX() >> 3);
        }
        uint32_t hc = create("\\Device\\Harddisk0\\Partition1\\tdata\\cache.bin", 0xC0000000u, 5, 0x60, &st);
        CHECK(st == ST_SUCCESS);
        uint32_t fsize = 0;
        for (uint32_t off = 0; off < FS;) {
            uint32_t n = 1 + RNDX() % (3 * 65536 + 777);
            if (off + n > FS) {
                n = FS - off;
            }
            vm_write(&vm, WIN, ref + off, n);
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            uint32_t wc[8] = {hc, 0, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
            CHECK(calln("NtWriteFile", 8, wc) == ST_SUCCESS && rd(IOSB + 4) == n);
            off += n;
            fsize = off;
        }
        int bad = 0;
        for (int it = 0; it < 900; it++) {
            uint32_t kind = RNDX() % 10;
            uint32_t off = RNDX() % (fsize + 1000), n = 1 + RNDX() % (kind < 2 ? WN : 140000);
            if (n > WN) {
                n = WN;
            }
            if (kind == 9) { /* escribir (a veces pasado el final: un hueco con ceros) */
                if (off > fsize + 100000) {
                    off = fsize + RNDX() % 100000;
                }
                if (off >= FS) {
                    off = FS - 1;
                }
                for (uint32_t i = 0; i < n; i++) {
                    ref[off + i] = (uint8_t)RNDX();
                }
                if (off + n > FS + WN) {
                    n = FS + WN - off;
                }
                vm_write(&vm, WIN, ref + off, n);
                wr(SCRATCH + 0x3C0, off);
                wr(SCRATCH + 0x3C4, 0);
                uint32_t wc[8] = {hc, 0, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
                CHECK(calln("NtWriteFile", 8, wc) == ST_SUCCESS);
                if (off + n > fsize) {
                    fsize = off + n;
                }
                continue;
            }
            if (kind == 8 && it % 5 == 0) { /* truncar o alargar con ceros (fin de archivo) */
                uint32_t ns = fsize / 2 + RNDX() % (fsize / 2 + 300000);
                if (ns > FS) {
                    ns = FS;
                }
                wr(BUF, ns);
                wr(BUF + 4, 0);
                uint32_t si[5] = {hc, IOSB, BUF, 8, 20};
                CHECK(calln("NtSetInformationFile", 5, si) == ST_SUCCESS);
                if (ns < fsize) {
                    memset(ref + ns, 0, FS + WN - ns);
                }
                fsize = ns;
                continue;
            }
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            memset(tmp, 0xEE, n);
            vm_write(&vm, WIN, tmp, n);
            uint32_t rc[8] = {hc, 0, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
            uint32_t r0 = (uint32_t)calln("NtReadFile", 8, rc);
            uint32_t want = off >= fsize ? 0 : (fsize - off < n ? fsize - off : n);
            if (off >= fsize) {
                bad += r0 != 0xC0000011u && !(n == 0);
                continue;
            }
            vm_read(&vm, WIN, tmp, want);
            if (r0 != ST_SUCCESS || rd(IOSB + 4) != want || memcmp(tmp, ref + off, want)) {
                if (bad++ < 3) {
                    printf("caché: lectura %d en %u de %u (tamaño %u) distinta\n", it, off, n, fsize);
                }
            }
        }
        CHECK(bad == 0);
        /* en orden, de a 40000 bytes (lee por adelantado) */
        for (uint32_t off = 0; off + 40000 <= fsize && off < (3u << 20); off += 40000) {
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            uint32_t rc[8] = {hc, 0, 0, 0, IOSB, WIN, 40000, SCRATCH + 0x3C0};
            CHECK(calln("NtReadFile", 8, rc) == ST_SUCCESS && rd(IOSB + 4) == 40000);
            vm_read(&vm, WIN, tmp, 40000);
            bad += memcmp(tmp, ref + off, 40000) != 0;
        }
        CHECK(bad == 0);
        calln("NtClose", 1, &hc);
        uint32_t delc[1] = {oa("\\Device\\Harddisk0\\Partition1\\tdata\\cache.bin", 0)};
        CHECK(calln("NtDeleteFile", 1, delc) == ST_SUCCESS);
        /* el disco: default.xbe en trozos al azar */
        XDiscFile xf;
        CHECK(xdisc_find(&disc, "default.xbe", &xf));
        { /* v0.20.49: las carpetas se leen una vez */
            extern unsigned xdisc_dirs_leidas;
            XDiscFile nada;
            unsigned n0 = xdisc_dirs_leidas;
            for (int i = 0; i < 100; i++) {
                CHECK(!xdisc_find(&disc, "no_esta.bin", &nada));
                CHECK(xdisc_find(&disc, "DEFAULT.XBE", &nada) && nada.sector == xf.sector && nada.size == xf.size);
            }
            CHECK(xdisc_dirs_leidas == n0);
        }
        uint32_t hx = create("\\??\\D:\\default.xbe", 0x80100000u, 1, 0x60, &st);
        CHECK(st == ST_SUCCESS);
        int badd = 0;
        for (int it = 0; it < 300 && xf.size; it++) {
            uint32_t off = RNDX() % xf.size, n = 1 + RNDX() % 70000;
            if (off + n > xf.size) {
                n = xf.size - off;
            }
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            uint32_t rc[8] = {hx, 0, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
            CHECK(calln("NtReadFile", 8, rc) == ST_SUCCESS && rd(IOSB + 4) == n);
            vm_read(&vm, WIN, tmp, n);
            uint8_t *dir = malloc(n);
            badd += !xdisc_read(&disc, &xf, off, dir, n) || memcmp(dir, tmp, n);
            free(dir);
        }
        CHECK(badd == 0);
        calln("NtClose", 1, &hx);
        uint64_t ram, hit, miss;
        kio_cache_stats(&ram, &hit, &miss);
        CHECK(hit > 0 && miss > 0 && ram <= (8u << 20));
        printf("3c caché de lecturas: %.1f MB de la RAM, %.1f MB del archivo, %.1f MB guardados\n", hit / 1048576.0,
               miss / 1048576.0, ram / 1048576.0);
        free(ref);
        free(tmp);
#undef RNDX
    }
    {
        /* v0.18.71: lecturas asíncronas. Un archivo escrito por fuera (no
         * está en la caché), abierto sin E/S síncrona, leído con evento:
         * STATUS_PENDING, y al terminar los datos, el IOSB y el evento.
         * Una escritura entre medio de una lectura en curso no deja datos
         * viejos en la caché. */
        const uint32_t WIN = 0x01000000u, FS = 3u << 20;
        uint8_t *ref = malloc(FS), *tmp = malloc(1u << 20);
        for (uint32_t i = 0; i < FS; i++) {
            ref[i] = (uint8_t)(i * 2654435761u >> 13);
        }
        FILE *hf = fopen("build-test/hdd/Partition1/TDATA/async.bin", "wb");
        CHECK(hf && fwrite(ref, 1, FS, hf) == FS);
        if (hf) {
            fclose(hf);
        }
        kio_olvida();
        CHECK(call("NtCreateEvent", SCRATCH + 0x20, 0, 0, 0, 0) == ST_SUCCESS); /* de notificación */
        uint32_t he = rd(SCRATCH + 0x20);
        uint32_t ha = create("\\Device\\Harddisk0\\Partition1\\tdata\\async.bin", 0xC0000000u, 1, 0x40, &st);
        CHECK(st == ST_SUCCESS && he);
        int pend = 0, bad = 0;
        uint32_t seed = 777;
        {
            /* escribir mientras hay una lectura en curso (nada en la caché todavía) */
            uint32_t wo = 65536u * 7;
            wr(SCRATCH + 0x3C0, wo);
            wr(SCRATCH + 0x3C4, 0);
            wr(IOSB, 0xDEAD);
            uint32_t rc8[8] = {ha, he, 0, 0, IOSB, WIN, 140000, SCRATCH + 0x3C0};
            call("NtSetEvent", he, 0, 0, 0, 0); /* señalado de antes: la lectura lo apaga */
            uint32_t r1 = (uint32_t)calln("NtReadFile", 8, rc8);
            CHECK(r1 == 0x103u && rd(IOSB) == ST_SUCCESS && rd(IOSB + 4) == 140000); /* v0.20.9: la SD no se abre otra vez */
            uint32_t evobj = kob_lookup(&k, he, NULL);
            CHECK(evobj && rd(evobj + 4) == 1);
            {
                /* y el del objeto archivo, si no hay evento */
                uint32_t fo = kob_lookup(&k, ha, NULL);
                CHECK(fo);
                wr(fo + K_FO_EVENT + 4, 1);
                wr(SCRATCH + 0x3C0, 65536u * 30);
                uint32_t rc2[8] = {ha, 0, 0, 0, SCRATCH + 0x3E0, WIN + 0xC0000, 4096, SCRATCH + 0x3C0};
                uint32_t r2 = (uint32_t)calln("NtReadFile", 8, rc2);
                CHECK(r2 != 0x103u || rd(SCRATCH + 0x3E0) != 0x103u || rd(fo + K_FO_EVENT + 4) == 0);
                for (int w = 0; w < 12000 && rd(SCRATCH + 0x3E0) == 0x103u; w++) {
                    kio_async_wait(&k, 5000000u);
                }
                CHECK(rd(fo + K_FO_EVENT + 4) == 1);
                wr(SCRATCH + 0x3C0, wo);
            }
            for (uint32_t q = 0; q < 70000; q++) {
                ref[wo + 65536 + q] ^= 0x5A; /* desde la mitad de lo que se está leyendo */
            }
            vm_write(&vm, WIN + 0x80000, ref + wo + 65536, 70000);
            wr(SCRATCH + 0x3C0, wo + 65536);
            uint32_t wc[8] = {ha, 0, 0, 0, SCRATCH + 0x3D0, WIN + 0x80000, 70000, SCRATCH + 0x3C0};
            uint32_t w0 = (uint32_t)calln("NtWriteFile", 8, wc);
            CHECK(w0 == ST_SUCCESS || w0 == 0x103u);
            for (int w = 0; w < 12000 && rd(IOSB) == 0x103u; w++) {
                kio_async_wait(&k, 5000000u);
            }
            kio_sync();
        }
        for (int it = 0; it < 60; it++) {
            seed = seed * 1103515245u + 12345u;
            uint32_t off = (seed >> 8) % (FS - 1), n = 1 + (seed >> 3) % 300000;
            if (off + n > FS) {
                n = FS - off;
            }
            call("NtClearEvent", he, 0, 0, 0, 0);
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            wr(IOSB, 0xDEAD);
            uint32_t rc8[8] = {ha, he, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
            uint32_t r0 = (uint32_t)calln("NtReadFile", 8, rc8);
            if (r0 == 0x103u) {
                pend++;
                bad += rd(IOSB) != 0x103u && rd(IOSB) != ST_SUCCESS;
                for (int w = 0; w < 12000 && rd(IOSB) == 0x103u; w++) {
                    kio_async_wait(&k, 5000000u);
                }
            } else {
                bad += r0 != ST_SUCCESS;
            }
            uint32_t got = rd(IOSB + 4);
            vm_read(&vm, WIN, tmp, n);
            uint32_t prev = 0xFF;
            call("NtSetEvent", he, SCRATCH + 0x24, 0, 0, 0); /* devuelve el estado de antes */
            prev = rd(SCRATCH + 0x24);
            if (rd(IOSB) != ST_SUCCESS || got != n || memcmp(tmp, ref + off, n) || prev != 1) {
                if (bad++ < 3) {
                    printf("asíncrona %d: en %u de %u: estado %08X, %u bytes, evento %u\n", it, off, n, rd(IOSB), got,
                           prev);
                }
            }
        }
        /* lo escrito, leído de nuevo (de la caché o de la SD, nunca lo viejo) */
        for (uint32_t off = 0; off < 40u * 65536u; off += 65536u) {
            wr(SCRATCH + 0x3C0, off);
            wr(SCRATCH + 0x3C4, 0);
            uint32_t rc8[8] = {ha, he, 0, 0, IOSB, WIN, 65536, SCRATCH + 0x3C0};
            uint32_t r0 = (uint32_t)calln("NtReadFile", 8, rc8);
            for (int w = 0; w < 12000 && r0 == 0x103u && rd(IOSB) == 0x103u; w++) {
                kio_async_wait(&k, 5000000u);
            }
            vm_read(&vm, WIN, tmp, 65536);
            if (memcmp(tmp, ref + off, 65536)) {
                uint32_t q = 0;
                while (tmp[q] == ref[off + q]) {
                    q++;
                }
                if (bad++ < 3) {
                    printf("releída en %u: distinta desde +%u (r0 %08X, iosb %08X %u)\n", off, q, r0, rd(IOSB),
                           rd(IOSB + 4));
                }
            }
        }
        CHECK(bad == 0);
        CHECK(pend == 60);
        {
            /* el disco: lecturas en segundo plano mientras el hilo principal
             * también lee la imagen (v0.18.71 compartía la posición del
             * archivo entre los dos hilos: datos de otro sitio) */
            XDiscFile xf;
            CHECK(xdisc_find(&disc, "default.xbe", &xf));
            uint32_t hd = create("\\??\\D:\\default.xbe", 0x80100000u, 1, 0x40, &st);
            CHECK(st == ST_SUCCESS);
            uint8_t *want = malloc(xf.size), *mine = malloc(65536);
            CHECK(xdisc_read(&disc, &xf, 0, want, xf.size));
            int dbad = 0;
            for (int it = 0; it < 40 && xf.size > 4096; it++) {
                uint32_t off = (uint32_t)(it * 2048u) % (xf.size / 2048u * 2048u), n = 2048u * (1 + it % 16);
                if (off + n > xf.size) {
                    n = (xf.size - off) / 2048u * 2048u;
                }
                if (!n) {
                    continue;
                }
                rc_test_forget_disc();
                wr(SCRATCH + 0x3C0, off);
                wr(SCRATCH + 0x3C4, 0);
                wr(IOSB, 0xDEAD);
                uint32_t rc8[8] = {hd, he, 0, 0, IOSB, WIN, n, SCRATCH + 0x3C0};
                calln("NtReadFile", 8, rc8);
                for (int z = 0; z < 20; z++) { /* el hilo principal lee mientras */
                    uint32_t mo = (uint32_t)((z * 7919u + it * 104729u) % (xf.size > 65536 ? xf.size - 65536 : 1));
                    uint32_t mn = xf.size < 65536 ? xf.size : 65536;
                    dbad += !xdisc_read(&disc, &xf, mo, mine, mn) || memcmp(mine, want + mo, mn) != 0;
                }
                for (int w = 0; w < 12000 && rd(IOSB) == 0x103u; w++) {
                    kio_async_wait(&k, 5000000u);
                }
                vm_read(&vm, WIN, tmp, n);
                dbad += rd(IOSB) != ST_SUCCESS || memcmp(tmp, want + off, n) != 0;
            }
            if (dbad) {
                printf("disco en segundo plano: %d lecturas distintas\n", dbad);
            }
            CHECK(dbad == 0 && kio_async_count() > 0);
            calln("NtClose", 1, &hd);
            free(want);
            free(mine);
        }
        printf("3c lecturas asíncronas: %d de 60 del disco duro, %llu del disco en segundo plano\n", pend,
               (unsigned long long)kio_async_count());
        calln("NtClose", 1, &ha);
        remove("build-test/hdd/Partition1/TDATA/async.bin");
        { /* v0.20.9: lo que hace el instalador de la actualización, con las reglas de la SD */
            uint32_t h1 = create("\\Device\\Harddisk0\\Partition1\\tdata\\$t", 0x100001u, 3, 0x4021, &st);
            CHECK(st == ST_SUCCESS);
            calln("NtClose", 1, &h1);
            h1 = create("\\Device\\Harddisk0\\Partition1\\tdata\\$t\\cache.xcd", 0xC0100080u, 5, 0x40, &st);
            CHECK(st == ST_SUCCESS);
            vm_write(&vm, WIN, ref, 0x2000);
            wr(SCRATCH + 0x3C0, 0x1600), wr(SCRATCH + 0x3C4, 0);
            uint32_t ef[5] = {h1, IOSB, SCRATCH + 0x3C0, 8, 20};
            CHECK(calln("NtSetInformationFile", 5, ef) == ST_SUCCESS);
            wr(SCRATCH + 0x3C0, 0);
            uint32_t w8[8] = {h1, he, 0, 0, IOSB, WIN, 0x1600, SCRATCH + 0x3C0};
            CHECK(calln("NtWriteFile", 8, w8) == ST_SUCCESS);
            wr(SCRATCH + 0x3C0, 0xA00);
            uint32_t r8[8] = {h1, he, 0, 0, IOSB, WIN + 0x4000, 0x8200, SCRATCH + 0x3C0};
            CHECK(calln("NtReadFile", 8, r8) == 0x103u && rd(IOSB) == ST_SUCCESS && rd(IOSB + 4) == 0xC00);
            vm_read(&vm, WIN + 0x4000, tmp, 0xC00);
            CHECK(!memcmp(tmp, ref + 0xA00, 0xC00));
            /* otra vez abierto, a la vez: ve lo mismo, y cerrar uno deja el otro */
            uint32_t h2 = create("\\Device\\Harddisk0\\Partition1\\tdata\\$t\\cache.xcd", 0x80100080u, 1, 0x60, &st);
            CHECK(st == ST_SUCCESS);
            calln("NtClose", 1, &h1);
            r8[0] = h2;
            CHECK(calln("NtReadFile", 8, r8) == ST_SUCCESS && rd(IOSB + 4) == 0xC00);
            /* renombrar la carpeta con el archivo abierto dentro */
            uint32_t hd = create("\\Device\\Harddisk0\\Partition1\\tdata\\$t", 0x110000u, 1, 0x4021, &st);
            CHECK(st == ST_SUCCESS);
            static const char nn[] = "\\Device\\Harddisk0\\Partition1\\tdata\\$u";
            vm_write(&vm, SCRATCH + 0x440, nn, sizeof(nn));
            wr(SCRATCH + 0x400, 0), wr(SCRATCH + 0x404, 0);
            wr(SCRATCH + 0x408, (uint32_t)(sizeof(nn) - 1) | (uint32_t)sizeof(nn) << 16), wr(SCRATCH + 0x40C, SCRATCH + 0x440);
            uint32_t rn[5] = {hd, IOSB, SCRATCH + 0x400, 16, 10};
            CHECK(calln("NtSetInformationFile", 5, rn) == ST_SUCCESS);
            calln("NtClose", 1, &hd);
            CHECK(calln("NtReadFile", 8, r8) == ST_SUCCESS && rd(IOSB + 4) == 0xC00);
            calln("NtClose", 1, &h2);
            CHECK(remove("build-test/hdd/Partition1/TDATA/$u/cache.xcd") == 0 && rmdir("build-test/hdd/Partition1/TDATA/$u") == 0);
        }
        free(ref);
        free(tmp);
    }
    FILE *hf = fopen("build-test/hdd/Partition1/TDATA/prueba.bin", "rb");
    CHECK(hf != NULL);
    if (hf) {
        fclose(hf);
    }
    /* T: como enlace a la carpeta */
    wr(SCRATCH + 0x300, 4 | (5u << 16));
    wr(SCRATCH + 0x304, SCRATCH + 0x310);
    vm_write(&vm, SCRATCH + 0x310, "\\??\\T:", 6);
    const char *tgt = "\\Device\\Harddisk0\\Partition1\\TDATA";
    wr(SCRATCH + 0x320, (uint32_t)strlen(tgt) | ((uint32_t)(strlen(tgt) + 1) << 16));
    wr(SCRATCH + 0x324, SCRATCH + 0x330);
    vm_write(&vm, SCRATCH + 0x330, tgt, strlen(tgt));
    wr(SCRATCH + 0x300, 6 | (7u << 16));
    uint32_t l[2] = {SCRATCH + 0x300, SCRATCH + 0x320};
    CHECK(calln("IoCreateSymbolicLink", 2, l) == ST_SUCCESS);
    h = create("\\??\\T:\\PRUEBA.BIN", 0x80000000u, 1, 0x60, &st);
    CHECK(st == ST_SUCCESS); /* sin distinguir mayúsculas */
    uint32_t q2[5] = {h, IOSB, BUF, 0x18, 5};
    CHECK(calln("NtQueryInformationFile", 5, q2) == ST_SUCCESS && rd(BUF + 8) == 6);
    calln("NtClose", 1, &h);
    uint32_t del[1] = {oa("\\??\\T:\\prueba.bin", 0)};
    CHECK(calln("NtDeleteFile", 1, del) == ST_SUCCESS);
    hf = fopen("build-test/hdd/Partition1/TDATA/prueba.bin", "rb");
    CHECK(hf == NULL);
    /* crear donde falta la carpeta */
    create("\\Device\\Harddisk0\\Partition1\\no\\x.bin", 0xC0000000u, 2, 0, &st);
    CHECK(st == 0xC000003Au);
    /* partición 0 cruda: ceros */
    h = create("\\Device\\Harddisk0\\Partition0", 0x80000000u, 1, 0x20, &st);
    CHECK(st == ST_SUCCESS);
    wr(BUF, 0xFFFFFFFFu);
    uint32_t r3[8] = {h, 0, 0, 0, IOSB, BUF, 512, 0};
    CHECK(calln("NtReadFile", 8, r3) == ST_SUCCESS && rd(BUF) == 0);
    uint32_t io[10] = {h, 0, 0, 0, IOSB, 0x00074004u, 0, 0, BUF, 32};
    CHECK(calln("NtDeviceIoControlFile", 10, io) == ST_SUCCESS && rd(IOSB + 4) == 32);
    calln("NtClose", 1, &h);
    CHECK(k.files_open == 0);
    printf("3c archivos: %u lecturas, %llu bytes, %u escrituras\n", k.reads, (unsigned long long)k.bytes_read,
           k.writes);
    xdisc_close(&disc);
    ocupa_tests();
    cierre_tests();
    cache_tests();
}

/* ---- etapa 3d: sistema ---- */
/* Bloques decodificados: código que se modifica a sí mismo (la escritura
 * en la página sube su gen y la instrucción siguiente se vuelve a leer) y
 * un bucle con llamadas que da lo mismo que el intérprete. */
static void block_tests(void)
{
    const uint32_t at = 0x00A00000;
    CHECK(vm_alloc_at(&vm, at, 0x2000));
    uint8_t code[] = {
        0xC7, 0x05, 0, 0, 0, 0, 0x22, 0x22, 0x22, 0x22, /* mov dword [at+11], 0x22222222 */
        0xB8, 0x11, 0x11, 0x11, 0x11,                   /* mov eax, 0x11111111 */
        0xF4,                                           /* hlt */
    };
    uint32_t imm_at = at + 11;
    memcpy(code + 2, &imm_at, 4);
    vm_write(&vm, at, code, sizeof(code));
    for (int pass = 0; pass < 3; pass++) {
        Cpu c;
        cpu_init(&c, &vm);
        c.use_blocks = true;
        c.jit_hot = pass == 2; /* JIT (solo en ARM64) */
        c.eip = at;
        c.r[R_ESP] = at + 0x1F00;
        CHECK(cpu_run(&c, 100) == CPU_HLT);
        CHECK(c.r[R_EAX] == 0x22222222u);
        cpu_free(&c);
        vm_write(&vm, at, code, sizeof(code)); /* otra vez el original */
    }
    /* escribir datos en la misma página que el código no lo invalida
     * (antes cada escritura obligaba a decodificar y traducir otra vez) */
    for (int pass = 0; pass < 2; pass++) {
        uint8_t dc[] = {
            0xB9, 100, 0, 0, 0,             /* mov ecx, 100 */
            0xFF, 0x05, 0, 0, 0, 0,         /* bucle: inc dword [at+0x800] */
            0x49,                           /* dec ecx */
            0x75, 0xF7,                     /* jnz bucle */
            0xF4,                           /* hlt */
        };
        uint32_t var = at + 0x800, zero = 0;
        memcpy(dc + 7, &var, 4);
        vm_write(&vm, at, dc, sizeof(dc));
        vm_write(&vm, var, &zero, 4);
        Cpu c;
        cpu_init(&c, &vm);
        c.use_blocks = true;
        c.jit_hot = pass; /* JIT (solo en ARM64) */
        c.eip = at;
        c.r[R_ESP] = at + 0x1F00;
        uint64_t rw0 = vm.rewrites;
        CHECK(cpu_run(&c, 10000) == CPU_HLT);
        CHECK(vm_rd32(&vm, var) == 100);
        CHECK(vm.rewrites == rw0);
        cpu_free(&c);
    }
    /* un bucle con call/ret, push/pop, alu y saltos: bloques = intérprete */
    static const uint8_t loop[] = {
        0x8B, 0x06, 0x01, 0xD8, 0x89, 0x07, 0x8D, 0x76, 0x04, 0x81, 0xE6, 0xFC, 0x0F, 0xA0, 0x00, 0x50,
        0xE8, 0x0A, 0x00, 0x00, 0x00, 0x5A, 0x39, 0xD0, 0x75, 0x00, 0x43, 0x49, 0x75, 0xE2, 0xF4,
        0x6B, 0xC0, 0x03, 0x83, 0xF0, 0x55, 0xC3,
    };
    vm_write(&vm, at, loop, sizeof(loop));
    uint32_t regs[3][8];
    for (int mode = 0; mode < 3; mode++) {
        Cpu c;
        cpu_init(&c, &vm);
        c.use_blocks = mode >= 1;
        c.jit_hot = mode == 2 ? 2 : 0; /* JIT (solo en ARM64) */
        c.eip = at;
        c.r[R_ECX] = 5000;
        c.r[R_ESI] = c.r[R_EDI] = at + 0x1000;
        c.r[R_ESP] = at + 0x1F00;
        CHECK(cpu_run(&c, 1000000) == CPU_HLT);
        memcpy(regs[mode], c.r, sizeof(c.r));
        CHECK(c.icount == 5000u * 16);
        cpu_free(&c);
    }
    CHECK(memcmp(regs[0], regs[1], sizeof(regs[0])) == 0);
    CHECK(memcmp(regs[0], regs[2], sizeof(regs[0])) == 0);
}

/* v0.20.47: las instrucciones del sistema que faltaban: segmentos (las usan el
 * Bink y otros al mirar el procesador), punteros largos, retf, iretd, bound,
 * into, registros de control y los decimales del x87. */
static void seg_tests(void)
{
    const uint32_t at = 0x00A10000, dat = at + 0x800, pila = at + 0x1F00;
    CHECK(vm_alloc_at(&vm, at, 0x2000));
    static const uint8_t code[] = {
        0x16, 0x1E, 0x06, 0x0E,                               /* push ss ds es cs */
        0x59, 0x07, 0x1F, 0x17,                               /* pop ecx; pop es ds ss */
        0x0F, 0xA0, 0x0F, 0xA8, 0x0F, 0xA9, 0x0F, 0xA1,       /* push fs gs; pop gs fs */
        0x9C, 0x5F, 0x81, 0xF7, 0, 0, 0x20, 0,                /* pushfd; pop edi; xor edi, 200000h (cambia el bit de cpuid) */
        0x57, 0x9D, 0x9C, 0x5E,                               /* push edi; popfd; pushfd; pop esi (se queda) */
        0xC4, 0x15, 0, 0, 0, 0,                               /* les edx, [dat] */
        0x0F, 0xB4, 0x1D, 0, 0, 0, 0,                         /* lfs ebx, [dat + 4] */
        0xB8, 5, 0, 0, 0, 0x62, 0x05, 0, 0, 0, 0,             /* mov eax, 5; bound eax, [dat + 12] */
        0x33, 0xC0, 0xCE,                                     /* xor eax, eax; into */
        0x0F, 0x20, 0xC5,                                     /* mov ebp, cr0 */
        0xDB, 0x2D, 0, 0, 0, 0, 0xDF, 0x35, 0, 0, 0, 0,       /* fld tword [dat + 20h]; fbstp [dat + 30h] */
        0xDF, 0x25, 0, 0, 0, 0, 0xDF, 0x3D, 0, 0, 0, 0,       /* fbld [dat + 30h]; fistp qword [dat + 40h] */
        0x9C, 0x6A, 0x08, 0xE8, 1, 0, 0, 0, 0xF4,             /* pushfd; push cs; call mas; hlt */
        0xCF,                                                 /* mas: iretd (vuelve al hlt) */
    };
    uint8_t b[sizeof(code)];
    memcpy(b, code, sizeof(b));
    static const struct { uint16_t en; uint8_t mas; } dir[] = {{30, 0}, {37, 4}, {48, 12}, {60, 0x20}, {66, 0x30}, {72, 0x30}, {78, 0x40}};
    for (unsigned i = 0; i < 7; i++) {
        uint32_t a = dat + dir[i].mas;
        memcpy(b + dir[i].en, &a, 4);
    }
    /* 1234567890123 en 80 bits: 0x4027 y la mantisa normalizada */
    uint8_t d[0x48] = {0};
    static const uint32_t w[5] = {0x11223344, 0x55667788, 0x99AABBCC, 0xFFFFFFFB /* -5 */, 5};
    memcpy(d, w, sizeof(w));
    uint64_t man = 1234567890123ull << 23;
    memcpy(d + 0x20, &man, 8);
    d[0x28] = 0x27, d[0x29] = 0xC0; /* negativo */
    for (int modo = 0; modo < 3; modo++) {
        vm_write(&vm, at, b, sizeof(b));
        vm_write(&vm, dat, d, sizeof(d));
        Cpu c;
        cpu_init(&c, &vm);
        c.use_blocks = modo >= 1;
        c.jit_hot = modo == 2 ? 1 : 0;
        c.eip = at;
        c.r[R_ESP] = pila;
        CpuStop st = cpu_run(&c, 1000);
        if (st != CPU_HLT) {
            printf("  seg: parada %d en %X: %s\n", (int)st, (unsigned)(c.eip - at), c.why);
        }
        CHECK(st == CPU_HLT);
        CHECK(c.r[R_ESP] == pila);
        CHECK(c.r[R_ECX] == 0x08);
        CHECK(((c.r[R_ESI] ^ c.r[R_EDI]) & 0x200000u) == 0);
        CHECK(c.r[R_EDX] == 0x11223344u && c.r[R_EBX] == 0x55667788u);
        CHECK((c.r[R_EBP] & 0x80000001u) == 0x80000001u);
        static const uint8_t bcd[10] = {0x23, 0x01, 0x89, 0x67, 0x45, 0x23, 0x01, 0, 0, 0x80};
        uint8_t sale[10];
        CHECK(vm_read(&vm, dat + 0x30, sale, 10) && !memcmp(sale, bcd, 10));
        int64_t v = (int64_t)((uint64_t)vm_rd32(&vm, dat + 0x44) << 32 | vm_rd32(&vm, dat + 0x40));
        CHECK(v == -1234567890123ll);
        cpu_free(&c);
    }
    /* fuera de los límites, el bound sí se detiene */
    uint32_t seis = 6;
    vm_write(&vm, dat + 12, &seis, 4);
    Cpu c;
    cpu_init(&c, &vm);
    c.eip = at;
    c.r[R_ESP] = pila;
    CHECK(cpu_run(&c, 1000) == CPU_UNIMPL);
    cpu_free(&c);
}

/* v0.20.47: la curva de brillo del conversor de video, como la carga el D3D. */
static uint8_t g_curva[768];
static unsigned g_curva_n;
static void curva_llega(const uint8_t *rgb) { memcpy(g_curva, rgb, sizeof(g_curva)), g_curva_n++; }
static void curva_tests(void)
{
    const uint32_t NVA = 0xFD000000u;
    uint8_t t[768];
    unsigned n0 = hw_gamma(t);
    for (int i = 0; i < 768; i++) {
        CHECK(t[i] == i / 3); /* al arrancar no cambia nada */
    }
    hw_gamma_hook = curva_llega;
    g_curva_n = 0;
    uint32_t v = 0;
    hw_mmio(&k, NVA + 0x6813C8u, 1, true, &v);
    for (int i = 0; i < 768; i++) {
        v = (uint32_t)(i / 3 * 2 > 255 ? 255 : i / 3 * 2) >> (i % 3 == 2);
        hw_mmio(&k, NVA + 0x6813C9u, 1, true, &v);
    }
    CHECK(g_curva_n == 0); /* todavía no: en el vblank, entera */
    k.now_ns += 17000000;
    hw_tick(&k);
    CHECK(g_curva_n == 1 && hw_gamma(NULL) == n0 + 1);
    CHECK(g_curva[100 * 3] == 200 && g_curva[100 * 3 + 1] == 200 && g_curva[100 * 3 + 2] == 100 && g_curva[767] == 127);
    k.now_ns += 17000000;
    hw_tick(&k);
    CHECK(g_curva_n == 1); /* sin cambios no avisa */
    v = 100;
    hw_mmio(&k, NVA + 0x6813C7u, 1, true, &v);
    for (int i = 0; i < 3; i++) {
        hw_mmio(&k, NVA + 0x6813C9u, 1, false, &v);
        CHECK(v == g_curva[300 + i]);
    }
    v = 0;
    hw_mmio(&k, NVA + 0x6813C8u, 1, true, &v);
    for (int i = 0; i < 768; i++) {
        v = (uint32_t)i / 3;
        hw_mmio(&k, NVA + 0x6813C9u, 1, true, &v);
    }
    k.now_ns += 17000000;
    hw_tick(&k);
    CHECK(g_curva_n == 2 && g_curva[300] == 100);
    hw_gamma_hook = NULL;
    printf("curva de brillo y segmentos: bien\n");
}

/* v0.20.0: una EEPROM inventada y cifrada como la de una consola (la
 * hace tests/mkeeprom.py, con su propio SHA-1 y RC4) */
static void eeprom_tests(void)
{
    uint8_t e[257], orig[256], in[12];
    FILE *f = fopen("build-test/eeprom_consola.bin", "rb");
    if (!f) {
        printf("  sin build-test/eeprom_consola.bin (tests/mkeeprom.py)\n");
        return;
    }
    CHECK(fread(e, 1, sizeof(e), f) == 256);
    fclose(f);
    memcpy(orig, e, 256);
    CHECK(e[0x2C] != 1 || e[0x2D] != 0); /* cifrada */
    const char *v = kernel_eeprom_decrypt(e);
    CHECK(v && !strcmp(v, "1.1 a 1.4"));
    for (int i = 0; i < 16; i++) {
        CHECK(e[0x1C + i] == (uint8_t)(0xA0 + i)); /* la clave inventada */
    }
    CHECK(e[0x2C] == 1 && e[0x2D] == 0);
    orig[0x20] ^= 1; /* un byte dañado: no vale, y no se toca */
    memcpy(e, orig, 256);
    CHECK(kernel_eeprom_decrypt(e) == NULL && memcmp(e, orig, 256) == 0);
    orig[0x20] ^= 1;
    /* y a través del kernel: la serie de ese archivo; el archivo no cambia y
     * eeprom.bin no recibe nada de la consola */
    remove("build-test/hdd/eeprom.bin");
    remove("build-test/eeprom_usuario.bin");
    kernel_set_console(5, 0, false);
    uint32_t q[5] = {0x100, 0, SCRATCH + 0x700, 12, 0};
    CHECK(calln("ExQueryNonVolatileSetting", 5, q) == ST_SUCCESS);
    vm_read(&vm, SCRATCH + 0x700, in, 12);
    CHECK(!memcmp(in, "123456789012", 12));
    CHECK(strstr(kernel_eeprom_info(), "tu consola") != NULL && strstr(kernel_eeprom_info(), "1234") == NULL);
    { /* v0.20.52: en una captura no queda nada de la consola, esté donde esté */
        memcpy(e, orig, 256);
        CHECK(kernel_eeprom_decrypt(e) != NULL);
        static uint8_t r[4096];
        for (unsigned i = 0; i < sizeof(r); i++) {
            r[i] = (uint8_t)(i * 7 + 3);
        }
        memcpy(r + 101, e + 0x1C, 16), memcpy(r + 700, "123456789012", 12), memcpy(r + 1000, e + 0x40, 6);
        memcpy(r + 1500, e + 0x48, 16), memcpy(r + 2001, orig + 0x10, 16), memcpy(r + 4080, e + 0x1C, 16);
        uint32_t hd = kernel_data_va(&k, "XboxHDKey"), sg = kernel_data_va(&k, "XboxSignatureKey");
        CHECK(hd && sg && rd(hd) == 0xA3A2A1A0u);
        vm_write(&vm, sg, "clave de la firm", 16);
        memcpy(r + 3000, "clave de la firm", 16);
        kernel_tapa_anota(&k);
        kernel_tapa(r, sizeof(r));
        static const unsigned d[][2] = {{101, 16}, {700, 12}, {1000, 6}, {1500, 16}, {2001, 16}, {3000, 16}, {4080, 16}};
        for (unsigned i = 0; i < sizeof(r); i++) {
            bool tapado = false;
            for (unsigned j = 0; j < 7; j++) {
                tapado |= i >= d[j][0] && i < d[j][0] + d[j][1];
            }
            CHECK(r[i] == (tapado ? 0 : (uint8_t)(i * 7 + 3)));
        }
        vm_write(&vm, sg, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16);
        memcpy(e, orig, 256);
    }
    f = fopen("build-test/eeprom_consola.bin", "rb");
    CHECK(f && fread(e, 1, 256, f) == 256 && !memcmp(e, orig, 256));
    fclose(f);
    f = fopen("build-test/hdd/eeprom.bin", "rb");
    CHECK(f == NULL);
    f = fopen("build-test/eeprom_usuario.bin", "rb");
    CHECK(f && fread(e, 1, 256, f) == 0x60);
    fclose(f);
    remove("build-test/eeprom_usuario.bin");
    remove("build-test/eeprom_consola.bin");
    kernel_set_console(5, 0, false);
}

/* ---- v0.20.53: las mismas partidas con Insignia encendido y apagado ---- */

/* XCalculateSignature como la llevan los juegos: hmac de la clave de firma (o una
 * alterna), por partes; y si no es para llevar a otra consola, otro con XboxHDKey. */
static void firma_xbox(const uint8_t *d, uint32_t n, uint32_t clave_va, bool local, bool xchmac, uint8_t out[20])
{
    const uint32_t C = SCRATCH + 0xC00, P = SCRATCH + 0xC80, D = SCRATCH + 0xD00, B = SCRATCH + 0xE00;
    uint8_t c[64], q[84];
    for (int vuelta = 0; vuelta < (local ? 2 : 1); vuelta++) {
        uint32_t kva = vuelta ? kernel_data_va(&k, "XboxHDKey") : clave_va;
        if (xchmac && vuelta) {
            uint32_t h[7] = {kva, 16, D, 20, 0, 0, D};
            calln("XcHMAC", 7, h);
            continue;
        }
        memset(c, 0, sizeof(c));
        vm_read(&vm, kva, c, 16);
        for (int i = 0; i < 64; i++) {
            q[i] = c[i] ^ 0x36;
        }
        uint32_t a1[1] = {C}, a2[3] = {C, P, 64}, a3[2] = {C, D};
        vm_write(&vm, P, q, 64);
        calln("XcSHAInit", 1, a1);
        calln("XcSHAUpdate", 3, a2);
        if (vuelta) {
            uint32_t a4[3] = {C, D, 20};
            calln("XcSHAUpdate", 3, a4);
        }
        for (uint32_t e = 0; !vuelta && e < n;) { /* en pedazos */
            uint32_t m = n - e < 300 ? n - e : 300;
            uint32_t a4[3] = {C, B, m};
            vm_write(&vm, B, d + e, m);
            calln("XcSHAUpdate", 3, a4);
            e += m;
        }
        calln("XcSHAFinal", 2, a3);
        for (int i = 0; i < 64; i++) {
            q[i] = c[i] ^ 0x5C;
        }
        vm_read(&vm, D, q + 64, 20);
        vm_write(&vm, P, q, 84);
        a2[2] = 84;
        calln("XcSHAInit", 1, a1);
        calln("XcSHAUpdate", 3, a2);
        calln("XcSHAFinal", 2, a3);
    }
    vm_read(&vm, D, out, 20);
}

#define PSD "build-test/sdp/XboxNX/"
#define PT "4d530064"
static void partida_modo(bool insignia)
{
    vm_free(&vm);
    memset(&k, 0, sizeof(k));
    CHECK(vm_init(&vm) && kernel_init(&k, &vm));
    CHECK(vm_alloc_at(&vm, SCRATCH, 0x2000) && vm_alloc_at(&vm, 0x10000, 0x10000));
    kio_set_media(&k, NULL, insignia ? PSD "hdd_live" : PSD "hdd");
    kio_set_partidas(&k, PSD "hdd");
    k.xbe_base = 0x10000;
    wr(0x10118, 0x10200), wr(0x10208, 0x4D530064), wr(0x102A0, 1);
    uint8_t mac[6];
    CHECK(kernel_net_identity(&k, insignia, mac) == insignia);
    kernel_firma_prepara(&k);
}

static bool partida_escribe(const char *path, const uint8_t *d, uint32_t n)
{
    uint32_t st, h = create(path, 0xC0000000u, 5, 0x60, &st);
    uint32_t w[8] = {h, 0, 0, 0, IOSB, BUF, n, 0};
    vm_write(&vm, BUF, d, n);
    bool ok = h && calln("NtWriteFile", 8, w) == ST_SUCCESS && rd(IOSB + 4) == n;
    calln("NtClose", 1, &h);
    return ok;
}

static uint32_t partida_lee_desde(const char *path, uint8_t *d, uint32_t n, uint32_t desde)
{
    uint32_t st, h = create(path, 0x80000000u, 1, 0x60, &st);
    if (!h) {
        return 0;
    }
    uint32_t w[8] = {h, 0, 0, 0, IOSB, BUF, n, SCRATCH + 0x3C0};
    wr(SCRATCH + 0x3C0, desde), wr(SCRATCH + 0x3C4, 0);
    bool ok = calln("NtReadFile", 8, w) == ST_SUCCESS;
    uint32_t m = ok ? rd(IOSB + 4) : 0;
    vm_read(&vm, BUF, d, m);
    calln("NtClose", 1, &h);
    return m;
}

static uint32_t partida_lee(const char *path, uint8_t *d, uint32_t n) { return partida_lee_desde(path, d, n, 0); }

static void carpeta(const char *a, const char *b)
{
    char q[200];
    uint32_t st;
    snprintf(q, sizeof(q), "\\Device\\Harddisk0\\Partition1\\%s%s", a, b);
    uint32_t h = create(q, 0x80000000u, 3, 0x21, &st);
    CHECK(h != 0);
    calln("NtClose", 1, &h);
}

static bool esta(const char *p) { struct stat st; return stat(p, &st) == 0; }
static void pon(const char *p, const char *t) { FILE *f = fopen(p, "wb"); CHECK(f != NULL); if (f) { fputs(t, f); fclose(f); } }
static bool dice(const char *p, const char *t)
{
    char b[64] = "";
    FILE *f = fopen(p, "rb");
    size_t n = f ? fread(b, 1, sizeof(b) - 1, f) : 0;
    b[n] = 0;
    if (f) {
        fclose(f);
    }
    return f && !strcmp(b, t);
}

static void partidas_tests(void)
{
    static const char *const E = "\\Device\\Harddisk0\\Partition1\\";
    if (!esta("build-test/eeprom_consola.bin")) {
        printf("  sin build-test/eeprom_consola.bin (tests/mkeeprom.py): no se prueban las partidas con Insignia\n");
        return;
    }
    CHECK(!system("rm -rf build-test/sdp && mkdir -p " PSD " && cp build-test/eeprom_consola.bin " PSD "eeprom_live.bin"));
    uint8_t claves[288], d[620], x[640], f[20], g[20];
    for (int i = 0; i < 288; i++) {
        claves[i] = (uint8_t)(i * 5 + 9);
    }
    FILE *o = fopen(PSD "claves_4D530064.bin", "wb");
    CHECK(o && fwrite(claves, 1, 288, o) == 288 && !fclose(o));
    char p[200], q[200];
    unsigned vistas = 0;
    /* cada forma de firmar, guardada en un modo y leída en los dos */
    for (int forma = 0; forma < 5; forma++) {
        bool local = forma & 1, xh = forma >= 2 && forma < 4, alt = forma == 4;
        for (int en = 0; en < 2; en++) {
            snprintf(p, sizeof(p), "%sUDATA\\%s\\P%d%d\\partida.bin", E, PT, forma, en);
            partida_modo(en);
            uint32_t cl = alt ? kernel_data_va(&k, "XboxAlternateSignatureKeys") + 16 * 3 : kernel_data_va(&k, "XboxSignatureKey");
            carpeta("UDATA", ""), carpeta("UDATA\\", PT);
            snprintf(q, sizeof(q), PT "\\P%d%d", forma, en);
            carpeta("UDATA\\", q);
            for (unsigned i = 0; i < sizeof(d); i++) {
                d[i] = (uint8_t)(i * 13 + (unsigned)forma + (unsigned)en);
            }
            firma_xbox(d, sizeof(d), cl, local, xh, f);
            memcpy(x, f, 20), memcpy(x + 20, d, sizeof(d));
            CHECK(partida_escribe(p, x, sizeof(x)));
            for (int lee = 0; lee < 2; lee++) {
                partida_modo(lee);
                cl = alt ? kernel_data_va(&k, "XboxAlternateSignatureKeys") + 16 * 3 : kernel_data_va(&k, "XboxSignatureKey");
                firma_xbox(d, sizeof(d), cl, local, xh, g); /* sin haberla leído: la de este modo */
                bool misma = !memcmp(g, f, 20);
                CHECK(misma == (lee == en));
                memset(x, 0, sizeof(x)); /* primero los datos, y la firma escrita después de calcularla */
                CHECK(partida_lee_desde(p, x, sizeof(d), 20) == sizeof(d) && !memcmp(x, d, sizeof(d)));
                firma_xbox(x, sizeof(d), cl, local, xh, g);
                CHECK(!memcmp(g, f, 20) || (alt && lee != en));
                CHECK(partida_lee(p, x, sizeof(x)) == sizeof(x) && !memcmp(x, f, 20) && !memcmp(x + 20, d, sizeof(d)));
                firma_xbox(x + 20, sizeof(d), cl, local, xh, g);
                bool vale = !memcmp(g, x, 20);
                /* con las alternas apagadas (todas en cero) no se sabe cuál es: se prueba la del título */
                CHECK(vale || (alt && lee != en));
                vistas += vale;
                x[300] ^= 1; /* dañada de verdad: no vale */
                firma_xbox(x + 20, sizeof(d), cl, local, xh, g);
                CHECK(memcmp(g, x, 20));
            }
        }
    }
    CHECK(vistas >= 18);
    /* v0.20.58: XcHMAC sin copiar (sin una lectura reciente), igual que con las claves extra: cruzando páginas y con dos pedazos */
    for (unsigned n = 0; n < 2400; n += n < 70 ? 7 : 331) {
        uint8_t r[2][20];
        for (int v = 0; v < 2; v++) {
            const uint64_t t = k.now_ns;
            k.now_ns += v ? 100000000000ull : 0;
            for (unsigned i = 0; i < 2400; i += 4) {
                wr(SCRATCH + 0x600 + i, i * 2654435761u + n);
            }
            uint32_t h[7] = {SCRATCH + 0x5F3, n % 65, SCRATCH + 0x601, n, n & 1 ? SCRATCH + 0xFF1 : 0, 77, SCRATCH + 0x500};
            calln("XcHMAC", 7, h);
            vm_read(&vm, SCRATCH + 0x500, r[v], 20);
            k.now_ns = t;
        }
        CHECK(!memcmp(r[0], r[1], 20));
    }
    /* lo de Xbox Live sigue aparte; lo demás, en el de siempre, y se ve de los dos modos */
    partida_modo(true);
    carpeta("TDATA", ""), carpeta("TDATA\\", PT), carpeta("TDATA\\", PT "\\$u"), carpeta("TDATA\\", PT "\\mapas");
    snprintf(p, sizeof(p), "%sTDATA\\%s\\$u\\default.xbe", E, PT);
    CHECK(partida_escribe(p, d, 100) && partida_lee(p, x, 200) == 100);
    snprintf(q, sizeof(q), "%sTDATA\\%s\\mapas\\uno.dat", E, PT);
    CHECK(partida_escribe(q, d, 50) && partida_lee(q, x, 200) == 50);
    CHECK(esta(PSD "hdd_live/Partition1/TDATA/" PT "/$u/default.xbe") && !esta(PSD "hdd/Partition1/TDATA/" PT "/$u"));
    CHECK(esta(PSD "hdd/Partition1/TDATA/" PT "/mapas/uno.dat") && !esta(PSD "hdd_live/Partition1/TDATA/" PT "/mapas"));
    CHECK(esta(PSD "hdd/Partition1/UDATA/" PT "/P00/partida.bin") && !esta(PSD "hdd_live/Partition1/UDATA"));
    CHECK(esta(PSD "hdd_live/raw-partition0.bin") == false); /* no había cuenta de prueba */
    CHECK(kio_ocupa_error(&k, 1) == 0);
    partida_modo(false);
    CHECK(partida_lee(p, x, 200) == 0 && partida_lee(q, x, 200) == 50); /* sin Insignia, sin su actualización */
    kio_cierra();

    /* juntar lo que dejaron las versiones de antes */
#define B PSD "hdd/Partition1/"
#define L PSD "hdd_live/Partition1/"
#define O PSD "hdd_otras/4D530064/"
    Partidas r;
    CHECK(!system("rm -rf " PSD "hdd " PSD "hdd_live && mkdir -p " B "UDATA/" PT "/AAAA " B "UDATA/" PT "/IGUAL/sub " B "TDATA/" PT "/'$c' "
                  L "UDATA/4D530064/aaaa " L "UDATA/4D530064/NUEVA/sub " L "UDATA/4D530064/IGUAL/sub " L "TDATA/" PT "/'$u' " L "TDATA/" PT "/algo "
                  L "UDATA/45410047/OTRO"));
    pon(B "UDATA/" PT "/AAAA/s.bin", "avance sin"), pon(L "UDATA/4D530064/aaaa/s.bin", "avance con");
    pon(B "UDATA/" PT "/TitleMeta.xbx", "a"), pon(L "UDATA/4D530064/TitleMeta.xbx", "b");
    pon(B "UDATA/" PT "/IGUAL/sub/x", "lo mismo"), pon(L "UDATA/4D530064/IGUAL/sub/x", "lo mismo");
    pon(L "UDATA/4D530064/NUEVA/sub/x", "nueva"), pon(L "UDATA/45410047/OTRO/x", "otro juego");
    pon(L "TDATA/" PT "/$u/default.xbe", "act"), pon(L "TDATA/" PT "/algo/y", "algo");
    CHECK(!system("touch -d '2026-12-27 16:37:00' " B "UDATA/" PT "/AAAA/s.bin && touch -d '2026-12-27 21:13:00' " L "UDATA/4D530064/aaaa/s.bin"));
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(r.movidas == 2 && r.choques == 1 && r.preguntar && !r.con && r.de_otra - r.de_ahora == 4 * 3600 + 36 * 60);
    CHECK(dice(B "UDATA/" PT "/AAAA/s.bin", "avance sin") && dice(O "UDATA/aaaa/s.bin", "avance con"));
    CHECK(dice(B "UDATA/" PT "/NUEVA/sub/x", "nueva") && dice(B "TDATA/" PT "/algo/y", "algo") && dice(B "UDATA/" PT "/TitleMeta.xbx", "a"));
    CHECK(dice(O "repetidas/UDATA/IGUAL/sub/x", "lo mismo") && dice(B "UDATA/" PT "/IGUAL/sub/x", "lo mismo") && dice(O "repetidas/UDATA/TitleMeta.xbx", "b"));
    CHECK(dice(L "TDATA/" PT "/$u/default.xbe", "act") && dice(L "UDATA/45410047/OTRO/x", "otro juego"));
    /* si no contestó, vuelve a preguntar; elige la de Insignia, y luego la otra */
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(!r.movidas && !r.choques && r.preguntar);
    CHECK(kernel_partidas_cambia(PSD "hdd", 0x4D530064u));
    kernel_partidas_elegida(PSD "hdd", 0x4D530064u);
    CHECK(dice(B "UDATA/" PT "/AAAA/s.bin", "avance con") && dice(O "UDATA/aaaa/s.bin", "avance sin"));
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(!r.preguntar && r.con && r.de_ahora - r.de_otra == 4 * 3600 + 36 * 60);
    CHECK(kernel_partidas_cambia(PSD "hdd", 0x4D530064u) && kernel_partidas_otra(PSD "hdd", 0x4D530064u, &r) && !r.con);
    CHECK(dice(B "UDATA/" PT "/AAAA/s.bin", "avance sin") && dice(O "UDATA/aaaa/s.bin", "avance con"));
    /* se apagó a la mitad de un cambio, en los dos momentos */
    CHECK(!system("mv " B "UDATA/" PT "/AAAA " O "cambio.0.aaaa"));
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(dice(B "UDATA/" PT "/aaaa/s.bin", "avance sin") && !esta(O "cambio.0.aaaa"));
    CHECK(!system("mv " B "UDATA/" PT "/aaaa " O "cambio.0.aaaa && mv " O "UDATA/aaaa " B "UDATA/" PT "/"));
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(dice(B "UDATA/" PT "/aaaa/s.bin", "avance con") && dice(O "UDATA/aaaa/s.bin", "avance sin"));
    /* otra vez en el disco de Insignia (una versión vieja): lo apartado no se pisa */
    CHECK(!system("mkdir -p " L "UDATA/4D530064/AAAA"));
    pon(L "UDATA/4D530064/AAAA/s.bin", "tercera");
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x4D530064u, &r);
    CHECK(r.choques == 1 && r.preguntar && dice(O "UDATA/aaaa/s.bin", "tercera") && dice(O "repetidas/UDATA/AAAA/s.bin", "avance sin"));
    kernel_partidas_junta(PSD "hdd", PSD "hdd_live", 0x54540003u, &r); /* un juego sin nada */
    CHECK(!r.movidas && !r.choques && !r.preguntar && !esta(PSD "hdd_otras/54540003"));
#undef B
#undef L
#undef O
    printf("3o las partidas con Insignia y sin él: %u de 20 firmas del otro modo o del mismo reconocidas\n", vistas);
}

static void sys_tests(void)
{
    vm_free(&vm);
    memset(&k, 0, sizeof(k));
    CHECK(vm_init(&vm));
    CHECK(kernel_init(&k, &vm));
    CHECK(vm_alloc_at(&vm, SCRATCH, 0x2000));
    kio_set_media(&k, NULL, "build-test/hdd");
    partidas_tests();
    vm_free(&vm);
    memset(&k, 0, sizeof(k));
    CHECK(vm_init(&vm) && kernel_init(&k, &vm) && vm_alloc_at(&vm, SCRATCH, 0x2000));
    kio_set_media(&k, NULL, "build-test/hdd");
    eeprom_tests();
    remove("build-test/hdd/eeprom.bin"); /* una consola nueva en cada prueba */

    /* RtlInitAnsiString y la comparación sin mayúsculas */
    vm_write(&vm, SCRATCH + 0x100, "\\Device\\CdRom0", 15);
    uint32_t a2[2] = {SCRATCH, SCRATCH + 0x100};
    calln("RtlInitAnsiString", 2, a2);
    CHECK((rd(SCRATCH) & 0xFFFF) == 14 && (rd(SCRATCH) >> 16) == 15 && rd(SCRATCH + 4) == SCRATCH + 0x100);
    vm_write(&vm, SCRATCH + 0x120, "\\device\\cdrom0", 15);
    uint32_t b2[2] = {SCRATCH + 8, SCRATCH + 0x120};
    calln("RtlInitAnsiString", 2, b2);
    uint32_t eq[3] = {SCRATCH, SCRATCH + 8, 1};
    CHECK(calln("RtlEqualString", 3, eq) == 1);
    eq[2] = 0;
    CHECK(calln("RtlEqualString", 3, eq) == 0);
    /* a Unicode con su búfer del pool, y de vuelta */
    uint32_t u[3] = {SCRATCH + 0x10, SCRATCH, 1};
    CHECK(calln("RtlAnsiStringToUnicodeString", 3, u) == ST_SUCCESS && (rd(SCRATCH + 0x10) & 0xFFFF) == 28);
    CHECK((rd(rd(SCRATCH + 0x14) + 2) & 0xFFFF) == 'D');
    uint32_t f1[1] = {SCRATCH + 0x10};
    calln("RtlFreeUnicodeString", 1, f1);
    CHECK(rd(SCRATCH + 0x14) == 0);
    /* errores */
    uint32_t e1[1] = {0xC0000034u};
    CHECK(calln("RtlNtStatusToDosError", 1, e1) == 2);
    /* tiempo: ida y vuelta */
    wr(SCRATCH + 0x40, 0x5A4D5000u);
    wr(SCRATCH + 0x44, 0x01DB1C2Au);
    uint32_t t1[2] = {SCRATCH + 0x40, SCRATCH + 0x50};
    calln("RtlTimeToTimeFields", 2, t1);
    uint32_t t2[2] = {SCRATCH + 0x50, SCRATCH + 0x60};
    CHECK(calln("RtlTimeFieldsToTime", 2, t2) == 1);
    CHECK(rd(SCRATCH + 0x64) == 0x01DB1C2Au && rd(SCRATCH + 0x60) / 10000 == 0x5A4D5000u / 10000);
    /* memoria que cruza páginas */
    uint32_t m1[3] = {SCRATCH + 0xFF0, 0x40, 0xAB};
    calln("RtlFillMemory", 3, m1);
    CHECK((rd(SCRATCH + 0x1000) & 0xFF) == 0xAB);
    uint32_t m2[3] = {SCRATCH + 0xFF8, SCRATCH + 0xFF0, 0x40};
    calln("RtlMoveMemory", 3, m2);
    uint32_t m3[3] = {SCRATCH + 0xFF0, SCRATCH + 0xFF8, 0x40};
    CHECK(calln("RtlCompareMemory", 3, m3) == 0x40);

    /* configuración: idioma español (v0.18.84, de serie), región NTSC */
    uint32_t q[5] = {7, SCRATCH + 0x70, SCRATCH + 0x74, 4, SCRATCH + 0x78};
    CHECK(calln("ExQueryNonVolatileSetting", 5, q) == ST_SUCCESS && rd(SCRATCH + 0x74) == 5 &&
          rd(SCRATCH + 0x70) == 4 && rd(SCRATCH + 0x78) == 4);
    uint32_t q2[5] = {0x11, 0, SCRATCH + 0x74, 4, 0};
    CHECK(calln("ExQueryNonVolatileSetting", 5, q2) == ST_SUCCESS);
    uint32_t q3[5] = {0x999, 0, SCRATCH + 0x74, 4, 0};
    CHECK(calln("ExQueryNonVolatileSetting", 5, q3) == 0xC0000034u);
    /* guardar el idioma (español = 3) y leerlo */
    wr(SCRATCH + 0x7C, 3);
    uint32_t sv[4] = {7, 4, SCRATCH + 0x7C, 4};
    CHECK(calln("ExSaveNonVolatileSetting", 4, sv) == ST_SUCCESS);
    CHECK(calln("ExQueryNonVolatileSetting", 5, q) == ST_SUCCESS && rd(SCRATCH + 0x74) == 3);
    /* v0.18.84: lo elegido en la biblioteca: inglés, Europa (PAL a 60 Hz), 16:9 */
    kernel_set_console(1, 4, true);
    CHECK(calln("ExQueryNonVolatileSetting", 5, q) == ST_SUCCESS && rd(SCRATCH + 0x74) == 1);
    uint32_t qr[5] = {0x104, 0, SCRATCH + 0x74, 4, 0};
    CHECK(calln("ExQueryNonVolatileSetting", 5, qr) == ST_SUCCESS && rd(SCRATCH + 0x74) == 4);
    uint32_t qv[5] = {8, 0, SCRATCH + 0x74, 4, 0};
    CHECK(calln("ExQueryNonVolatileSetting", 5, qv) == ST_SUCCESS && (rd(SCRATCH + 0x74) & 0x00410000u) == 0x00410000u);
    kernel_set_console(5, 0, false);
    CHECK(calln("ExQueryNonVolatileSetting", 5, qv) == ST_SUCCESS && !(rd(SCRATCH + 0x74) & 0x00410000u));
    CHECK(calln("ExQueryNonVolatileSetting", 5, q) == ST_SUCCESS && rd(SCRATCH + 0x74) == 5);

    /* SHA-1("abc") = a9993e36... */
    vm_write(&vm, SCRATCH + 0x200, "abc", 3);
    uint32_t s1[1] = {SCRATCH + 0x300};
    calln("XcSHAInit", 1, s1);
    uint32_t s2[3] = {SCRATCH + 0x300, SCRATCH + 0x200, 3};
    calln("XcSHAUpdate", 3, s2);
    uint32_t s3[2] = {SCRATCH + 0x300, SCRATCH + 0x380};
    calln("XcSHAFinal", 2, s3);
    CHECK(rd(SCRATCH + 0x380) == 0x363E99A9u);
    /* RC4 dos veces = el original */
    vm_write(&vm, SCRATCH + 0x200, "Halo", 4);
    vm_write(&vm, SCRATCH + 0x210, "clave", 5);
    uint32_t r1[3] = {SCRATCH + 0x400, 5, SCRATCH + 0x210};
    uint32_t r2[3] = {SCRATCH + 0x400, 4, SCRATCH + 0x200};
    calln("XcRC4Key", 3, r1);
    calln("XcRC4Crypt", 3, r2);
    CHECK(rd(SCRATCH + 0x200) != 0x6F6C6148u);
    calln("XcRC4Key", 3, r1);
    calln("XcRC4Crypt", 3, r2);
    CHECK(rd(SCRATCH + 0x200) == 0x6F6C6148u);
    /* la clave del disco duro quedó en XboxHDKey */
    CHECK(rd(kernel_data_va(&k, "XboxHDKey")) == 0x30303030u);
    printf("3d sistema: %u funciones reales\n", kernel_real_count(&k));
}

/* ---- etapa 3e: hardware e interrupciones ---- */
static void mov_mem_imm(uint32_t va, uint32_t v) { b1(0xC7); b1(0x05); d4(va); d4(v); }

/* v0.18.88: la memoria plana: lo que se ve en flat + va es la misma RAM, y
 * fslow dice qué páginas no se pueden usar directo. */
static unsigned flat_check(Vm *m, uint32_t lo, uint32_t hi)
{
    unsigned bad = 0;
    for (uint32_t v = lo; v < hi; v++) {
        uint32_t e = m->pt[v];
        uint8_t fs = m->fslow[v] & 3u, nx = v + 1 < 1u << 20 ? m->fslow[v + 1] & 3u : 3u;
        bad += m->fslow[v] >> 2 != (fs | nx); /* v0.22.14: los de esta página y la que sigue */
        if (!e) {
            bad += fs != (VM_FS_RD | VM_FS_WR);
            continue;
        }
        if (!(fs & VM_FS_RD)) { /* directo: la misma memoria */
            uint8_t *a = m->flat + (size_t)v * VM_PAGE, *b = m->ram + (size_t)(e - 1) * VM_PAGE;
            bad += memcmp(a, b, 64) != 0;
            uint8_t old = b[7];
            b[7] = (uint8_t)(old ^ 0x5A);
            bad += a[7] != b[7];
            b[7] = old;
            bad += ((fs & VM_FS_WR) != 0) != (m->code[e - 1] != 0);
        }
    }
    return bad;
}

static void flat_tests(void)
{
    static Vm m;
    char *falla = getenv("VM_FALLA_MAPEO"); /* lo de abajo cuenta con que todo entra */
    unsetenv("VM_FALLA_MAPEO");
    CHECK(vm_init(&m));
    if (!m.flat) {
        printf("7 memoria plana: no hay (%s)\n", m.flat_why);
        vm_free(&m);
        return;
    }
    const uint32_t A = 0x00100000u;
    CHECK(vm_alloc_at(&m, A, 0x20000));                 /* 32 páginas, un tramo */
    CHECK(vm_alloc_at(&m, A + 0x40000, 0x3000));
    CHECK(vm_alloc_at(&m, 0xD0000000u, 0x8000));        /* una pila */
    unsigned runs0 = m.nruns;
    CHECK(runs0 <= 4); /* v0.20.13: y la ventana de la GPU */
    CHECK((m.fslow[0xF0000] & 3u) == 0 && (m.fslow[0xF3FFF] & 3u) == 0 && m.pt[0xF0000] == 1 && !m.pt[0xF4000] && !m.pt[0xEFFFF]);
    CHECK(!vm_alloc_at(&m, 0xF1000000u, 0x1000) && !vm_alloc_at(&m, 0xEFFFF000u, 0x2000));
    CHECK(vm_wr32(&m, A + 0x1FFE, 0x11223344u));        /* cruza página */
    uint32_t v = 0;
    memcpy(&v, m.flat + A + 0x1FFE, 4);
    CHECK(v == 0x11223344u);
    memcpy(m.flat + 0xD0007FFCu, "\x78\x56\x34\x12", 4);
    CHECK(vm_rd32(&m, 0xD0007FFCu) == 0x12345678u);
    CHECK((m.fslow[(A >> 12)] & 3u) == 0 && (m.fslow[(A >> 12) + 32] & 3u) == (VM_FS_RD | VM_FS_WR));
    CHECK((m.fslow[0xFD000] & 3u) == (VM_FS_RD | VM_FS_WR));   /* registros de la GPU: siempre lento */
    /* código: escribir va por el camino lento; leer no */
    uint32_t p = vm_phys(&m, A + 0x3000) / VM_PAGE;
    vm_set_code(&m, p);
    CHECK((m.fslow[(A >> 12) + 3] & 3u) == VM_FS_WR && (m.fslow[0x80000 + p] & 3u) == VM_FS_WR && (m.fslow[0xF0000 + p] & 3u) == VM_FS_WR);
    uint32_t vg = m.vgen[(A >> 12) + 3], vm8 = m.vgen[0x80000 + p];
    vm_touch(&m, p);
    CHECK(m.vgen[(A >> 12) + 3] == vg + 1 && m.vgen[0x80000 + p] == vm8 + 1); /* v0.22.14 */
    CHECK((m.fslow[(A >> 12) + 3] & 3u) == 0 && (m.fslow[0x80000 + p] & 3u) == 0);
    vm_set_code(&m, p);
    /* sacar el medio de un tramo: lo de los lados sigue visto */
    vm_unmap(&m, A + 0x8000, 0x4000);
    CHECK((m.fslow[(A >> 12) + 8] & 3u) == (VM_FS_RD | VM_FS_WR) && (m.fslow[(A >> 12) + 12] & 3u) == 0);
    CHECK((m.fslow[(A >> 12) + 3] & 3u) == VM_FS_WR); /* sigue siendo código */
    CHECK(vm_wr32(&m, A + 0xC000, 0xCAFEF00Du));
    memcpy(&v, m.flat + A + 0xC000, 4);
    CHECK(v == 0xCAFEF00Du);
    CHECK(vm_alloc_at(&m, A + 0x8000, 0x2000));          /* parte del hueco otra vez */
    CHECK(vm_rd32(&m, A + 0x8000) == 0);
    CHECK(flat_check(&m, 0, 1u << 20) == 0);
    unsigned runs1 = m.nruns, fails = m.flat_fails;
    vm_unmap(&m, A, 0x60000);
    CHECK(flat_check(&m, 0, 1u << 20) == 0);
    printf("7 memoria plana: %u tramos (%u tras partir), %u sin mapear\n", runs0, runs1, fails);
    vm_free(&m);
    /* que algunos tramos no se puedan mapear: quedan por la tabla de páginas */
    setenv("VM_FALLA_MAPEO", "1", 1);
    CHECK(vm_init(&m));
    for (unsigned i = 0; i < 12; i++) {
        CHECK(vm_alloc_at(&m, 0x00200000u + i * 0x2000u, 0x1000));
    }
    CHECK(m.flat_fails > 0);
    CHECK(flat_check(&m, 0, 1u << 20) == 0);
    vm_free(&m);
    if (falla) {
        setenv("VM_FALLA_MAPEO", "1", 1);
    } else {
        unsetenv("VM_FALLA_MAPEO");
    }
}

/* v0.20.24: un DPC que espera en un bucle, preguntando la hora, el aviso de una
 * interrupción (DirectSound en Conker, al apagar una voz): el ISR tiene que
 * entrar igual. Antes no entraba, y la espera duraba su límite: medio segundo
 * del juego, y varios de verdad con el reloj en 1 ns. */
static void dpc_espera_tests(void)
{
    const uint32_t EV = SCRATCH + 0x600, DPC = SCRATCH + 0x620, KI = SCRATCH + 0x640, T = SCRATCH + 0x560, DPC2 = SCRATCH + 0x6C0;
    for (unsigned ns = 1; ns <= 8; ns += 7) {
        g_pc = 0;
        uint32_t isr = here();
        mov_mem_imm(0xFD600100u, 1);                 /* PCRTC_INTR_0: atendido */
        b1(0xFF); b1(0x05); d4(SCRATCH + 0x500);     /* inc dword [contador] */
        push(0); push(0); push(DPC2);
        kcall("KeInsertQueueDpc");                   /* otro DPC: después de este, no en medio */
        b1(0xB8); d4(1);
        b1(0xC2); b1(0x08); b1(0x00);                /* ret 8 */
        uint32_t dpc2 = here();
        b1(0xA1); d4(SCRATCH + 0x540);               /* mov eax, [ya terminó el primero] */
        store_eax(SCRATCH + 0x544);
        b1(0xC2); b1(0x10); b1(0x00);
        uint32_t dpc = here();
        b1(0xBB); d4(0x12345678);                    /* mov ebx: los registros vuelven como estaban */
        b1(0xBE); d4(0x0BADF00D);                    /* mov esi */
        b1(0xD9); b1(0xE8);                          /* fld1 */
        uint32_t lazo = here();
        push(T);
        kcall("KeQuerySystemTime");
        b1(0xA1); d4(T);                             /* mov eax, [hora] */
        b1(0x2B); b1(0x05); d4(SCRATCH + 0x52C);     /* sub eax, [al empezar] (los 32 bits dan la vuelta cada 7 minutos) */
        b1(0x3D); d4(5000000);                       /* cmp eax, medio segundo */
        b1(0x73); b1(0x0A);                          /* jae afuera */
        b1(0x83); b1(0x3D); d4(SCRATCH + 0x500); b1(0x02); /* cmp dword [contador], 2 */
        b1(0x72); b1((uint8_t)(lazo - (here() + 1))); /* jb lazo */
        b1(0x90);
        b1(0x89); b1(0x1D); d4(SCRATCH + 0x534);     /* mov [..], ebx */
        b1(0x89); b1(0x35); d4(SCRATCH + 0x538);     /* mov [..], esi */
        b1(0xD9); b1(0x1D); d4(SCRATCH + 0x53C);     /* fstp dword [..] */
        mov_mem_imm(SCRATCH + 0x540, 1);
        push(0); push(0); push(EV);
        kcall("KeSetEvent");
        b1(0xC2); b1(0x10); b1(0x00);
        uint32_t main_va = here();
        push(0); push(1); push(EV);
        kcall("KeInitializeEvent");
        push(0); push(dpc); push(DPC);
        kcall("KeInitializeDpc");
        push(0); push(dpc2); push(DPC2);
        kcall("KeInitializeDpc");
        push(0); push(0); push(23); push(0x33); push(0x77); push(isr); push(KI);
        kcall("KeInitializeInterrupt");
        push(KI);
        kcall("KeConnectInterrupt");
        mov_mem_imm(0xFD000140u, 1);                 /* PMC_INTR_EN_0 */
        mov_mem_imm(0xFD600140u, 1);                 /* PCRTC_INTR_EN_0: el vblank */
        push(T);
        kcall("KeQuerySystemTime");
        b1(0xA1); d4(T);
        store_eax(SCRATCH + 0x52C);
        push(0); push(0); push(DPC);
        kcall("KeInsertQueueDpc");
        push(0); push(0); push(0); push(0); push(EV);
        kcall("KeWaitForSingleObject");
        push(0x11);
        kcall("KeStallExecutionProcessor");
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(SCRATCH + 0x500, 0), wr(SCRATCH + 0x540, 0), wr(SCRATCH + 0x544, 0);
        k.ns_per_instr = ns;
        RunState st = runner_slice(&g_run, 900000000);
        CHECK(st == RUN_SYSTEM_STOP);
        uint32_t ms = (rd(T) - rd(SCRATCH + 0x52C)) / 10000;
        printf("3f un DPC que espera un ISR (reloj %u ns): %u ms del juego, %llu instrucciones, %u ISR dentro de un DPC\n", ns, ms,
               (unsigned long long)g_run.cpu.icount, k.isrs_dpc);
        CHECK(ms <= 34 && rd(SCRATCH + 0x500) >= 2 && k.isrs_dpc >= 2);
        CHECK(rd(SCRATCH + 0x534) == 0x12345678 && rd(SCRATCH + 0x538) == 0x0BADF00D && rd(SCRATCH + 0x53C) == 0x3F800000u);
        CHECK(rd(SCRATCH + 0x544) == 1); /* el DPC del ISR corrió después */
        CHECK(!k.in_dpc && !k.in_isr && !k.dpc_int);
        CHECK(g_run.cpu.icount < 200000);
        k.ns_per_instr = 1;
    }
}

/* v0.20.55: el aviso de una voz que DirectSound no tiene en su tabla. Max Payne
 * se paraba en la intro: su ISR lee de la voz sin mirar si está. Y una lista de
 * voces que llega a una suelta (enlazada a sí misma) no avisa de ella. */
static void voz_nula_tests(void)
{
    const uint32_t A = 0xFE800000u, KI = SCRATCH + 0x640, TAB = 0x00F80000u, N1 = SCRATCH + 0x5E0, VOZ = 0x280000u;
    uint32_t v;
#define AW(o, val) (v = (val), hw_mmio(&k, A + (o), 4, true, &v))
    for (int modo = 0; modo < 3; modo++) { /* 0: la voz 64, que no está en la tabla; 1: sí está; 2: listas que llevan a la voz 0, suelta */
        g_pc = 0;
        uint32_t f = here();
        b1(0x8B); b1(0x44); b1(0x24); b1(0x04);                  /* mov eax, [esp + 4] */
        b1(0x8B); b1(0x8C); b1(0x81); d4(0x2C4);                 /* mov ecx, [ecx + eax*4 + 2C4h] */
        b1(0x0F); b1(0xB6); b1(0x51); b1(0x64);                  /* movzx edx, byte [ecx + 64h] */
        b1(0x0F); b1(0xB7); b1(0x54); b1(0x51); b1(0x0A);        /* movzx edx, word [ecx + edx*2 + 0Ah] */
        b1(0x3B); b1(0xC2);                                      /* cmp eax, edx */
        b1(0x75); b1(0x06);                                      /* jne fin */
        b1(0xFF); b1(0x05); d4(N1 + 4);                          /* inc dword [soltadas] */
        b1(0xC2); b1(0x04); b1(0x00);                            /* fin: ret 4 */
        uint32_t isr = here();
        b1(0xA1); d4(A + 0x1000);                                /* mov eax, [ISTS] */
        store_eax(A + 0x1000);
        b1(0xA8); b1(0x10);                                      /* test al, 10h */
        b1(0x74); unsigned j = g_pc; b1(0);                      /* je fuera */
        b1(0xFF); b1(0x05); d4(N1);                              /* inc dword [avisos] */
        b1(0xFF); b1(0x35); d4(A + 0x1304);                      /* push dword [FEDECPARAM] */
        b1(0xB9); d4(TAB);                                       /* mov ecx, TAB */
        b1(0xE8); d4(f - (here() + 4));
        b1(0xA1); d4(A + 0x1100);                                /* mov eax, [FECTL] */
        b1(0x25); d4(0xFFFFFF1Fu);                               /* and eax: sigue */
        store_eax(A + 0x1100);
        g_code[j] = (uint8_t)(g_pc - j - 1);
        b1(0xB8); d4(1);
        b1(0xC2); b1(0x08); b1(0x00);
        uint32_t main_va = here();
        push(0); push(0); push(21); push(0x35); push(0); push(isr); push(KI);
        kcall("KeInitializeInterrupt");
        push(KI);
        kcall("KeConnectInterrupt");
        uint32_t lazo = here();
        push(N1 + 0xC); push(0); push(0);
        kcall("KeDelayExecutionThread");
        b1(0xFF); b1(0x0D); d4(N1 + 8);                          /* dec dword [vueltas] */
        b1(0x75); b1((uint8_t)(lazo - (here() + 1)));
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        CHECK(vm_alloc_at(&vm, TAB, 0x1000));
        wr(N1, 0), wr(N1 + 4, 0), wr(N1 + 8, 10), wr(N1 + 0xC, 0u - 10000), wr(N1 + 0x10, 0xFFFFFFFFu); /* 10 ms */
        for (uint32_t i = 0; i < 0x2C4 + 1024; i += 4) {
            wr(TAB + i, 0);
        }
        if (modo == 1) { /* un objeto con una voz, la 64 */
            const uint32_t O = TAB + 0x800;
            wr(O + 0x64, 1), wr(O + 0x0C, 64), wr(TAB + 0x2C4 + 64 * 4, O);
        }
        memset(vm.ram + VOZ, 0, 256 * 128);
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t e = i;
            memcpy(vm.ram + VOZ + i * 128 + 0x7C, &e, 4);
        }
        AW(0x1100, 0x88), AW(0x2000, 0);
        for (int i = 0; i < 3; i++) {
            AW(0x2054 + i * 0xC, modo == 2 && i == 1 ? 0 : 0xFFFF);
        }
        AW(0x202C, VOZ), AW(0x1504, 0x8000), AW(0x1000, 0xFFFFFFFFu), AW(0x1004, 0xAFB);
        AW(0x1100, 0), AW(0x2000, 0x0F);
        const char *foto;
        const unsigned su = apu_sueltas(&foto);
        if (modo < 2) {
            AW(0x20120, 0x1FFFF), AW(0x20124, 64), AW(0x20128, 64); /* encendida y apagada */
        }
        RunState st = RUN_ACTIVE; /* de a poco: con el sonido en su hilo, que le toque el procesador */
        const bool hilo = getenv("APU_HILO") != NULL;
        if (hilo) { /* hasta que él haga lo suyo (10 s como mucho) */
            wr(N1 + 8, 1000000);
        }
        for (int i = 0; i < 100000 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 20);
            if (hilo && i % 4 == 0) {
                usleep(200);
                if (rd(N1 + 8) > 10 && ((modo < 2 ? rd(N1) >= 1 : apu_sueltas(&foto) > su) || i > 60000)) {
                    wr(N1 + 8, 5);
                }
            }
        }
        CHECK(st == RUN_SYSTEM_STOP);
        if (modo == 0) {
            CHECK(rd(N1) >= 1 && rd(N1 + 4) == 0 && k.voces_nulas == rd(N1));
        } else if (modo == 1) {
            CHECK(rd(N1) >= 1 && rd(N1 + 4) == rd(N1) && k.voces_nulas == 0);
        } else {
            CHECK(rd(N1) == 0 && k.voces_nulas == 0 && apu_sueltas(&foto) > su && strstr(foto, "lista 1: 0>0"));
        }
        printf("5 avisos de voces paradas (modo %d): %u, soltadas %u, de una voz que no está %u, sueltas en una lista %u\n", modo, rd(N1),
               rd(N1 + 4), k.voces_nulas, apu_sueltas(&foto) - su);
        static char ap[16384];
        apu_diag(ap, sizeof(ap));
        if (getenv("VER_SONIDO")) {
            printf("%s\n", ap);
        }
        CHECK(strstr(ap, "FECTL") && strstr(ap, "lista 2") && (modo == 2 || strstr(ap, " 124=40@")));
        for (int i = 0; i < 3; i++) {
            AW(0x2054 + i * 0xC, 0xFFFF);
        }
        AW(0x1004, 0), AW(0x2000, 0), AW(0x1504, 0);
    }
#undef AW
}

/* v0.20.26: un hilo que no para (Conker, pintando la barra de carga) y otro de
 * menos prioridad con trabajo: cargando, la mitad del tiempo es suyo; y cuando
 * el primero solo espera a la GPU, todo. */
static uint64_t g_reloj;
static uint64_t reloj_falso(void) { return g_reloj; }
static void carga_tests(void)
{
    double ms[5];
    /* 0 jugando, 1 cargando, 2 jugando pero el primero espera a la GPU; v0.20.35:
     * 3 el primero espera al vblank (el video de carga de Unreal Championship 2),
     * 4 no para, y hay una interrupción cada 1 ms (el USB) */
    for (int modo = 0; modo < 5; modo++) {
        g_pc = 0;
        uint32_t otro = here();
        b1(0xB9); d4(2000000);                           /* mov ecx, vueltas */
        uint32_t l1 = here();
        b1(0xFF); b1(0x05); d4(SCRATCH + 0x30);          /* inc dword [..] */
        b1(0x49);                                        /* dec ecx */
        b1(0x75); b1((uint8_t)(l1 - (here() + 1)));      /* jnz l1 */
        mov_mem_imm(SCRATCH + 0x38, 1);
        b1(0x31); b1(0xC0); b1(0xC2); b1(0x04); b1(0x00);
        uint32_t main_va = here();
        push(0); push(0); push(0); push(0); push(otro); push(0); push(0); push(0x4000); push(0); push(SCRATCH);
        kcall("PsCreateSystemThreadEx");
        mov_mem_imm(SCRATCH + 0x3C, 1);
        uint32_t l2 = here();
        b1(0xFF); b1(0x05); d4(SCRATCH + 0x34);
        b1(0x83); b1(0x3D); d4(SCRATCH + 0x38); b1(0x00); /* cmp dword [..], 0 */
        b1(0x74); b1((uint8_t)(l2 - (here() + 1)));
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(SCRATCH + 0x38, 0), wr(SCRATCH + 0x3C, 0);
        k.ns_per_instr = 1;
        k.carga_prueba = modo == 1;
        RunState st = RUN_ACTIVE;
        while (st == RUN_ACTIVE && !rd(SCRATCH + 0x3C)) {
            st = runner_slice(&g_run, 1000);
        }
        CHECK(st == RUN_ACTIVE);
        for (int i = 0; i < K_MAX_THREADS; i++) {
            if (i != k.cur && k.threads[i].state == KT_READY) {
                k.threads[i].priority = k.threads[k.cur].priority - 1;
            }
        }
        uint64_t t0 = k.now_ns, c0 = k.carga_ns; /* sin lo que se le suma por el reloj de verdad */
        int uno = k.cur;
        bool quieto = false;
        uint64_t usb = 0;
        while (st == RUN_ACTIVE && k.now_ns - k.carga_ns - (t0 - c0) < 400000000u) {
            st = runner_slice(&g_run, 50000);
            if (modo == 2 && k.cur == uno && st == RUN_ACTIVE && hw_pfifo_on()) { /* como si diera vueltas esperando a la GPU */
                g_run.cpu.idle = true;
                if (!quieto) {
                    uint32_t put = 0;
                    hw_pfifo_hold(true);
                    quieto = true;
                    hw_mmio(&k, 0xFD003240u, 4, true, &put), put = 4, hw_mmio(&k, 0xFD800040u, 4, true, &put);
                }
                kps_idle_skip(&k, false);
                CHECK(k.cede == (k.threads[uno ^ 1].state == KT_READY || k.threads[uno + 1].state == KT_READY));
                g_run.cpu.idle = false;
                g_run.quantum_left = 0;
            }
            if (modo == 3 && k.cur == uno && st == RUN_ACTIVE) {
                kps_idle_skip(&k, true);
                if (!k.cede) {
                    k.now_ns += 1000000u; /* al evento siguiente, y su ISR */
                }
                CHECK(kps_schedule(&k, &g_run.cpu, false));
                g_run.quantum_left = 2000000;
            }
            if (modo == 4 && st == RUN_ACTIVE && k.now_ns / 1000000u != usb) { /* como al volver de un ISR */
                usb = k.now_ns / 1000000u;
                CHECK(kps_schedule(&k, &g_run.cpu, false));
                g_run.quantum_left = 2000000;
            }
        }
        if (quieto) {
            hw_pfifo_hold(false);
        }
        CHECK(st == RUN_SYSTEM_STOP);
        ms[modo] = (double)(k.now_ns - k.carga_ns - (t0 - c0)) / 1e6;
        CHECK(modo == 1 || k.carga_ns == c0);
    }
    /* v0.20.27: cargando, el reloj del juego no va más lento que el de verdad */
    {
        uint64_t g0 = k.now_ns, s0 = k.carga_ns;
        g_reloj = 1000000000u;
        k.carga_prueba = false;
        kps_carga_reloj(&k, reloj_falso);
        g_reloj += 5000000u;
        kps_carga_reloj(&k, reloj_falso);
        CHECK(k.now_ns == g0); /* jugando no se toca */
        k.carga_prueba = true;
        kps_carga_reloj(&k, reloj_falso); /* la primera vez solo mira */
        CHECK(k.now_ns == g0);
        for (int i = 0; i < 1000; i++) { /* 1 ms del juego en 2.2 de verdad */
            k.now_ns += 1000000u, g_reloj += 2200000u;
            kps_carga_reloj(&k, reloj_falso);
        }
        CHECK(k.now_ns - g0 == 2200000000u && k.carga_ns - s0 == 1200000000u);
        k.now_ns += 3000000u, g_reloj += 1000000u; /* el juego más rápido: así se queda */
        kps_carga_reloj(&k, reloj_falso);
        CHECK(k.now_ns - g0 == 2203000000u);
        g_reloj += 60000000000u; /* la consola suspendida */
        kps_carga_reloj(&k, reloj_falso);
        CHECK(k.now_ns - g0 == 2223000000u);
        k.carga_prueba = false;
        kps_carga_reloj(&k, reloj_falso);
        CHECK(!k.carga_real);
    }
    printf("3g un hilo que carga detrás de uno que no para: jugando %.0f ms, cargando %.0f ms, si el otro espera a la GPU %.0f ms, al vblank %.0f ms, y si no para y hay interrupciones %.0f ms\n", ms[0], ms[1], ms[2], ms[3], ms[4]);
    CHECK(ms[3] < 90 && ms[4] < 150);
    CHECK(ms[0] > 40 && ms[1] < 20 && ms[1] * 3 < ms[0]);
    CHECK(!hw_pfifo_on() || ms[2] * 2 < ms[0]);
}

/* v0.20.36: la espera de D3D a la GPU (Unreal Championship 2). Mientras no llega,
 * espera; si llega, sigue; si otro hilo la hizo pasar de largo, también. */
static void espera_pasada_tests(void)
{
    const uint32_t G = SCRATCH + 0x560, SI = SCRATCH + 0x564;
    for (int modo = 0; modo < 3; modo++) {
        g_pc = 0;
        uint32_t main_va = here();
        b1(0xB8); d4(2);                                   /* mov eax, 2 (el límite) */
        b1(0xBA); d4(G);                                   /* mov edx, la cuenta de la GPU */
        b1(0xBE); d4(0x79A7);                              /* mov esi, lo último pedido */
        uint32_t l = here();
        b1(0x8B); b1(0x0A); b1(0x8B); b1(0xFE); b1(0x2B); b1(0xF9); b1(0x3B); b1(0xC7);
        b1(0x72); b1((uint8_t)(l - (here() + 1)));         /* jb l */
        mov_mem_imm(SI, 1);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(G, 0x7990), wr(SI, 0);
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 50 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 1000);
        }
        CHECK(st == RUN_ACTIVE && !rd(SI) && !k.pasadas); /* no llegó: sigue ahí */
        wr(G, modo == 0 ? 0x79A5 : modo == 1 ? 0x8A3F : 0xF0000000u);
        for (int i = 0; i < 50 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 1000);
        }
        if (modo == 2) {
            CHECK(!rd(SI) && !k.pasadas); /* eso no es la cuenta de la GPU */
        } else {
            CHECK(st == RUN_SYSTEM_STOP && rd(SI) == 1 && k.pasadas == (unsigned)modo);
        }
    }
    printf("3h la espera de D3D que la GPU ya pasó: sigue\n");
}

/* v0.20.40: esperar a que la GPU termine preguntando sin parar (D3DDevice_IsBusy
 * en un bucle): el push buffer está en un FLIP_STALL, y hasta el vblank no sigue */
static void sondeo_tests(void)
{
    const uint32_t NVA = 0xFD000000u, PBA = 0x380000u, SI = SCRATCH + 0x564;
    for (int modo = 0; modo < 2; modo++) { /* bloques (y JIT en ARM64), y de a una */
        g_pc = 0;
        uint32_t main_va = here();
        uint32_t l = here();
        b1(0xA1); d4(NVA + 0x3240);                        /* mov eax, [PUT] */
        b1(0x8B); b1(0x0D); d4(NVA + 0x3244);              /* mov ecx, [GET] */
        b1(0x3B); b1(0xC1);                                /* cmp eax, ecx */
        b1(0x75); b1((uint8_t)(l - (here() + 1)));         /* jne l */
        mov_mem_imm(SI, 1);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        g_run.cpu.use_blocks = modo == 0;
        g_run.cpu.jit_hot = modo == 0 ? 1 : 0;
        wr(SI, 0);
        const uint32_t H = 0x6; /* un Kelvin en la RAMHT (0x10000 de PRAMIN) */
        uint32_t v = 0x100;
        hw_mmio(&k, NVA + 0x2210u, 4, true, &v);
        v = H;
        hw_mmio(&k, NVA + 0x700000u + 0x10000 + 8 * H, 4, true, &v);
        v = 0x80000000u | (0x2000 >> 4);
        hw_mmio(&k, NVA + 0x700000u + 0x10000 + 8 * H + 4, 4, true, &v);
        v = 0x97;
        hw_mmio(&k, NVA + 0x700000u + 0x2000, 4, true, &v);
        static const uint32_t pb[] = {(1u << 18) | 0x0000, 0x6, /* SET_OBJECT */
                                      (1u << 18) | 0x0128, 2, (1u << 18) | 0x0120, 0, (1u << 18) | 0x0124, 1,
                                      (1u << 18) | 0x012C, 0, (1u << 18) | 0x0130, 0};
        memcpy(vm.ram + PBA, pb, sizeof(pb));
        v = 1;
        hw_mmio(&k, NVA + 0x400720u, 4, true, &v);
        v = PBA;
        hw_mmio(&k, NVA + 0x800044u, 4, true, &v);
        v = PBA + (uint32_t)sizeof(pb);
        hw_mmio(&k, NVA + 0x800040u, 4, true, &v);
        k.irq_obj[HW_IRQ_NV2A] = SCRATCH + 0x700; /* como si el juego atendiera el vblank (sin encenderlo) */
        uint64_t t0 = k.now_ns, i0 = g_run.cpu.icount;
        RunState st = RUN_ACTIVE;
        uint32_t get = 0, put = 1;
        hw_mmio(&k, NVA + 0x3244u, 4, false, &get), hw_mmio(&k, NVA + 0x3240u, 4, false, &put);
        CHECK(get != put); /* detenido en el flip */
        for (int i = 0; i < 4000 && st == RUN_ACTIVE && (k.now_ns - t0 < 100000000u || k.sondeos <= 3); i++) {
            st = runner_slice(&g_run, 100000);
        }
        CHECK(st == RUN_ACTIVE && !rd(SI) && k.sondeos > 3);
        CHECK(k.now_ns - t0 >= 100000000u && g_run.cpu.icount - i0 < 30000000u); /* 100 ms con poca CPU, no 100 millones (holgado: con ASan y la PC ocupada tarda en darse cuenta) */
        if (g_run.cpu.icount - i0 >= 1000000u) {
            printf("  %llu instrucciones en %llu us, %u esperas\n", (unsigned long long)(g_run.cpu.icount - i0),
                   (unsigned long long)(k.now_ns - t0) / 1000, k.sondeos);
        }
        v = 2;
        hw_mmio(&k, NVA + 0x40071Cu, 4, true, &v); /* el flip */
        for (int i = 0; i < 50 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 100000);
        }
        CHECK(st == RUN_SYSTEM_STOP && rd(SI) == 1);
        k.irq_obj[HW_IRQ_NV2A] = 0;
    }
    printf("3j esperar a la GPU preguntando: se salta\n");
}

/* v0.20.52: de dónde sale un número inválido (cpu_run_mira) */
static void mira_tests(void)
{
    g_pc = 0;
    uint32_t main_va = here();
    b1(0xD9); b1(0xE8);                                    /* fld1 */
    b1(0xD9); b1(0xFA);                                    /* fsqrt: bien */
    b1(0xD9); b1(0xE0);                                    /* fchs */
    uint32_t mala = here();
    b1(0xD9); b1(0xFA);                                    /* fsqrt de -1 */
    b1(0xD9); b1(0xFA);                                    /* de un inválido: no es de aquí */
    b1(0xD8); b1(0xC0);                                    /* fadd st0, st0: tampoco */
    b1(0xD9); b1(0x1D); d4(SCRATCH + 0x5C0);               /* fstp */
    b1(0xF4);
    static Cpu fc;
    static CpuInv v;
    boot(main_va);
    cpu_init(&fc, &vm);
    fc.eip = main_va;
    fc.r[R_ESP] = SCRATCH + 0x380;
    CHECK(cpu_run_mira(&fc, 100, &v) == CPU_HLT);
    CHECK(v.n == 1 && v.total == 1 && v.q[0].eip == mala && v.q[0].veces == 1 && v.q[0].st0 == -1.0 && v.q[0].b[1] == 0xFA && v.instr == 8);
    CHECK((rd(SCRATCH + 0x5C0) & 0x7FC00000u) == 0x7FC00000u);
}

/* v0.20.52: el juego y la gráfica a la vez (kps_adelanta_flip), como Max Payne: en
 * cada cuadro calcula (más de un vblank de verdad, mucho menos del suyo), manda sus
 * órdenes en dos partes, y al empezar el siguiente espera a que la gráfica termine
 * lo que mandó. La gráfica (su hilo) recorre 1 MB por cuadro y al final espera al
 * vblank para seguir con el otro. */
static bool adelanto_una(void)
{
    const uint32_t NVA = 0xFD000000u, PBA = 0x800000u, KI = SCRATCH + 0x640, NC = SCRATCH + 0x56C, N = 40, TAM = 0x100000, ANILLO = 4 * TAM;
    double ms[2];
    bool lento = false, sobra = true;
    uint32_t vueltas = 50000;
    for (int modo = -1; modo < 2; modo++) { /* primero cuánto tarda aquí; sin adelantar; y adelantando */
        g_pc = 0;
        uint32_t isr = here();
        mov_mem_imm(NVA + 0x600100u, 1);                   /* PCRTC_INTR_0: atendido */
        b1(0xA1); d4(NVA + 0x400710u);                     /* mov eax, [PGRAPH_SURFACE] */
        b1(0x8B); b1(0xC8);                                /* mov ecx, eax */
        b1(0xC1); b1(0xE8); b1(4);                         /* shr eax, 4 */
        b1(0x33); b1(0xC1);                                /* xor eax, ecx */
        b1(0xA9); d4(0x00700000u);                         /* test eax, ¿lectura == escritura? */
        b1(0x75); b1(10);                                  /* jnz: nada que mostrar */
        mov_mem_imm(NVA + 0x40071Cu, 2);                   /* el flip */
        b1(0xB8); d4(1);
        b1(0xC2); b1(0x08); b1(0x00);
        uint32_t main_va = here();
        push(0); push(0); push(23); push(0x33); push(0x77); push(isr); push(KI);
        kcall("KeInitializeInterrupt");
        push(KI);
        kcall("KeConnectInterrupt");
        mov_mem_imm(NVA + 0x140u, 1);
        mov_mem_imm(NVA + 0x600140u, 1);
        b1(0xBE); d4(PBA);                                 /* mov esi, el push buffer */
        uint32_t cuadro = here();
        for (int mitad = 0; mitad < 2; mitad++) {
            b1(0xB9); d4(vueltas);                         /* mov ecx: lo que calcula */
            uint32_t l = here();
            b1(0x33); b1(0xD1);                            /* xor edx, ecx (no es una espera) */
            b1(0x49);
            b1(0x75); b1((uint8_t)(l - (here() + 1)));
            b1(0x81); b1(0xC6); d4(TAM / 2);               /* add esi */
            if (mitad) {
                b1(0x81); b1(0xFE); d4(PBA + ANILLO);      /* cmp esi, el final: la vuelta */
                b1(0x75); b1(5);
                b1(0xBE); d4(PBA);
            }
            b1(0x89); b1(0x35); d4(NVA + 0x800040u);       /* mov [PUT], esi */
        }
        uint32_t w = here();
        b1(0x8B); b1(0xC6);                                /* mov eax, esi */
        b1(0x2B); b1(0x05); d4(NVA + 0x800044u);           /* sub eax, [GET] */
        b1(0x25); d4(ANILLO - 1);                          /* and eax: cuánto falta */
        b1(0x83); b1(0xF8); b1(12);                        /* cmp eax, 12 (el cambio de cuadro) */
        b1(0x77); b1((uint8_t)(w - (here() + 1)));         /* ja w */
        b1(0xFF); b1(0x05); d4(NC);                        /* inc dword [cuadros] */
        b1(0x83); b1(0x3D); d4(NC); b1((uint8_t)N);        /* cmp dword [cuadros], N */
        b1(0x0F); b1(0x82); d4(cuadro - (here() + 4));     /* jb cuadro */
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(NC, 0);
        k.ns_per_instr = 1;
        k.sin_adelanto = modo < 1;
        const uint32_t H = 0x6;
        uint32_t v = 0x100;
        hw_mmio(&k, NVA + 0x2210u, 4, true, &v);
        v = H;
        hw_mmio(&k, NVA + 0x700000u + 0x10000 + 8 * H, 4, true, &v);
        v = 0x80000000u | (0x2000 >> 4);
        hw_mmio(&k, NVA + 0x700000u + 0x10000 + 8 * H + 4, 4, true, &v);
        v = 0x97;
        hw_mmio(&k, NVA + 0x700000u + 0x2000, 4, true, &v);
        for (uint32_t c = 0; c < 4; c++) { /* cada cuadro: relleno (NO_OPERATION 0) y el cambio */
            uint32_t *p = (uint32_t *)(void *)(vm.ram + PBA + c * TAM), m = TAM / 4;
            for (uint32_t i = 0; i < m; i += 2) {
                p[i] = (1u << 18) | 0x0100, p[i + 1] = 0;
            }
            p[m - 6] = (1u << 18) | 0x012C, p[m - 5] = 0;
            p[m - 4] = 0, p[m - 3] = (1u << 18) | 0x0130, p[m - 2] = 0; /* 0: un paquete vacío */
            p[m - 1] = c < 3 ? 0 : PBA | 1; /* el último, a la vuelta */
        }
        static const uint32_t ini[] = {(1u << 18) | 0x0000, 0x6, (1u << 18) | 0x0128, 2, (1u << 18) | 0x0120, 0, (1u << 18) | 0x0124, 1};
        memcpy(vm.ram + PBA - sizeof(ini), ini, sizeof(ini));
        v = 1;
        hw_mmio(&k, NVA + 0x400720u, 4, true, &v);
        v = PBA;
        hw_mmio(&k, NVA + 0x800040u, 4, true, &v);
        v = PBA - (uint32_t)sizeof(ini);
        hw_mmio(&k, NVA + 0x800044u, 4, true, &v);
        v = PBA;
        hw_mmio(&k, NVA + 0x800040u, 4, true, &v);
        hw_set_pace(true);
        k.now_ns += 16683350u;
        hw_tick(&k); /* el freno cuenta desde aquí */
        uint64_t v0 = hw_stats()->vblanks, g0 = k.now_ns, t0 = prof_now_ns(), b0, b1_, x;
        hw_pfifo_stats(&x, &b0, &x, &x);
        RunState st = RUN_ACTIVE;
        while (st == RUN_ACTIVE && prof_now_ns() - t0 < 30000000000u) {
            st = runner_slice(&g_run, 100000);
        }
        double t = (double)(prof_now_ns() - t0) / 1e6;
        unsigned vb = (unsigned)(hw_stats()->vblanks - v0);
        CHECK(st == RUN_SYSTEM_STOP && rd(NC) == N);
        hw_pfifo_hold(true), hw_pfifo_hold(false);
        hw_pfifo_stats(&x, &b1_, &x, &x);
        double gr = (double)(b1_ - b0) / 1e6 / N;
        hw_set_pace(false);
        if (modo < 0) { /* de cálculo, por cuadro: el doble que la gráfica y más que un vblank */
            double por = t / N - gr, q = gr * 2 > 22 ? gr * 2 : 22;
            q = 50000 * q / (por > 1 ? por : 1);
            vueltas = q < 50000 ? 50000 : q > 1200000 ? 1200000 : (uint32_t)q;
            continue;
        }
        ms[modo] = t;
        printf("%s: %.1f ms por cuadro (la gráfica, %.1f), %.2f vblanks y %.1f ms del juego; %u adelantos\n",
               modo ? "  y adelantando el vblank" : "3l el juego y la gráfica, uno y después el otro", t / N, gr,
               (double)vb / N, (double)(k.now_ns - g0) / 1e6 / N, k.adelantos);
        sobra &= gr < 12; /* con qemu en una PC lenta el hilo de la gráfica no llega a un cuadro por vblank: es otro caso */
        CHECK(!sobra || (vb >= N - 3 && vb <= N + 4)); /* un cuadro por vblank, igual que sin adelantarlos */
        lento |= !modo && t / N > 20; /* (con qemu el JIT llega de sobra a los 60: no hay nada que adelantar) */
        CHECK(modo || k.adelantos == 0);
    }
    k.sin_adelanto = false;
    return !lento || !sobra || (k.adelantos > N / 2 && ms[1] < ms[0]); /* cuánto se gana depende de los núcleos de la PC */
}

static void adelanto_tests(void)
{
    if (hw_pfifo_on()) {
        return;
    }
    setenv("XBOXNX_PFIFO_HILO", "1", 1);
    hw_pfifo_set(true);
    CHECK(hw_pfifo_on());
    bool bien = false;
    for (int i = 0; i < 4 && !bien; i++) { /* mide tiempo de verdad: con la PC ocupada, otra vez */
        bien = adelanto_una();
    }
    CHECK(bien);
    hw_pfifo_exit();
    unsetenv("XBOXNX_PFIFO_HILO");
}

/* v0.20.48: el juego deja una orden al DSP de los efectos y da vueltas hasta que
 * la lea. Aquí, un programa del DSP que hace 30000 instrucciones por cuadro y
 * luego pone la orden en 0: con 1000 instrucciones por cuadro son 20 ms por
 * orden; dejándole terminar, uno o dos cuadros (0,67 ms). */
static void dsp_tests(void)
{
    const uint32_t AP = 0xFE800000u, SCR = 0x3A0000u, TAB = 0x3B0000u, ORDEN = SCR + 0x2800, SI = SCRATCH + 0x5B0;
    static const uint32_t prog[] = {
        0x0A8581, 0x000000,           /*  0 jclr #1, x:FFFFC5, 0: el cuadro empieza */
        0x08F485, 0x000002,           /*  2 movep #2, x:FFFFC5 */
        0x061E80, 0x000009,           /*  4 do #30, 9 */
        0x06E883, 0x000008,           /*  6 do #1000, 8 */
        0x000000, 0x000000,           /*  8 nop / 9 nop */
        0x08F494, 0x000100,           /*  A movep #100h, x:FFFFD4: la lista de transferencias */
        0x08F496, 0x000001,           /*  C movep #1, x:FFFFD6: ya */
        0x08F484, 0x000001,           /*  E movep #1, x:FFFFC4: terminó el cuadro */
        0x0C0000,                     /* 10 jmp 0 */
    };
    uint64_t tardo[2] = {0};
    for (int modo = 0; modo < 2; modo++) { /* bloques (y JIT en ARM64), y de a una */
        g_pc = 0;
        uint32_t main_va = here();
        b1(0xB8); d4(0x80000000u | (ORDEN - 0x10));        /* mov eax, orden - 10h */
        b1(0xB9); d4(5);                                   /* mov ecx, 5 */
        uint32_t otra = here();
        b1(0xC7); b1(0x40); b1(0x10); d4(2);               /* mov [eax + 10h], 2 */
        uint32_t l = here();
        b1(0x83); b1(0x78); b1(0x10); b1(0x00);            /* cmp [eax + 10h], 0 */
        b1(0x75); b1((uint8_t)(l - (here() + 1)));         /* jne l */
        b1(0x49);                                          /* dec ecx */
        b1(0x75); b1((uint8_t)(otra - (here() + 1)));      /* jnz otra */
        mov_mem_imm(SI, 1);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        g_run.cpu.use_blocks = modo == 0;
        g_run.cpu.jit_hot = modo == 0 ? 1 : 0;
        wr(SI, 0);
        memset(vm.ram + SCR, 0, 0x4000);
        memcpy(vm.ram + SCR, prog, sizeof(prog));
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t e[2] = {SCR + i * 0x1000, 0};
            memcpy(vm.ram + TAB + i * 8, e, 8);
        }
        static const uint32_t lista[7] = {0x4000, 0x9E2, 1, 0x110, 0x2800, 0, 0}; /* una palabra de x:110h a la orden */
#define AW(o, val) (v = (val), hw_mmio(&k, AP + (o), 4, true, &v))
        uint32_t v;
        for (int i = 0; i < 3; i++) {
            AW(0x2054 + i * 0xC, 0xFFFF); /* sin voces */
        }
        AW(0x2040, TAB), AW(0x20D4, 3);
        AW(0x2000, 0x18), AW(0x1100, 0); /* SECTL, FECTL */
        AW(0x3FFFC, 1), AW(0x3FFFC, 3);
        for (uint32_t i = 0; i < 7; i++) {
            AW(0x30000 + 4 * (0x100 + i), lista[i]);
        }
        AW(0x30000 + 4 * 0x110, 0);
#undef AW
        uint64_t t0 = k.now_ns;
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 400000 && st == RUN_ACTIVE && k.now_ns - t0 < 2000000000u; i++) {
            st = runner_slice(&g_run, 100000);
        }
        tardo[modo] = k.now_ns - t0;
        v = 0;
        hw_mmio(&k, AP + 0x3FFFC, 4, true, &v); /* el DSP, apagado */
        CHECK(st == RUN_SYSTEM_STOP && rd(SI) == 1);
        if (modo == 0) {
            CHECK(k.dsp_esperas >= 5 && k.dsp_esperas <= 40 && k.dsp_ns <= tardo[0]);
            /* 5 órdenes; antes, unos 100 ms. Con el audio en su hilo depende también
             * de cuándo le toca el procesador (v0.20.49: a veces pasaba de 25) */
            CHECK(tardo[0] < (getenv("APU_HILO") ? 75000000u : 25000000u));
        }
    }
    printf("5 esperar al DSP de los efectos: 5 órdenes en %.1f ms (sin saltos %.1f)\n", tardo[0] / 1e6, tardo[1] / 1e6);
}

/* v0.20.42: el video del inicio de Conker. Cada cuadro llama una vez a la función
 * de carga; aquí, una de mentira que termina un pedazo cada 3 ms. Con el parche,
 * varios pedazos por cuadro, sin pasar de unos 8 ms, y nada cuando ya terminó.
 * v0.20.44: y con un botón apretado mientras copia, el video se acaba ahí. */
static void copia_tests(void)
{
    const uint32_t EN = SCRATCH + 0x570, FALTA = SCRATCH + 0x574, T0 = SCRATCH + 0x578, CUADROS = SCRATCH + 0x57C, BASE = 0x10000u, IV = SCRATCH + 0x580, PEOR = SCRATCH + 0x588, PAD = SCRATCH + 0x590, FINV = SCRATCH + 0x5A0, VIDEO = SCRATCH + 0x5A4;
    unsigned cuadros[3] = {0}, peor[3] = {0};
    for (int con = 0; con < 3; con++) {
        g_pc = 0;
        const uint32_t tick = kernel_data_va(&k, "KeTickCount");
        uint32_t botones = here();                    /* el mando: apretado (en 2, siempre; si no, cuando ya copió) */
        b1(0x83); b1(0x3D); d4(FALTA); b1(0);         /* cmp dword [falta], 0 */
        b1(0xB8); d4(0x10);                           /* mov eax, Start */
        b1(con == 2 ? 0xEB : 0x74); b1(5);            /* je / jmp */
        b1(0xB8); d4(0);
        store_eax(PAD + 8);
        b1(0xB8); d4(PAD); b1(0xC3);
        uint32_t cargar = here();                     /* si pasaron 3 ms desde la última: un pedazo menos */
        b1(0xA1); d4(tick);
        b1(0x2B); b1(0x05); d4(T0);                   /* sub eax, [t0] */
        b1(0x83); b1(0xF8); b1(3);                    /* cmp eax, 3 */
        b1(0x72); b1(25);                             /* jb fin */
        b1(0x83); b1(0x3D); d4(FALTA); b1(0);         /* cmp dword [falta], 0 */
        b1(0x74); b1(16);                             /* jz fin */
        b1(0xFF); b1(0x0D); d4(FALTA);                /* dec dword [falta] */
        b1(0xA1); d4(tick);
        store_eax(T0);
        b1(0xC3);
        uint32_t gestor = here();
        b1(0xB8); d4(0x1234); b1(0xC3);
        uint32_t falta = here();                      /* (gestor, 3) stdcall */
        b1(0xA1); d4(FALTA);
        b1(0xC2); b1(8); b1(0);
        uint32_t f = here();
        b1(0x56); b1(0x57); b1(0x6A); b1(1); b1(0x8B); b1(0xF8);
        b1(0xE8); d4(botones - (here() + 4));
        b1(0x83); b1(0xC4); b1(4); b1(0x8B); b1(0xF0);
        b1(0xE8); d4(cargar - (here() + 4));
        b1(0x6A); b1(3);
        b1(0xE8); d4(gestor - (here() + 4));
        b1(0x50);
        b1(0xE8); d4(falta - (here() + 4));
        b1(0x85); b1(0xC0); b1(0x75); b1(18);         /* sigue copiando: no mira los botones */
        b1(0xF7); b1(0x46); b1(8); d4(0x4110);        /* test dword [esi + 8], botones */
        b1(0x74); b1(9);
        b1(0xFF); b1(0x05); d4(EN);                   /* inc dword [en] */
        b1(0x5F); b1(0x5E); b1(0xC3);
        b1(0xA1); d4(VIDEO);                          /* ¿sigue el video? */
        b1(0x85); b1(0xC0); b1(0x75); b1(15);
        b1(0xE8); d4(gestor - (here() + 4));          /* se acabó */
        mov_mem_imm(FINV, 1);
        b1(0x5F); b1(0x5E); b1(0xC3);
        uint32_t main_va = here();
        uint32_t cuadro = here();
        b1(0xBB); d4(0x5A5A5A5A);                     /* mov ebx: que vuelva igual */
        b1(0xFF); b1(0x05); d4(CUADROS);
        b1(0x8B); b1(0x35); d4(tick);                 /* mov esi, [tick] */
        b1(0xE8); d4(f - (here() + 4));
        b1(0xA1); d4(tick);
        b1(0x2B); b1(0xC6);                           /* sub eax, esi: lo que duró */
        b1(0x3B); b1(0x05); d4(PEOR);                 /* cmp eax, [peor] */
        b1(0x76); b1(5);                              /* jbe */
        store_eax(PEOR);
        b1(0x81); b1(0xFB); d4(0x5A5A5A5A);           /* cmp ebx */
        b1(0x74); b1(1); b1(0xCC);                    /* je; int3 */
        push(IV); push(0); push(0);
        kcall("KeDelayExecutionThread");              /* el resto del cuadro: 20 ms */
        b1(0xA1); d4(FINV);
        b1(0x6B); b1(0xC0); b1(3);                    /* imul eax, 3 */
        b1(0x03); b1(0x05); d4(EN);                   /* add eax, [en] */
        b1(0x83); b1(0xF8); b1(3);                    /* cmp eax, 3 */
        b1(0x72); b1((uint8_t)(cuadro - (here() + 1))); /* jb cuadro */
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        CHECK(vm_alloc_at(&vm, BASE, 0x1000));
        wr(BASE + 0x108, 0xE40), wr(BASE + 0x118, BASE + 0x180), wr(BASE + 0x188, 0x4D530051u);
        CHECK(kernel_data_va(&k, "KeTickCount") == tick);
        if (con) {
            CHECK(parches_aplicar(&vm, BASE, CODE - BASE + sizeof(g_code), tick) == 1);
        }
        wr(EN, 0), wr(FINV, 0), wr(VIDEO, 1), wr(FALTA, 40), wr(T0, 0), wr(CUADROS, 0), wr(PEOR, 0), wr(IV, (uint32_t)-200000), wr(IV + 4, 0xFFFFFFFFu);
        k.ns_per_instr = 1;
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 2000000 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 100000);
        }
        CHECK(st == RUN_SYSTEM_STOP && (con == 2 ? rd(FALTA) > 30 && rd(FINV) == 1 && !rd(EN) : !rd(FALTA) && rd(EN) == 3 && !rd(FINV)));
        cuadros[con] = rd(CUADROS), peor[con] = rd(PEOR);
    }
    printf("3l la copia del inicio de Conker: %u cuadros sin el parche, %u con él (la llamada más larga, %u y %u ms), %u con un botón apretado\n", cuadros[0], cuadros[1], peor[0], peor[1], cuadros[2]);
    CHECK(cuadros[2] == 1);
    CHECK(cuadros[0] >= 40 && cuadros[1] * 2 < cuadros[0] && cuadros[1] >= 10);
    CHECK(peor[1] >= 6 && peor[1] <= 11);
}

/* v0.20.43: el color de los videos de la XDK (source/xmv_color.inc), llamado como lo
 * llama el juego. La cuenta de aquí es la del original paso a paso (en ARM64, contra
 * la versión NEON). La función del juego en sí no está en las pruebas: aquí se ve
 * que una que solo empieza igual no se toca. */
static uint32_t color_ref(int y, int u, int v)
{
    volatile float fy = (float)((y - 16) * 38139), b = (float)(u - 128) * 66126.0f, r = (float)(v - 128) * 52298.0f;
    volatile float gv = (float)(v - 128) * -26640.0f, gu = (float)(u - 128) * -12812.0f, g = fy + gv;
    g = g + gu;
    b = b + fy;
    r = r + fy;
    long c[3] = {lrintf(b) >> 15, lrintf(g) >> 15, lrintf(r) >> 15};
    uint32_t p = 0xFF000000u;
    for (int i = 0; i < 3; i++) {
        p |= (uint32_t)(c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i]) << (8 * i);
    }
    return p;
}

static void xmv_tests(void)
{
    const uint32_t Y = 0x03000000u, U = 0x03010000u, V = 0x03018000u, D = 0x03020000u;
    unsigned mal = 0, puntos = 0, s = 99;
    static uint8_t y[16][16], u[8][8], v[8][8];
    for (int it = 0; it < 60; it++) {
        const uint32_t yp = 16u + 16u * (unsigned)(it % 41), cp = 8u + 8u * (unsigned)(it % 41), dp = 64u + 64u * (unsigned)(it % 11);
        const uint32_t ya = Y + (unsigned)it * 131u, ua = U + (unsigned)it * 77u, va = V + (unsigned)it * 45u, da = D + (unsigned)it * 260u;
        g_pc = 0;
        uint32_t f = here();
        b1(0xCD); b1(0x3F); b1(XMV_COLOR_ORD & 0xFF); b1(XMV_COLOR_ORD >> 8);
        uint32_t main_va = here();
        b1(0xBB); d4(0x5A5A5A5A);                     /* mov ebx */
        b1(0x89); b1(0xE6);                           /* mov esi, esp */
        push(dp); push(da); push(cp); push(yp); push(va); push(ua); push(ya);
        b1(0xE8); d4(f - (here() + 4));
        b1(0x3B); b1(0xF4);                           /* cmp esi, esp: sacó los 7 */
        b1(0x74); b1(1); b1(0xCC);
        b1(0x81); b1(0xFB); d4(0x5A5A5A5A);
        b1(0x74); b1(1); b1(0xCC);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        CHECK(vm_alloc_at(&vm, Y, 0x40000));
        for (int i = 0; i < 384; i++) {
            s = s * 1103515245u + 12345u;
            uint8_t b = it % 4 ? (uint8_t)(s >> 16) : s & 0x10000 ? 255 : 0; /* también los extremos */
            if (i < 256) {
                y[i / 16][i % 16] = b;
            } else if (i < 320) {
                u[(i - 256) / 8][i % 8] = b;
            } else {
                v[(i - 320) / 8][i % 8] = b;
            }
        }
        for (uint32_t i = 0; i < 16; i++) {
            vm_write(&vm, ya + i * yp, y[i], 16);
        }
        for (uint32_t i = 0; i < 8; i++) {
            vm_write(&vm, ua + i * cp, u[i], 8), vm_write(&vm, va + i * cp, v[i], 8);
        }
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 100 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 100000);
        }
        CHECK(st == RUN_SYSTEM_STOP && (k.video_visto || k.video_t));
        for (uint32_t i = 0; i < 16; i++) {
            for (uint32_t j = 0; j < 16; j++) {
                puntos++;
                mal += rd(da + i * dp + 4 * j) != color_ref(y[i][j], u[i / 2][j / 2], v[i / 2][j / 2]);
            }
        }
    }
    static const uint8_t casi[] = {0x55, 0x8B, 0xEC, 0x53, 0x56, 0x57, 0x8B, 0x75, 0x08, 0x8B, 0x7D, 0x1C};
    vm_write(&vm, Y + 0x100, casi, sizeof(casi));
    CHECK(xmv_color_poner(&vm, Y, 0x4000) == 0 && rd(Y + 0x100) == 0x53EC8B55u);
    printf("3n el color de los videos: %u puntos, %u distintos\n", puntos, mal);
    CHECK(!mal);
}

/* v0.20.41: el reloj del juego contra el de verdad.
 * a) cargando (miles de dibujos sin mostrar un cuadro) y con el juego por
 *    delante: el freno del vblank dormía lo que iba adelante, y el reloj de la
 *    carga se lo sumaba otra vez al juego. Tocaba otro vblank en el momento, y
 *    el hilo que cargaba no corría nunca (Conker, pegado al iniciar).
 * b) esperando al vblank en un bucle con una lectura de la SD en curso: el
 *    tiempo se quedaba casi quieto y el sonido sin datos (el menú de Halo 2).
 * c) v0.20.43: un video (xmv_color.inc) con el procesador ocupado: el juego va a
 *    la hora, no en cámara lenta.
 * d) v0.20.49: un logo que espera pidiendo la hora y poniendo la curva de brillo
 *    en cada vuelta (Max Payne): el tiempo del juego no se atrasa. */
static void reloj_tests(const char *iso)
{
    const uint32_t KI = SCRATCH + 0x640, FIN = SCRATCH + 0x568, NISR = SCRATCH + 0x500;
    for (int modo = 0; modo < 6; modo++) { /* 4: como 3, con rdtsc; 5: v0.20.76, dando vueltas (Doom 3 al abrir) */
        g_pc = 0;
        uint32_t isr = here();
        mov_mem_imm(0xFD600100u, 1);                 /* PCRTC_INTR_0: atendido */
        b1(0xFF); b1(0x05); d4(NISR);                /* inc dword [vblanks] */
        b1(0xB8); d4(1);
        b1(0xC2); b1(0x08); b1(0x00);                /* ret 8 */
        uint32_t main_va = here();
        push(0); push(0); push(23); push(0x33); push(0x77); push(isr); push(KI);
        kcall("KeInitializeInterrupt");
        push(KI);
        kcall("KeConnectInterrupt");
        mov_mem_imm(0xFD000140u, 1);                 /* PMC_INTR_EN_0 */
        mov_mem_imm(0xFD600140u, 1);                 /* PCRTC_INTR_EN_0: el vblank */
        if (modo == 3 || modo == 4) {
            uint32_t l = here();
            if (modo == 3) {
                push(SCRATCH + 0x3D0);
                kcall("KeQuerySystemTime");
            } else {
                b1(0x0F); b1(0x31);                  /* rdtsc */
            }
            b1(0xB9); d4(300);                       /* mov ecx, 300 */
            uint32_t m = here();
            b1(0xC6); b1(0x05); d4(0xFD6813C9u); b1(0); /* mov byte [curva], 0 */
            b1(0x49);                                /* dec ecx */
            b1(0x75); b1((uint8_t)(m - (here() + 1))); /* jnz m */
            b1(0x83); b1(0x3D); d4(NISR); b1(30);    /* cmp dword [vblanks], 30 */
            b1(0x72); b1((uint8_t)(l - (here() + 1))); /* jb l */
        } else if (modo != 1) {
            b1(0xB9); d4(4000000);                   /* mov ecx, vueltas: lo que descomprime */
            uint32_t l = here();
            b1(0x49);                                /* dec ecx */
            b1(0x75); b1((uint8_t)(l - (here() + 1))); /* jnz l */
        } else {
            uint32_t l = here();
            b1(0x83); b1(0x3D); d4(NISR); b1(30);    /* cmp dword [vblanks], 30 */
            b1(0x72); b1((uint8_t)(l - (here() + 1))); /* jb l */
        }
        mov_mem_imm(FIN, 1);
        push(7);
        kcall("HalReturnToFirmware");
        boot(main_va);
        wr(NISR, 0), wr(FIN, 0);
        k.ns_per_instr = 1;
        k.carga_prueba = modo == 0;
        hw_set_pace(true);
        k.now_ns += 16683350u;
        hw_tick(&k); /* el freno cuenta desde aquí */
        if (modo == 1 || modo == 2) {
            static XDisc disc;
            CHECK(xdisc_open(&disc, iso));
            kio_set_media(&k, &disc, "build-test/hdd");
            uint32_t st = 0;
            CHECK(call("NtCreateEvent", SCRATCH + 0x20, 0, 0, 0, 0) == ST_SUCCESS);
            uint32_t ha = create("\\??\\D:\\default.xbe", 0x80000000u, 1, 0x40, &st);
            CHECK(st == ST_SUCCESS);
            CHECK(vm_alloc_at(&vm, 0x01000000u, 4096));
            kio_async_frenar(true);
            wr(SCRATCH + 0x3C0, 0), wr(SCRATCH + 0x3C4, 0);
            uint32_t rc[8] = {ha, rd(SCRATCH + 0x20), 0, 0, IOSB, 0x01000000u, 2048, SCRATCH + 0x3C0};
            CHECK(calln("NtReadFile", 8, rc) == 0x103u && kio_async_pending());
        }
        uint64_t v0 = hw_stats()->vblanks, g0 = k.now_ns;
        if (modo == 0) {
            k.now_ns += 50000000u; /* un vblank saltado antes: el juego va por delante */
        }
        uint64_t t0 = prof_now_ns(), dt = 0;
        RunState st = RUN_ACTIVE;
        while (st == RUN_ACTIVE && dt < 5000000000u) {
            k.video_visto = modo == 2;
            k.bajadas += modo == 5 ? 60000000u : 0; /* las de KfLowerIrql, sin esperar a darlas */
            st = runner_slice(&g_run, 100000);
            dt = prof_now_ns() - t0;
        }
        double ms = (double)dt / 1e6, juego = (double)(k.now_ns - g0) / 1e6;
        CHECK(st == RUN_SYSTEM_STOP && rd(FIN) == 1);
        if (modo == 0) {
            printf("3k cargando con el juego por delante: %.0f ms (%u vblanks)", ms, (unsigned)(hw_stats()->vblanks - v0));
            CHECK(ms < 4000); /* antes, nunca (holgado: con ASan) */
        } else if (modo == 2 || modo == 5) {
            printf(modo == 2 ? "  un video con el procesador ocupado: %.0f ms, %.0f del juego\n" : "  dando vueltas: %.0f ms, %.0f del juego\n", ms, juego);
            CHECK(ms > 100 ? juego > ms * 0.7 && juego < ms * 1.1 + 5 : true); /* antes, 8 ms */
        } else if (modo == 3 || modo == 4) {
            printf(modo == 4 ? "  y si la lee con rdtsc: %.0f ms, %.0f del juego (%u veces)\n" :
                   "  un logo que pide la hora sin parar: %.0f ms, %.0f del juego (%u veces)\n", ms, juego, k.horas);
            CHECK(ms > 300 && ms < 1500 && juego > ms * 0.6 && juego < ms * 1.1 + 5); /* antes, 10 veces más */
        } else {
            printf("; 30 vblanks leyendo de la SD: %.0f ms, %.0f del juego\n", ms, juego);
            CHECK(kio_async_pending());
            CHECK(ms > 400 && ms < 700); /* 30 vblanks: 500 ms */
            CHECK(juego > ms * 0.9 && juego < ms * 1.1 + 5);
        }
        if (modo == 1 || modo == 2) {
            kio_async_frenar(false);
            for (int w = 0; w < 2000 && kio_async_pending(); w++) {
                kio_async_wait(&k, 5000000u);
            }
            CHECK(!kio_async_pending());
            CHECK(rd(IOSB) == ST_SUCCESS && rd(IOSB + 4) == 2048);
        }
        hw_set_pace(false);
        k.carga_prueba = false;
    }
}

/* v0.20.37: lanzar y atrapar (tests/excepciones_prueba.s) */
#include "excepciones_prueba.h"
static void excepciones_tests(void)
{
    const uint32_t T = SCRATCH + 0x600, TXT = SCRATCH + 0x6A0;
    static const char txt[] = "Can't find file";
    for (int modo = 0; modo < 2; modo++) { /* bloques (y JIT en ARM64), y de a una */
        g_pc = 0;
        uint32_t main_va = here();
        b1(0xBE); d4(T); /* mov esi, tabla */
        for (size_t i = 0; i < sizeof(k_exc_prueba); i++) {
            b1(k_exc_prueba[i]);
        }
        boot(main_va);
        g_run.cpu.use_blocks = modo == 0;
        g_run.cpu.jit_hot = modo == 0 ? 1 : 0;
        for (uint32_t i = 0; i < 0x90; i += 4) {
            wr(T + i, 0);
        }
        vm_write(&vm, TXT, txt, sizeof(txt));
        wr(T + 0x90, TXT);
        for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
            const KExport *e = kernel_export(o);
            if (e && (!strcmp(e->name, "RtlRaiseException") || !strcmp(e->name, "RtlUnwind"))) {
                wr(T + (e->name[3] == 'U' ? 4 : 0), kernel_resolve(&k, o));
                CHECK(k.impl[o] != NULL);
            }
        }
        RunState st = runner_slice(&g_run, 100000);
        CHECK(st == RUN_CPU_STOP && strstr(g_run.end, "nadie") && strstr(g_run.end, "E06D7363 (C++) Can't find file"));
        CHECK(rd(T + 0x10) == 0);                             /* ninguna volvió por donde no era */
        CHECK(rd(T + 0x14) == 4 && rd(T + 0x18) == 3);        /* los de en medio: avisados al deshacer (2 + 2); preguntados (2 + 1) */
        CHECK(rd(T + 0x1C) == 0);                             /* al que atrapa no se le avisa */
        CHECK(rd(T + 0x20) == 0x1234 && rd(T + 0x24) == rd(T + 8)); /* lo que devuelve RtlUnwind; su registro es el primero */
        CHECK(rd(T + 0x28) == 0 && rd(T + 0x2C) == 0x777);    /* siguió donde estaba, con lo que cambió el manejador */
        CHECK(rd(T + 0x30) == 0x5AFE0000u);
        CHECK(rd(T + 0x34) == 0x4321 && rd(T + 0x38) == 0);
        CHECK(rd(T + 0x3C) == 0);                             /* la pila, como al principio */
        CHECK(rd(T + 0x94) == 1 && rd(T + 0x98) == 1);        /* un error dentro de otro: se avisa solo hasta el que lo lanzó */
        CHECK(k.excepciones == 7);
    }
    printf("3i excepciones: lanzar, atrapar, deshacer y seguir\n");
}

/* v0.20.56: la lista completa del kernel: lo que no se había pedido nunca. */
/* v0.20.56: la memoria en pedazos (Max Payne, al rehacer la pantalla: 2.4 MB seguidos que
 * no salían), las pilas de los hilos que terminan, y la de los archivos cerrados. */
static void memoria_tests(void)
{
    const uint32_t P = SCRATCH + 0x700, R = 0x20000u;
    g_pc = 0;
    uint32_t hilo = here(); /* void hilo(ctx): PsTerminateSystemThread(0) */
    b1(0xFF); b1(0x05); d4(P + 0x20);
    push(0);
    kcall("PsTerminateSystemThread");
    uint32_t main_va = here(); /* P+0x24 hilos, uno tras otro, esperando a cada uno */
    push(0); push(0); push(0); push(0); push(hilo); push(0); push(0); push(0x10000); push(0); push(P + 0x28);
    kcall("PsCreateSystemThreadEx");
    b1(0x09); b1(0x05); d4(P + 0x2C);                        /* or [P+2Ch], eax: algún error */
    push(0); push(0); b1(0xFF); b1(0x35); d4(P + 0x28);
    kcall("NtWaitForSingleObject");
    b1(0xFF); b1(0x35); d4(P + 0x28);
    kcall("NtClose");
    b1(0xFF); b1(0x0D); d4(P + 0x24);
    b1(0x0F); b1(0x85); d4(main_va - (here() + 4));
    push(7);
    kcall("HalReturnToFirmware");
    uint32_t suma = here(); /* una función en una página que se va a mover: eax = [esp+4] + 77 */
    b1(0x8B); b1(0x44); b1(0x24); b1(0x04);
    b1(0x83); b1(0xC0); b1(77);
    b1(0xC2); b1(0x04); b1(0x00);
    uint32_t main2 = here(); /* llamar a esa función y pedir otro bloque, hasta que no haya */
    push(5); b1(0xFF); b1(0x15); d4(P + 0x30);
    b1(0x01); b1(0x05); d4(P + 0x34);                        /* add [P+34h], eax */
    push(0x404); push(0x4000); push(0x7FFFFFF); push(0); push(0x258000);
    kcall("MmAllocateContiguousMemoryEx");
    b1(0xFF); b1(0x05); d4(P + 0x38);                        /* inc [P+38h] */
    b1(0x85); b1(0xC0);
    b1(0x0F); b1(0x85); d4(main2 - (here() + 4));
    push(5); b1(0xFF); b1(0x15); d4(P + 0x30);
    b1(0x01); b1(0x05); d4(P + 0x34);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    { /* 300 hilos: caben 64 a la vez */
        for (uint32_t i = 0; i < 0x40; i += 4) {
            wr(P + i, 0);
        }
        wr(P + 0x24, 300);
        const uint32_t antes = vm_free_pages(&vm);
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 20000 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 20000);
        }
        CHECK(st == RUN_SYSTEM_STOP && rd(P + 0x20) == 300 && rd(P + 0x2C) == 0);
        printf("3b 300 hilos: corrieron %u, error %X; páginas libres %u -> %u, pilas devueltas %u\n", rd(P + 0x20), rd(P + 0x2C), antes,
               vm_free_pages(&vm), k.enterrados);
        CHECK(vm_free_pages(&vm) + 64 >= antes && k.enterrados >= 299);
    }
    { /* 2000 archivos abiertos y cerrados */
        uint32_t st, usado = 0;
        for (int i = 0; i < 2000; i++) {
            uint32_t h = create("\\Device\\Harddisk0\\Partition1\\muchos.bin", 0x40110080u | 0x80000000u, 5, 0x60, &st);
            CHECK(h && call("NtClose", h, 0, 0, 0, 0) == ST_SUCCESS);
            if (i == 400) {
                usado = k.pool_used;
            }
        }
        CHECK(k.pool_used == usado);
    }
    { /* todo lleno, y después libre uno sí y uno no: ningún pedazo de 2.4 MB */
        static uint32_t va[600];
        unsigned n = 0;
        boot(main2);
        for (uint32_t i = 0; i < 0x40; i += 4) {
            wr(P + i, 0);
        }
        while (n < 600 && vm_free_pages(&vm) > R / VM_PAGE + 40) {
            wr(P, 0), wr(P + 4, R);
            if (call("NtAllocateVirtualMemory", P, 0, P + 4, 0x3000, 4) != ST_SUCCESS) {
                break;
            }
            const uint32_t b = rd(P);
            va[n] = b;
            if (SCRATCH - va[n] < R || CODE - va[n] < R) { /* ahí van los parámetros y el programa */
                continue;
            }
            for (uint32_t o = 0; o < R; o += 4) {
                wr(va[n] + o, (va[n] + o) * 2654435761u);
            }
            n++;
        }
        const uint32_t libres = vm_free_pages(&vm);
        wr(P, 0), wr(P + 4, 0x400000); /* más de lo que hay: nada queda a medias */
        const unsigned reg = k.nregions;
        CHECK(call("NtAllocateVirtualMemory", P, 0, P + 4, 0x3000, 4) == 0xC0000017u && vm_free_pages(&vm) == libres && k.nregions == reg);
        for (unsigned i = 0; i < n; i += 2) {
            wr(P, va[i]), wr(P + 4, 0);
            CHECK(call("NtFreeVirtualMemory", P, P + 4, 0x8000, 0, 0) == ST_SUCCESS);
        }
        CHECK(vm_alloc_phys(&vm, 0x258000, 0, 0x7FFFFFF, 0x4000) == VM_NO_PHYS); /* seguidas no hay */
        /* una función del juego en una página que se va a mover, ya traducida */
        uint32_t F = 0; /* en la RAM baja: es la primera que se corre */
        for (unsigned i = 1; i < n; i += 2) {
            const uint32_t a = vm_phys(&vm, va[i]);
            F = a >= 0x100000 && a < 0x200000 ? va[i] : F;
        }
        CHECK(F != 0);
        for (uint32_t i = 0; i < 10; i++) {
            const uint8_t b = g_code[suma - CODE + i];
            vm_write(&vm, F + 0x100 + i, &b, 1);
        }
        /* fijadas: esas no */
        const uint32_t L = va[n / 2 | 1], pl = vm_phys(&vm, L);
        call("MmLockUnlockBufferPages", L, 0x3000, 0, 0, 0);
        const uint32_t G = va[(n / 3) | 1] + 0x5000, pg = (uint32_t)call("MmGetPhysicalAddress", G, 0, 0, 0, 0);
        unsigned dados = 0;
        const uint32_t hay = vm_free_pages(&vm), pf = vm_phys(&vm, F);
        wr(P + 0x30, F + 0x100);
        RunState st = RUN_ACTIVE;
        for (int i = 0; i < 20000 && st == RUN_ACTIVE; i++) {
            st = runner_slice(&g_run, 20000);
        }
        printf("3c una función en %08X, página %X -> %X, llamada %u veces: suma %u, fin: %s\n", F, pf, vm_phys(&vm, F), rd(P + 0x38) + 1,
               rd(P + 0x34), g_run.end);
        CHECK(st == RUN_SYSTEM_STOP && rd(P + 0x34) == (rd(P + 0x38) + 1) * 82 && vm_phys(&vm, F) != pf);
        for (unsigned i = 0; i < k.ncontig; i++) {
            const uint32_t b = k.contig[i].va;
            if (k.contig[i].size != 0x258000) {
                continue;
            }
            CHECK((b & 0x3FFF) == 0 && b >= 0x80000000u && (b & 0x7FFFFFFFu) + 0x258000 <= VM_RAM_SIZE);
            CHECK(rd(b) == 0 && rd(b + 0x257FFC) == 0);
            for (uint32_t o = 0; o < 0x258000; o += 0x1000) {
                wr(b + o, 0xDEADBEEFu);
            }
            dados++;
        }
        CHECK(dados + 1 == rd(P + 0x38));
        unsigned mal = 0, planas = 0;
        for (unsigned i = 1; i < n; i += 2) {
            for (uint32_t o = 0; o < R; o += 4) {
                if (va[i] == F && o >= 0x100 && o < 0x10C) {
                    continue;
                }
                const uint32_t debe = (va[i] + o) * 2654435761u;
                if (rd(va[i] + o) != debe && mal < 8) {
                    printf("mal en %08X: %08X, debía %08X\n", va[i] + o, rd(va[i] + o), debe);
                }
                mal += rd(va[i] + o) != debe;
                if (vm.flat && !(vm.fslow[(va[i] + o) >> 12] & VM_FS_RD)) { /* y por la memoria plana, igual */
                    uint32_t x;
                    memcpy(&x, vm.flat + va[i] + o, 4);
                    mal += x != debe;
                    planas++;
                }
            }
        }
        char t[512];
        kmm_diag(&k, t, sizeof(t));
        printf("3c %u reservas, %u KB libres en pedazos: %u bloques de 2.4 MB; mal %u (planas %u) · %s\n", n, hay * 4, dados, mal, planas, t);
        CHECK(!mal && dados >= hay / 0x258 - 3 && k.contig_juntos >= dados - 1 && vm.movidas > 0);
        CHECK(vm_phys(&vm, L) == pl && vm_phys(&vm, G & ~0xFFFu) == (pg & ~0xFFFu));
        CHECK(!memcmp(vm_host(&vm, F + 0x100), g_code + (suma - CODE), 10));
        call("MmLockUnlockBufferPages", L, 0x3000, 1, 0, 0);
        CHECK((vm.fija[pl / VM_PAGE] & 127) == 0);
        for (unsigned i = k.ncontig; i--;) {
            if (k.contig[i].size == 0x258000) {
                call("MmFreeContiguousMemory", k.contig[i].va, 0, 0, 0, 0);
            }
        }
        for (unsigned i = 1; i < n; i += 2) {
            wr(P, va[i]), wr(P + 4, 0);
            const uint32_t e = (uint32_t)call("NtFreeVirtualMemory", P, P + 4, 0x8000, 0, 0);
            if (e != ST_SUCCESS) {
                printf("no se libró %08X (%u): %X\n", va[i], i, e);
                CHECK(0);
                break;
            }
        }
        CHECK(vm_free_pages(&vm) > hay);
        /* v0.20.57: lo que la gráfica copie tarde a un bloque ya soltado no entra */
        const uint32_t b = (uint32_t)call("MmAllocateContiguousMemoryEx", 0x12C000, 0, 0x7FFFFFF, 0x4000, 0x404), pa = b & 0x7FFFFFFFu;
        uint32_t turno = gpu_ram_turno();
        CHECK(b && gpu_ram_entra(pa, 0x12C000, turno));
        gpu_ram_sale();
        call("MmFreeContiguousMemory", b, 0, 0, 0, 0);
        CHECK(!gpu_ram_entra(pa, 0x12C000, turno) && !gpu_ram_entra(pa + 0x12B000, 4, turno));
        turno = gpu_ram_turno(); /* lo que termine después de soltarlo, sí */
        CHECK(gpu_ram_entra(pa, 0x12C000, turno));
        gpu_ram_sale();
    }
}

static void cobertura_tests(void)
{
    { /* lo que queda sin hacer: que no crezca sin querer */
        unsigned hay = 0, faltan = 0;
        for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
            const KExport *e = kernel_export(o);
            if (e && e->kind != KX_DATA) {
                hay++;
                faltan += !k.impl[o] && o != 49 && o != 95 && o != 96 && o != 360; /* esas, runner.c */
            }
        }
        printf("3a funciones del kernel: %u, sin hacer %u\n", hay, faltan);
        CHECK(hay == 337 && faltan <= 42);
    }
    { /* colas de un controlador */
        const uint32_t Q = SCRATCH + 0x700, E = SCRATCH + 0x720;
        for (uint32_t i = 0; i < 0x100; i += 4) {
            wr(Q + i, 0);
        }
        call("KeInitializeDeviceQueue", Q, 0, 0, 0, 0);
        CHECK(rd(Q) == (20u | 0xCu << 16) && rd(Q + 4) == Q + 4 && rd(Q + 8) == Q + 4);
        CHECK(call("KeInsertDeviceQueue", Q, E, 0, 0, 0) == 0); /* estaba libre: no se encola */
        CHECK(call("KeInsertByKeyDeviceQueue", Q, E + 0x10, 30, 0, 0) == 1);
        CHECK(call("KeInsertByKeyDeviceQueue", Q, E + 0x20, 10, 0, 0) == 1);
        CHECK(call("KeInsertByKeyDeviceQueue", Q, E + 0x30, 20, 0, 0) == 1);
        CHECK(call("KeInsertDeviceQueue", Q, E + 0x40, 0, 0, 0) == 1); /* al final */
        CHECK(rd(Q + 4) == E + 0x20 && rd(E + 0x20) == E + 0x30 && rd(E + 0x30) == E + 0x10 && rd(E + 0x10) == E + 0x40 && rd(E + 0x40) == Q + 4);
        CHECK(call("KeRemoveByKeyDeviceQueue", Q, 15, 0, 0, 0) == E + 0x30);
        CHECK(call("KeRemoveEntryDeviceQueue", Q, E + 0x10, 0, 0, 0) == 1 && call("KeRemoveEntryDeviceQueue", Q, E + 0x10, 0, 0, 0) == 0);
        CHECK(call("KeRemoveDeviceQueue", Q, 0, 0, 0, 0) == E + 0x20 && call("KeRemoveDeviceQueue", Q, 0, 0, 0, 0) == E + 0x40);
        CHECK(call("KeRemoveDeviceQueue", Q, 0, 0, 0, 0) == 0 && call("KeInsertDeviceQueue", Q, E, 0, 0, 0) == 0); /* libre otra vez */
    }
    {
        const uint32_t M = SCRATCH + 0x700;
        wr(M, 0x80000001u), wr(M + 4, 0x120089), wr(M + 8, 0x120116), wr(M + 12, 0x1200A0), wr(M + 16, 0x1F01FF);
        call("RtlMapGenericMask", M, M + 4, 0, 0, 0);
        CHECK(rd(M) == 0x120089u);
        wr(M, 0x0C);
        CHECK(call("PsQueryStatistics", M, 0, 0, 0, 0) == 0 && rd(M + 4) >= 1);
    }
    { /* páginas sueltas a un archivo */
        uint32_t st, h = create("\\Device\\Harddisk0\\Partition1\\junta.bin", 0x40110080u | 0x80000000u, 5, 0x60, &st);
        CHECK(h != 0);
        const uint32_t P = 0x00FA0000u, L = SCRATCH + 0x700, OFF = SCRATCH + 0x720;
        if (h) {
            CHECK(vm_alloc_at(&vm, P, 0x4000));
            for (uint32_t i = 0; i < 0x4000; i += 4) {
                wr(P + i, i * 2654435761u);
            }
            wr(L, P + 0x2000), wr(L + 4, P + 0x1000);
            wr(OFF, 0), wr(OFF + 4, 0);
            uint32_t a[8] = {h, 0, 0, 0, IOSB, L, 0x1800, OFF};
            CHECK(calln("NtWriteFileGather", 8, a) == ST_SUCCESS && rd(IOSB + 4) == 0x1800);
            uint32_t b[8] = {h, 0, 0, 0, IOSB, P + 0x3000, 0x1000, OFF};
            wr(OFF, 0x800);
            CHECK(calln("NtReadFile", 8, b) == ST_SUCCESS);
            for (int w = 0; w < 2000 && kio_async_pending(); w++) { /* de la SD: la lee otro hilo */
                kio_async_wait(&k, 5000000u);
            }
            unsigned mal = 0;
            for (uint32_t i = 0; i < 0x1000; i += 4) {
                mal += rd(P + 0x3000 + i) != rd(i < 0x800 ? P + 0x2800 + i : P + 0x1000 + i - 0x800);
            }
            CHECK(!mal);
            call("NtClose", h, 0, 0, 0, 0);
        }
    }
    for (int modo = 0; modo < 2; modo++) { /* un hilo con PsCreateSystemThread, un APC por su objeto, y una excepción con un código */
        const uint32_t N = SCRATCH + 0x740, APC = SCRATCH + 0x780, IV = SCRATCH + 0x7C0;
        g_pc = 0;
        uint32_t apc = here();                 /* (contexto, a1, a2) */
        b1(0x8B); b1(0x44); b1(0x24); b1(0x04);
        store_eax(N);
        b1(0x8B); b1(0x44); b1(0x24); b1(0x08);
        store_eax(N + 4);
        b1(0x8B); b1(0x44); b1(0x24); b1(0x0C);
        store_eax(N + 8);
        b1(0xC2); b1(0x0C); b1(0x00);
        uint32_t hilo = here();                /* (contexto) */
        b1(0x8B); b1(0x44); b1(0x24); b1(0x04);
        store_eax(N + 0x0C);
        push(0);
        kcall("PsTerminateSystemThread");
        uint32_t main_va = here();
        push(0); push(0x5678); push(hilo); push(N + 0x14); push(N + 0x10);
        kcall("PsCreateSystemThread");
        store_eax(N + 0x18);
        push(0x1234); push(1); push(apc); push(0); push(0);
        kcall("KeGetCurrentThread");
        b1(0x50);                              /* push eax */
        push(APC);
        kcall("KeInitializeApc");
        push(0); push(22); push(11); push(APC);
        kcall("KeInsertQueueApc");
        store_eax(N + 0x1C);
        push(IV); push(1); push(1);
        kcall("KeDelayExecutionThread");
        store_eax(N + 0x20);
        push(IV); push(0); push(0);
        kcall("KeDelayExecutionThread");
        push(0xC0000022u);
        kcall("RtlRaiseStatus");
        b1(0xF4);
        boot(main_va);
        g_run.cpu.use_blocks = modo == 0;
        g_run.cpu.jit_hot = modo == 0 ? 1 : 0;
        for (uint32_t i = 0; i < 0x60; i += 4) {
            wr(N + i, 0);
        }
        wr(IV, 0u - 200000), wr(IV + 4, 0xFFFFFFFFu);
        RunState st = runner_slice(&g_run, 50000000);
        CHECK(rd(N) == 0x1234 && rd(N + 4) == 11 && rd(N + 8) == 22 && rd(N + 0x1C) == 1 && rd(N + 0x20) == 0xC0); /* STATUS_USER_APC */
        CHECK(rd(N + 0x0C) == 0x5678 && rd(N + 0x18) == ST_SUCCESS);
        CHECK(st == RUN_CPU_STOP && strstr(g_run.end, "C0000022"));
    }
}

/* v0.20.38: un triángulo por software en una superficie de 16 bits, con vértices
 * ya en pantalla y rhw = 0 (v0.20.37): con el color apagado, o sin superficie de
 * color (dirección 0), solo cambia la profundidad. */
static uint32_t dma_cero(uint32_t h) { (void)h; return 0; }
static void sombras_tests(void)
{
    static const uint32_t prog[] = {0, 0x0020001B, 0x0836106C, 0x2F100FF8, 0, 0x0420061B, 0x083613FC, 0x5011F818,
                                    0, 0x0240081B, 0x1436186C, 0x2F20F824, 0, 0x0060201B, 0x2436106C, 0x3070F801};
    static const float v[3][4] = {{0, 0, 100, 0}, {300, 0, 100, 0}, {0, 300, 100, 0}};
    const uint32_t C = 0x02000000, Z = 0x02100000;
    static uint8_t antes[0x20000];
    sw_init(vm.ram, VM_RAM_SIZE, dma_cero);
    for (int q = 0; q < 4; q++) { /* 0: todo; 1: color apagado; 2: en la dirección 0; 3: solo el rojo */
        const uint32_t color = q == 2 ? 0 : C;
        memset(vm.ram + C, 0x5A, sizeof(antes));
        memset(vm.ram + Z, 0xFF, 0x20000);
        memcpy(antes, vm.ram + color, sizeof(antes));
        sw_method(0x0194, 1), sw_method(0x0198, 1);
        sw_method(0x0200, 128u << 16), sw_method(0x0204, 128u << 16), sw_method(0x0208, 0x2113), sw_method(0x020C, 0x02000200);
        sw_method(0x0210, color), sw_method(0x0214, Z);
        sw_method(0x0304, 0), sw_method(0x0300, 0), sw_method(0x030C, 1), sw_method(0x0354, 0x203), sw_method(0x035C, 1), sw_method(0x0308, 0);
        sw_method(0x0358, q == 1 ? 0 : q == 3 ? 0x00010000 : 0x01010101);
        sw_method(0x1E94, 6), sw_method(0x1E9C, 0), sw_method(0x1EA0, 0), sw_method(0x1EA4, 0);
        for (int i = 0; i < 16; i++) {
            sw_method(0x0B00 + (uint32_t)(i & 31) * 4, prog[i]);
        }
        for (int i = 0; i < 8; i++) {
            sw_method(0x0B80 + (uint32_t)i * 4, i < 4 ? 0x3F800000u : 0);
        }
        sw_method(0x1E60, 1), sw_method(0x0260, 0x14300000), sw_method(0x0AC0, 0x04200000); /* el color del vértice */
        sw_method(0x0AA0, 0xC0), sw_method(0x1E40, 0xC0), sw_method(0x0288, 0x0C), sw_method(0x028C, 0x1C00), sw_method(0x1E70, 0);
        sw_method(0x194C, 0xFFFFFFFF);
        sw_method(0x17FC, 5);
        for (int i = 0; i < 3; i++) {
            for (int k = 0; k < 4; k++) {
                uint32_t w;
                memcpy(&w, &v[i][k], 4);
                sw_method(0x1518 + (uint32_t)k * 4, w);
            }
        }
        sw_method(0x17FC, 0);
        uint16_t z, c;
        memcpy(&z, vm.ram + Z + 0x200 * 9 + 40, 2);
        memcpy(&c, vm.ram + color + 0x200 * 9 + 40, 2);
        CHECK(z == 100);
        if (q == 1 || q == 2) {
            CHECK(!memcmp(antes, vm.ram + color, sizeof(antes)));
        } else {
            CHECK(c == (q ? 0xFA5A : 0xFFFF));
        }
    }
    printf("5 dibujar solo la profundidad: el color no se toca\n");
}

static void hw_tests(void)
{
    const uint32_t EV = SCRATCH + 0x600, DPC = SCRATCH + 0x620, KI = SCRATCH + 0x640;
    g_pc = 0;
    uint32_t isr = here();
    mov_mem_imm(0xFD600100u, 1);                 /* PCRTC_INTR_0: atendido */
    b1(0xFF); b1(0x05); d4(SCRATCH + 0x500);     /* inc dword [contador] */
    push(0); push(0); push(DPC);
    kcall("KeInsertQueueDpc");
    b1(0xB8); d4(1);
    b1(0xC2); b1(0x08); b1(0x00);                /* ret 8 */
    /* el ISR del USB (más IRQL que el del GPU): borra el SOF y cuenta */
    const uint32_t KI2 = SCRATCH + 0x680;
    uint32_t usb_isr = here();
    mov_mem_imm(0xFED0000Cu, 4);                 /* HcInterruptStatus: SF atendido */
    b1(0xFF); b1(0x05); d4(SCRATCH + 0x520);     /* inc dword [contador USB] */
    b1(0xB8); d4(1);
    b1(0xC2); b1(0x08); b1(0x00);
    uint32_t dpc = here();
    push(0); push(0); push(EV);
    kcall("KeSetEvent");
    b1(0xC2); b1(0x10); b1(0x00);
    uint32_t sync = here();
    b1(0x8B); b1(0x44); b1(0x24); b1(0x04); b1(0x40); b1(0xC2); b1(0x04); b1(0x00);
    uint32_t main_va = here();
    push(0); push(1); push(EV);
    kcall("KeInitializeEvent");
    push(0); push(dpc); push(DPC);
    kcall("KeInitializeDpc");
    push(0); push(0); push(23); push(0x33); push(0x77); push(isr); push(KI);
    kcall("KeInitializeInterrupt");
    push(KI);
    kcall("KeConnectInterrupt");
    store_eax(SCRATCH + 0x504);
    /* el USB interrumpe cada 1 ms (SOF), con más IRQL: el GPU debe atenderse
     * igual (antes, tras un ISR se usaba su IRQL y el del GPU no corría) */
    push(0); push(0); push(26); push(0x31); push(0); push(usb_isr); push(KI2);
    kcall("KeInitializeInterrupt");
    push(KI2);
    kcall("KeConnectInterrupt");
    mov_mem_imm(0xFED00010u, 0x80000004u);       /* HcInterruptEnable: MIE | SF */
    mov_mem_imm(0xFED00004u, 0x80u);             /* HcControl: operacional */
    mov_mem_imm(0xFD000140u, 1);                 /* PMC_INTR_EN_0 */
    mov_mem_imm(0xFD600140u, 1);                 /* PCRTC_INTR_EN_0: el vblank */
    push(0); push(0); push(0); push(0); push(EV);
    kcall("KeWaitForSingleObject");
    store_eax(SCRATCH + 0x508);
    push(41); push(sync); push(KI);
    kcall("KeSynchronizeExecution");
    store_eax(SCRATCH + 0x50C);
    /* a DISPATCH_LEVEL, esperar en un bucle a que el ISR cuente otro vblank
     * (como D3D esperando al GPU): el ISR debe correr igual */
    kcall("KeRaiseIrqlToDpcLevel");
    b1(0xA1); d4(SCRATCH + 0x500);               /* mov eax, [contador] */
    b1(0x40);                                    /* inc eax */
    store_eax(SCRATCH + 0x518);
    b1(0xA1); d4(SCRATCH + 0x500);               /* bucle: mov eax, [contador] */
    b1(0x3B); b1(0x05); d4(SCRATCH + 0x518);     /* cmp eax, [meta] */
    b1(0x72); b1(0xF3);                          /* jb bucle */
    b1(0xB9); d4(0);                             /* mov ecx, 0 */
    kcall("KfLowerIrql");
    mov_mem_imm(0xFED00014u, 0x80000004u);       /* HcInterruptDisable */
    mov_mem_imm(0xFED00004u, 0);                 /* HcControl: reset */
    b1(0xA1); d4(0xFD000000u);                   /* mov eax, [PMC_BOOT_0] */
    store_eax(SCRATCH + 0x510);
    b1(0xBA); d4(0x8008);                        /* mov edx, 0x8008 */
    b1(0xED);                                    /* in eax, dx: el reloj ACPI */
    store_eax(SCRATCH + 0x514);
    push(7);
    kcall("HalReturnToFirmware");
    boot(main_va);
    bool ocupado = hw_pfifo_on(); /* v0.22.10: todo con el push buffer "ocupado" en su hilo */
    if (ocupado) {
        uint32_t put = 0;
        hw_pfifo_hold(true);
        hw_mmio(&k, 0xFD003240u, 4, true, &put);
        put = 4;
        hw_mmio(&k, 0xFD800040u, 4, true, &put);
        CHECK(hw_pfifo_busy());
        k.skip_busy_ns = k.skip_busy_total = 0;
    }
    CHECK(runner_slice(&g_run, 100000000) == RUN_SYSTEM_STOP);
    if (ocupado) {
        CHECK(k.skip_busy_total > 0); /* esperando una variable del juego: no se espera al dibujo */
        uint64_t s0 = k.skip_busy_total, n0 = k.now_ns;
        kps_idle_skip(&k, false); /* esperando a la GPU: sí, con el tiempo de verdad */
        CHECK(k.skip_busy_total == s0 && k.now_ns > n0);
        for (int i = 0; i < 200; i++) {
            kps_idle_skip(&k, true);
            hw_tick(&k);
        }
        CHECK(k.skip_busy_ns >= 36000000u && k.skip_busy_ns < 56000000u); /* el tope por cuadro */
        printf("  espera del vblank con el push buffer ocupado: saltó %.1f ms\n", s0 / 1e6);
        hw_pfifo_hold(false);
    }
    CHECK(rd(SCRATCH + 0x504) == 1);
    CHECK(rd(SCRATCH + 0x508) == 0);
    CHECK(rd(SCRATCH + 0x500) >= 1 && k.isrs_run >= 1 && k.dpcs_run >= 1);
    CHECK(rd(SCRATCH + 0x50C) == 42);
    CHECK(rd(SCRATCH + 0x520) >= 5); /* el USB también se atendió */
    CHECK(g_run.idle_skips >= 1 && k.idle_ns_skipped > 0); /* el bucle de espera saltó el tiempo */
    CHECK(rd(SCRATCH + 0x510) == 0x02A000A1u);
    CHECK(rd(SCRATCH + 0x514) > 50000);           /* > 15 ms a 3,375 MHz */
    CHECK(k.now_ns >= 16000000u);
    printf("3e hardware: %u ISR, %u DPC, %.1f ms virtuales, fin: %s\n", k.isrs_run, k.dpcs_run, k.now_ns / 1e6,
           g_run.end);

    { /* v0.22.13: con el juego por delante, cada vblank espera al tiempo de verdad; atrasado, no */
        uint64_t n0 = k.now_ns, t0 = prof_now_ns(), p0 = hw_paced_ns();
        hw_set_pace(true);
        for (int i = 0; i < 30; i++) {
            k.now_ns += 16683350u;
            hw_tick(&k);
        }
        uint64_t real = prof_now_ns() - t0;
        CHECK(real > 440000000u && real < 700000000u && hw_paced_ns() > p0);
        struct timespec ts = {0, 400000000};
        nanosleep(&ts, NULL); /* v0.22.15: un tirón de 400 ms: recupera 150 y sigue al ritmo */
        t0 = prof_now_ns();
        for (int i = 0; i < 18; i++) { /* 300 ms del juego */
            k.now_ns += 16683350u;
            hw_tick(&k);
        }
        uint64_t rec = prof_now_ns() - t0;
        CHECK(rec > 120000000u && rec < 260000000u);
        { /* v0.22.15: las órdenes al procesador de voces, en orden aunque queden en la cola */
            unsigned bad = 0;
            for (uint32_t n = 0; n < 20000; n++) {
                uint32_t v = n % 200, got = 0;
                hw_mmio(&k, 0xFE8202F8u, 4, true, &v); /* SET_CURRENT_VOICE */
                if (n % 7 == 0) {
                    hw_mmio(&k, 0xFE801110u, 4, false, &got); /* FECV */
                    bad += (got & 0xFFFFu) != v;
                }
                if (n % 64 == 0) {
                    k.now_ns += 700000;
                    apu_tick(&k);
                }
            }
            CHECK(bad == 0);
        }
        hw_set_pace(false);
        printf("  ritmo: 30 vblanks en %.0f ms de verdad\n", real / 1e6);
        k.now_ns = n0 + 48 * 16683350u + 313 * 700000u;
    }

    /* AC97: el códec listo, el SigmaTel, y un descriptor de 480 muestras que se consume en 10 ms */
    uint32_t v = 0;
    CHECK(hw_mmio(&k, 0xFEC00130u, 4, false, &v) && (v & 0x100));
    CHECK(hw_mmio(&k, 0xFEC0007Cu, 2, false, &v) && v == 0x8384);
    uint32_t bd = vm_phys(&vm, SCRATCH + 0x700);
    wr(SCRATCH + 0x700, 0x00100000u);
    wr(SCRATCH + 0x704, 0x80000000u | 480);      /* IOC, 480 muestras de 16 bits */
    v = bd;
    hw_mmio(&k, 0xFEC00110u, 4, true, &v);       /* PO BDBAR */
    v = 0;
    hw_mmio(&k, 0xFEC00115u, 1, true, &v);       /* LVI 0 */
    v = 0x11;
    hw_mmio(&k, 0xFEC0011Bu, 1, true, &v);       /* CR: RPBM | IOCE */
    k.now_ns += 10000000u;
    hw_tick(&k);
    CHECK(hw_mmio(&k, 0xFEC00116u, 2, false, &v) && (v & 0x08) && (v & 0x01)); /* BCIS y DCH */
    CHECK(hw_irq_lines(&k) & (1u << HW_IRQ_ACI));

    /* APU: la cola del VP libre, la memoria del programa del GP (24 bits) y el
     * contador de muestras a 48 kHz */
    CHECK(hw_mmio(&k, 0xFE820010u, 4, false, &v) && v == 0x80);
    v = 0xAB123456u;
    hw_mmio(&k, 0xFE830000u + 0xA000u + 4 * 7, 4, true, &v);
    CHECK(hw_mmio(&k, 0xFE830000u + 0xA000u + 4 * 7, 4, false, &v) && v == 0x123456);
    uint32_t c0 = 0, c1 = 0;
    hw_mmio(&k, 0xFE80200Cu, 4, false, &c0);
    k.now_ns += 1000000u;
    hw_tick(&k);
    hw_mmio(&k, 0xFE80200Cu, 4, false, &c1);
    CHECK(c1 - c0 == 48);

    /* USB: el control del jugador 1 (su hub) conectado en el puerto raíz 3;
     * operativo, cada milisegundo virtual es un cuadro (SF) */
    CHECK(hw_mmio(&k, 0xFED00000u, 4, false, &v) && v == 0x10);
    CHECK(hw_mmio(&k, 0xFED00054u + 8, 4, false, &v) && (v & 1));
    v = 2u << 6; /* HCFS operativo */
    hw_mmio(&k, 0xFED00004u, 4, true, &v);
    k.now_ns += 3000000u;
    hw_tick(&k);
    CHECK(hw_mmio(&k, 0xFED0000Cu, 4, false, &v) && (v & 4));
    CHECK(hw_mmio(&k, 0xFED0003Cu, 4, false, &v) && v >= 2);

    /* GPU: un push buffer que borra un rectángulo de la superficie de color
     * (CLEAR_SURFACE por software) y la pantalla que se ve */
    {
        const uint32_t NV = 0xFD000000u, PB = 0x00F00000u, SURF = 0x01000000u;
        const uint32_t H_KELVIN = 0xBEEF0001u, H_COLOR = 0xBEEF0002u;
        v = 0x100; /* RAMHT en 0x10000 de PRAMIN, 4 KB */
        hw_mmio(&k, NV + 0x2210u, 4, true, &v);
        uint32_t handles[2] = {H_KELVIN, H_COLOR}, insts[2] = {0x2000, 0x2100};
        for (int i = 0; i < 2; i++) {
            uint32_t hash = 0;
            for (uint32_t h = handles[i]; h; h >>= 11) {
                hash ^= h & 0x7FF;
            }
            uint32_t e = 0x10000 + 8 * (hash & 511);
            v = handles[i];
            hw_mmio(&k, NV + 0x700000u + e, 4, true, &v);
            v = 0x80000000u | (insts[i] >> 4);
            hw_mmio(&k, NV + 0x700000u + e + 4, 4, true, &v);
        }
        v = 0x97;
        hw_mmio(&k, NV + 0x700000u + 0x2000, 4, true, &v);
        v = 0x3D;
        hw_mmio(&k, NV + 0x700000u + 0x2100, 4, true, &v);
        v = SURF;
        hw_mmio(&k, NV + 0x700000u + 0x2108, 4, true, &v);
        static const uint32_t pb[] = {
            (1u << 18) | 0x0000, H_KELVIN,               /* SET_OBJECT */
            (1u << 18) | 0x0194, H_COLOR,                /* SET_CONTEXT_DMA_COLOR */
            (6u << 18) | 0x01FC, 0, 64u << 16, 32u << 16, 0x108, 256, 0x1000, /* clip, formato, pitch, offset */
            (1u << 18) | 0x1D90, 0xFF336699u,            /* SET_COLOR_CLEAR_VALUE */
            (2u << 18) | 0x1D98, (63u << 16) | 2, (31u << 16) | 1, /* el rectángulo */
            (1u << 18) | 0x1D94, 0xF0,                   /* CLEAR_SURFACE: R, G, B, A */
            (1u << 18) | 0x1760, 0x2032,                 /* atributo 0: 3 float, paso 32 */
            (1u << 18) | 0x17FC, 5,                      /* triángulos */
            (1u << 18) | 0x1810, (5u << 24) | 0,         /* DRAW_ARRAYS: 6 vértices */
            (1u << 18) | 0x17FC, 0,
            (1u << 18) | 0x17FC, 6,                      /* tira con INLINE_ARRAY: 4 vértices */
            0x40000000u | (12u << 18) | 0x1818, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            (1u << 18) | 0x17FC, 0,
            (1u << 18) | 0x012C, 0,                      /* FLIP_INCREMENT_WRITE: fin del cuadro */
        };
        memcpy(vm.ram + PB, pb, sizeof(pb));
        v = 1;
        hw_mmio(&k, NV + 0x400720u, 4, true, &v);       /* PGRAPH_FIFO abierta */
        v = PB;
        hw_mmio(&k, NV + 0x800044u, 4, true, &v);       /* GET */
        v = PB + (uint32_t)sizeof(pb);
        hw_mmio(&k, NV + 0x800040u, 4, true, &v);       /* PUT: corre */
        const uint32_t *fb = (const uint32_t *)(vm.ram + SURF + 0x1000);
        CHECK(hw_stats()->clears == 1);
        const HwDraws *dw = &hw_stats()->last;
        CHECK(dw->draws == 2 && dw->vertices == 10 && dw->prims == ((1u << 5) | (1u << 6)));
        CHECK(fb[1 * 64 + 2] == 0xFF336699u && fb[31 * 64 + 63] == 0xFF336699u);
        CHECK(fb[0] == 0 && fb[1 * 64 + 1] == 0);
        { /* v0.20.39: el límite de FPS: 20 cuadros con su espera del flip y un
           * vblank cada 16.7 ms (el ISR adelanta la superficie, como D3D) */
            static const uint32_t cuadro[] = {
                (1u << 18) | 0x0128, 2,              /* SET_FLIP_MODULO */
                (1u << 18) | 0x012C, 0,              /* FLIP_INCREMENT_WRITE */
                (1u << 18) | 0x0130, 0,              /* FLIP_STALL */
            };
            for (unsigned lim = 1; lim <= 3; lim++) {
                static const uint32_t cero[] = {(1u << 18) | 0x0120, 0, (1u << 18) | 0x0124, 1}; /* SET_FLIP_READ, WRITE */
                memcpy(vm.ram + PB + 0x400 - sizeof(cero), cero, sizeof(cero));
                for (int i = 0; i < 20; i++) memcpy(vm.ram + PB + 0x400 + (size_t)i * sizeof(cuadro), cuadro, sizeof(cuadro));
                hw_set_flip_min(lim);
                uint32_t f0 = hw_stats()->flips, v0 = hw_stats()->vblanks;
                v = PB + 0x400 - (uint32_t)sizeof(cero);
                hw_mmio(&k, NV + 0x800044u, 4, true, &v);
                v = PB + 0x400 + 20 * (uint32_t)sizeof(cuadro);
                hw_mmio(&k, NV + 0x800040u, 4, true, &v);
                uint32_t rd_ = 0, vb = v0;
                for (int i = 0; i < 400 && hw_stats()->flips - f0 < 20; i++) {
                    k.now_ns += 4200000u;
                    hw_tick(&k);
                    for (int w = 0; w < 200 && hw_pfifo_busy(); w++) { /* con su hilo: que llegue a la espera antes de seguir */
                        hw_pfifo_wait(1000000u);
                    }
                    if (hw_stats()->vblanks != vb) {
                        vb = hw_stats()->vblanks;
                        if (hw_stats()->flips - f0 > rd_) { /* hay uno por mostrar */
                            rd_++;
                            v = 2;
                            hw_mmio(&k, NV + 0x40071Cu, 4, true, &v); /* PGRAPH_INCREMENT */
                        }
                    }
                }
                CHECK(hw_stats()->flips - f0 == 20);
                uint32_t dv = hw_stats()->vblanks - v0;
                CHECK(dv >= 19 * lim - lim && dv <= 20 * lim + 1);
                if (dv < 19 * lim - lim || dv > 20 * lim + 1) printf("  límite %u: %u vblanks\n", lim, dv);
                for (int i = 0; i < 12; i++) { /* que termine el último */
                    k.now_ns += 16700000u, hw_tick(&k);
                    v = 2;
                    if (i == 0) hw_mmio(&k, NV + 0x40071Cu, 4, true, &v);
                }
            }
            hw_set_flip_min(1);
        }
        /* v0.18.82: el objeto de patrón (clase 0x44): SET_MONOCHROME_COLOR0
         * queda en PGRAPH_PATT_COLOR0 (el D3D de Halo 2 lo lee para saber
         * hasta dónde llegó la GPU) */
        {
            const uint32_t H_PATT = 0xBEEF0003u;
            uint32_t hash = 0;
            for (uint32_t h = H_PATT; h; h >>= 11) {
                hash ^= h & 0x7FF;
            }
            uint32_t e = 0x10000 + 8 * (hash & 511);
            v = H_PATT;
            hw_mmio(&k, NV + 0x700000u + e, 4, true, &v);
            v = 0x80000000u | (0x2200u >> 4);
            hw_mmio(&k, NV + 0x700000u + e + 4, 4, true, &v);
            v = 0x44;
            hw_mmio(&k, NV + 0x700000u + 0x2200, 4, true, &v);
            static const uint32_t pbp[] = {
                (1u << 18) | (2u << 13) | 0x0000, H_PATT,      /* subcanal 2: el patrón */
                (1u << 18) | (2u << 13) | 0x0310, 0x7A3C0064u, /* SET_MONOCHROME_COLOR0 */
            };
            memcpy(vm.ram + PB + 0x800, pbp, sizeof(pbp));
            v = PB + 0x800;
            hw_mmio(&k, NV + 0x800044u, 4, true, &v);
            v = PB + 0x800 + (uint32_t)sizeof(pbp);
            hw_mmio(&k, NV + 0x800040u, 4, true, &v);
            CHECK(hw_mmio(&k, NV + 0x400B10u, 4, false, &v) && v == 0x7A3C0064u);
            CHECK(hw_stats()->patt == 1);
        }
        /* un dibujo: vertex program MOV oPos, v0; MOV oD0, v3 y un abanico
         * de vértices inmediatos rojo, de (8, 4) a (24, 12) */
        {
            uint32_t q[128];
            unsigned n = 0;
            static const uint32_t prog[8] = {0, 0x0020001B, 0x0836106C, 0x2070F800,
                                             0, 0x0020061B, 0x0836106C, 0x2070F819};
            q[n++] = (1u << 18) | 0x1E94, q[n++] = 2;              /* modo: programa */
            q[n++] = (1u << 18) | 0x1E9C, q[n++] = 0;              /* cargar en la ranura 0 */
            q[n++] = (8u << 18) | 0x0B00;
            for (int i = 0; i < 8; i++) {
                q[n++] = prog[i];
            }
            q[n++] = (1u << 18) | 0x1EA0, q[n++] = 0;              /* empieza en 0 */
            q[n++] = (1u << 18) | 0x17FC, q[n++] = 7;              /* abanico */
            static const float xy[4][2] = {{8, 4}, {24, 4}, {24, 12}, {8, 12}};
            for (int i = 0; i < 4; i++) {
                q[n++] = (1u << 18) | (0x1940 + 12), q[n++] = 0xFF0000FFu; /* v3: rojo */
                q[n++] = (4u << 18) | 0x1A00;
                float f[4] = {xy[i][0], xy[i][1], 0, 1};
                for (int j = 0; j < 4; j++) {
                    memcpy(&q[n++], &f[j], 4);
                }
            }
            q[n++] = (1u << 18) | 0x17FC, q[n++] = 0;
            uint32_t at = PB + 0x1000;
            memcpy(vm.ram + at, q, n * 4);
            v = at;
            hw_mmio(&k, NV + 0x800044u, 4, true, &v);
            v = at + n * 4;
            hw_mmio(&k, NV + 0x800040u, 4, true, &v);
            CHECK(sw_stats()->ff_draws == 2 && sw_stats()->triangles == 2 && sw_stats()->pixels == 16 * 8);
            CHECK(fb[5 * 64 + 9] == 0xFFFF0000u && fb[11 * 64 + 23] == 0xFFFF0000u);
            CHECK(fb[3 * 64 + 9] == 0xFF336699u && fb[5 * 64 + 25] == 0xFF336699u);
        }
        { /* v0.20.9: la función fija: matriz compuesta y desplazamiento; con luz, y con el color del vértice */
            for (int luz = 0; luz < 3; luz++) {
                uint32_t q[160], x0 = 34 + 8 * (uint32_t)luz;
                unsigned n = 0;
#define FQ(x) (q[n++] = fbits(x))
                q[n++] = (1u << 18) | 0x1E94, q[n++] = 0;
                q[n++] = (16u << 18) | 0x0680;
                static const float cm[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2}; /* w = 2: x e y quedan igual */
                for (int i = 0; i < 16; i++) FQ(cm[i]);
                q[n++] = (4u << 18) | 0x0A20, FQ((float)x0), FQ(20), FQ(0), FQ(0);
                q[n++] = (1u << 18) | 0x0314, q[n++] = luz > 0;
                q[n++] = (1u << 18) | 0x0298, q[n++] = 0;
                q[n++] = (1u << 18) | 0x03B4, FQ(1);
                q[n++] = (3u << 18) | 0x0A10, FQ(0), FQ(1), FQ(0);              /* ambiente: verde */
                q[n++] = (1u << 18) | 0x03BC, q[n++] = luz == 2;               /* y una luz del infinito, azul */
                q[n++] = (3u << 18) | 0x100C, FQ(0), FQ(0), FQ(1);
                q[n++] = (3u << 18) | 0x1034, FQ(0), FQ(0), FQ(1);
                q[n++] = (12u << 18) | 0x0580, FQ(1), FQ(0), FQ(0), FQ(0), FQ(0), FQ(1), FQ(0), FQ(0), FQ(0), FQ(0), FQ(1), FQ(0);
                q[n++] = (4u << 18) | (0x1A00 + 32), FQ(0), FQ(0), FQ(1), FQ(0); /* la normal */
                q[n++] = (1u << 18) | (0x1940 + 12), q[n++] = 0xFF0000FFu;     /* v3: rojo */
                q[n++] = (1u << 18) | 0x17FC, q[n++] = 7;
                static const float xy[4][2] = {{0, 0}, {6, 0}, {6, 6}, {0, 6}};
                for (int i = 0; i < 4; i++) {
                    q[n++] = (4u << 18) | 0x1A00, FQ(xy[i][0]), FQ(xy[i][1]), FQ(0), FQ(1);
                }
                q[n++] = (1u << 18) | 0x17FC, q[n++] = 0;
#undef FQ
                CHECK(n <= 160);
                uint32_t at = PB + 0x1400;
                memcpy(vm.ram + at, q, n * 4);
                v = at;
                hw_mmio(&k, NV + 0x800044u, 4, true, &v);
                v = at + n * 4;
                hw_mmio(&k, NV + 0x800040u, 4, true, &v);
                static const uint32_t want[3] = {0xFFFF0000u, 0xFF00FF00u, 0xFF00FFFFu};
                CHECK(fb[22 * 64 + x0 + 2] == want[luz] && fb[22 * 64 + x0 + 7] == 0xFF336699u);
                if (fb[22 * 64 + x0 + 2] != want[luz]) printf("función fija %d: %08X\n", luz, fb[22 * 64 + x0 + 2]);
            }
            CHECK(sw_stats()->ff_draws == 5);
        }
        /* la pantalla: AvSetDisplayMode con ese búfer, 64 píxeles de ancho */
        hw_set_display(&k, 0x1E, 256, SURF + 0x1000);
        XImage img = {0};
        CHECK(hw_screen(&k, &img) && img.w == 64 && img.px[(1 * 64 + 2) * 4] == 0x33 &&
              img.px[(1 * 64 + 2) * 4 + 2] == 0x99);
        /* v0.18.74: un cuadro que termina con un destino con swizzle puesto
         * (la pantalla de carga de Halo 2): se sigue mostrando la última
         * pantalla dibujada, no esa textura leída como 64 de ancho */
        {
            static const uint32_t pbs[] = {
                (3u << 18) | 0x0208, 0x208u | (5u << 16) | (5u << 24), 128, 0x40000, /* swizzle 32x32, otra dirección */
                (1u << 18) | 0x012C, 0,                                             /* FLIP_INCREMENT_WRITE */
            };
            memcpy(vm.ram + PB + 0x600, pbs, sizeof(pbs));
            memset(vm.ram + SURF + 0x40000, 0, 0x2000);
            hw_set_frameskip(1);
            unsigned fo = hw_stats()->flip_other;
            v = PB + 0x600;
            hw_mmio(&k, NV + 0x800044u, 4, true, &v);
            v = PB + 0x600 + (uint32_t)sizeof(pbs);
            hw_mmio(&k, NV + 0x800040u, 4, true, &v);
            CHECK(hw_stats()->flip_other == fo + 1);
            hw_set_frameskip(2); /* con saltos: se muestra lo último dibujado */
            CHECK(hw_screen(&k, &img) && img.w == 64 && img.px[(1 * 64 + 2) * 4] == 0x33 &&
                  img.px[(1 * 64 + 2) * 4 + 2] == 0x99);
            hw_set_frameskip(3);
            static const uint32_t pbr[] = {(3u << 18) | 0x0208, 0x108, 256, 0x1000}; /* de vuelta a la pantalla */
            memcpy(vm.ram + PB + 0x680, pbr, sizeof(pbr));
            v = PB + 0x680;
            hw_mmio(&k, NV + 0x800044u, 4, true, &v);
            v = PB + 0x680 + (uint32_t)sizeof(pbr);
            hw_mmio(&k, NV + 0x800040u, 4, true, &v);
        }
        free(img.px);
        /* NO_OPERATION con argumento: trampa para el ISR de D3D, y la CPU
         * avisada para atenderla ya (irq_kick); al borrarla, sigue */
        static const uint32_t pbt[] = {(1u << 18) | 0x0100, 5, (1u << 18) | 0x0100, 0};
        memcpy(vm.ram + PB + 0x800, pbt, sizeof(pbt));
        k.irq_kick = 0;
        v = PB + 0x800;
        hw_mmio(&k, NV + 0x800044u, 4, true, &v);
        v = PB + 0x800 + (uint32_t)sizeof(pbt);
        hw_mmio(&k, NV + 0x800040u, 4, true, &v);
        CHECK(k.irq_kick == 1 && hw_stats()->pb_stall == 2);
        v = 1u << 20;
        hw_mmio(&k, NV + 0x400100u, 4, true, &v);       /* PGRAPH_INTR: atendida */
        CHECK(hw_stats()->pb_stall == 0);
        k.irq_kick = 0;
        { /* v0.22.9: los paquetes de estado van enteros: tiene que quedar lo
           * mismo que palabra por palabra (un paquete por cada una) */
            static const uint16_t rg[][2] = {{0x0260, 0x0300}, {0x0300, 0x0400}, {0x0A20, 0x0A30}, {0x0A60, 0x0AE0}, {0x0B00, 0x0B80},
                                             {0x0B80, 0x0C00}, {0x0B80, 0x0C00}, {0x0B80, 0x0C00}, {0x1720, 0x1760}, {0x1E20, 0x1E60}};
            size_t ss = sw_state_size();
            uint8_t *s0 = malloc(ss), *sa = malloc(ss), *sb = malloc(ss);
            uint32_t *q = (uint32_t *)(void *)(vm.ram + 0x100000), *q2 = (uint32_t *)(void *)(vm.ram + 0x140000), na = 0, nb = 0, rnd = 12345;
            for (int i = 0; i < 3000; i++) {
#define RND() (rnd = rnd * 1103515245u + 12345u, rnd >> 8)
                unsigned g = RND() % 10, len = (rg[g][1] - rg[g][0]) / 4u;
                unsigned at = RND() % len, cnt = 1 + RND() % (len - at);
                if (i % 7 == 0) { /* el lugar de las constantes o del programa */
                    uint32_t where = RND() % 200, mm = i % 2 ? 0x1EA4 : 0x1E9C;
                    q[na++] = (1u << 18) | mm, q[na++] = where;
                    q2[nb++] = (1u << 18) | mm, q2[nb++] = where;
                }
                q[na++] = cnt << 18 | (rg[g][0] + at * 4);
                for (unsigned c = 0; c < cnt; c++) {
                    uint32_t val = RND();
                    q[na++] = val;
                    q2[nb++] = (1u << 18) | (rg[g][0] + (at + c) * 4);
                    q2[nb++] = val;
                }
            }
            CHECK(na < 0x10000 * 3 && nb < 0x100000);
            hw_pfifo_hold(true), hw_pfifo_hold(false);
            sw_state_get(s0);
            for (int t = 0; t < 2; t++) {
                sw_state_set(s0);
                v = t ? 0x140000 : 0x100000;
                hw_mmio(&k, NV + 0x800044u, 4, true, &v); /* GET */
                v += 4 * (t ? nb : na);
                hw_mmio(&k, NV + 0x800040u, 4, true, &v);
                hw_pfifo_hold(true), hw_pfifo_hold(false);
                sw_state_get(t ? sb : sa);
            }
            CHECK(!memcmp(sa, sb, ss) && memcmp(sa, s0, ss));
            CHECK(hw_stats()->pb_atraso > 0 && hw_stats()->pb_atraso < 8192); /* v0.20.50 */
            sw_state_set(s0);
            printf("  paquetes de estado enteros: %u palabras, igual que de a una\n", na);
            free(s0), free(sa), free(sb);
        }
    }
}

/* v0.20.65: cerrar no espera a la SD, y nadie nota la diferencia: lo escrito está
 * al volver a abrir, preguntar, borrar o cambiar el nombre enseguida. Con cierres de
 * 20 ms y las reglas de la SD de la Switch, contra lo que tendría que haber. */
void kio_cierre_lento(unsigned us);
static void capa_video_tests(void)
{
    { /* v0.20.69: la capa de video (como D3DDevice_UpdateOverlay): se ve sin que el juego termine ningún cuadro */
        const uint32_t vid = 0x01800000u, pan = 0x01C00000u;
        uint32_t v = 0;
#define VW(o, val) (v = (val), hw_mmio(&k, 0xFD000000u + (o), 4, true, &v))
        hw_set_display(&k, 0x12, 2560, pan);
        memset(k.vm->ram + pan, 0x55, 2560 * 480);
        for (uint32_t y = 0; y < 240; y++) {
            for (uint32_t x = 0; x < 320; x += 2) { /* arriba gris claro, abajo rojo */
                uint8_t *q = k.vm->ram + vid + y * 704 + 64 + x * 2;
                q[0] = q[2] = y < 120 ? 180 : 81, q[1] = y < 120 ? 128 : 90, q[3] = y < 120 ? 128 : 240;
            }
        }
        unsigned f0 = hw_stats()->flips;
        struct timespec ts = {0, 150000000};
        nanosleep(&ts, NULL); /* el juego no está terminando cuadros */
        VW(0x8704, 0), VW(0x8B00, 0), VW(0x8900, 0);
        VW(0x8920, vid + 64), VW(0x8930, 0), VW(0x8928, 240u << 16 | 320u);
        VW(0x8938, 0x80000), VW(0x8940, 0x80000), VW(0x8948, 0), VW(0x8950, 480u << 16 | 640u);
        VW(0x8958, 0x10000u | 704u), VW(0x8908, 0x07FFFFFFu), VW(0x8700, 1);
        uint32_t ar, ab, es;
        memcpy(&ar, k.vm->ram + pan + 100 * 2560 + 300 * 4, 4), memcpy(&ab, k.vm->ram + pan + 400 * 2560 + 639 * 4, 4);
        memcpy(&es, k.vm->ram + pan, 4);
        CHECK(hw_stats()->flips == f0 + 1 && hw_stats()->videos >= 1);
        CHECK((ar & 0xFFFFFF) == 0xBFBFBF && ((ab >> 16) & 0xFF) > 250 && (ab & 0xFFFF) < 0x0202 && es == ar);
        VW(0x8704, 1); /* EnableOverlay(FALSE) */
        hw_mmio(&k, 0xFD008700u, 4, false, &v);
        CHECK(v == 0);
        /* fuera de la RAM, o sin tamaño: nada */
        VW(0x8920, 0x03FFF000u), VW(0x8700, 1);
        VW(0x8928, 0), VW(0x8700, 1);
        CHECK(hw_stats()->flips == f0 + 1);
        VW(0x8704, 1);
        printf("3p la capa de video: se ve sin terminar un cuadro (%06X arriba, %06X abajo)\n", ar & 0xFFFFFF, ab & 0xFFFFFF);
#undef VW
    }
}

static double ahora_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
static void cierre_tests(void)
{
    static const char *const base = "\\Device\\Harddisk0\\Partition1\\TDATA\\Cierre";
    static uint8_t m[5][40000], b[40000];
    static int32_t largo[5]; /* -1: no está */
    unsigned s = 777, hechas[6] = {0};
    double en_cerrar = 0;
    CHECK(!system("mkdir -p build-test/hdd/Partition1/TDATA && rm -f build-test/hdd/Partition1/TDATA/[Cc]ierre*"));
    memset(largo, 0xFF, sizeof(largo));
    const int64_t antes = kio_ocupa_error(&k, 1);
    kio_cierre_lento(20000);
    for (int it = 0; it < 260; it++) {
        s = s * 1103515245u + 12345u;
        unsigned x = s >> 8, op = x % 6, i = (x >> 3) % 5;
        char nm[120];
        uint32_t st = 0, h;
        snprintf(nm, sizeof(nm), "%s%u.bin", base, i);
        nm[(x >> 9) % 2 ? strlen(base) - 6 : 0] ^= (x >> 9) % 2 ? 0x20 : 0; /* con mayúscula o sin ella */
        if (op <= 2) { /* escribir y cerrar */
            const bool nuevo = largo[i] < 0 || (x >> 10) % 3 == 0;
            h = create(nm, 0xC0110000u, nuevo ? 5 : 1, 0x60, &st);
            CHECK(h);
            uint32_t n = 1 + (x >> 5) % 30000, off = nuevo ? 0 : (uint32_t)((x >> 7) % (unsigned)(largo[i] + 1)) % 9000;
            for (uint32_t k2 = 0; k2 < n; k2++) {
                m[i][off + k2] = (uint8_t)(s >> 9 ^ k2 * 7);
            }
            vm_write(&vm, 0x02000000u, m[i] + off, n);
            wr(SCRATCH + 0x3C0, off), wr(SCRATCH + 0x3C4, 0);
            uint32_t w[8] = {h, 0, 0, 0, IOSB, 0x02000000u, n, SCRATCH + 0x3C0};
            CHECK(calln("NtWriteFile", 8, w) == ST_SUCCESS);
            largo[i] = nuevo ? (int32_t)n : largo[i] > (int32_t)(off + n) ? largo[i] : (int32_t)(off + n);
            double t = ahora_ms();
            call("NtClose", h, 0, 0, 0, 0);
            en_cerrar += ahora_ms() - t;
            hechas[0]++;
        } else if (op == 3) { /* abrir, tamaño y leer */
            h = create(nm, 0x80100000u, 1, 0x60, &st);
            CHECK((h != 0) == (largo[i] >= 0));
            if (h) {
                uint32_t q[5] = {h, IOSB, SCRATCH + 0x3D0, 24, 5};
                CHECK(calln("NtQueryInformationFile", 5, q) == ST_SUCCESS && (int32_t)rd(SCRATCH + 0x3D8) == largo[i]);
                wr(SCRATCH + 0x3C0, 0), wr(SCRATCH + 0x3C4, 0);
                uint32_t r[8] = {h, 0, 0, 0, IOSB, 0x02000000u, 40000, SCRATCH + 0x3C0};
                uint32_t rs = (uint32_t)calln("NtReadFile", 8, r);
                CHECK(rs == ST_SUCCESS || rs == 0x103);
                vm_read(&vm, 0x02000000u, b, sizeof(b));
                CHECK((int32_t)rd(IOSB + 4) == largo[i] && !memcmp(b, m[i], (size_t)largo[i]));
                call("NtClose", h, 0, 0, 0, 0);
                hechas[1]++;
            }
        } else if (op == 4) { /* borrar por el nombre, o abierto y al cerrar */
            if (largo[i] >= 0 && (x >> 11) % 2) {
                h = create(nm, 0x00110000u, 1, 0x60, &st);
                wr(SCRATCH + 0x3D0, 1);
                uint32_t d[5] = {h, IOSB, SCRATCH + 0x3D0, 1, 13};
                CHECK(h && calln("NtSetInformationFile", 5, d) == ST_SUCCESS);
                call("NtClose", h, 0, 0, 0, 0);
            } else {
                uint32_t d[1] = {oa(nm, 0)};
                CHECK((calln("NtDeleteFile", 1, d) == ST_SUCCESS) == (largo[i] >= 0));
            }
            hechas[2] += largo[i] >= 0;
            largo[i] = -1;
        } else { /* preguntar sin abrir */
            uint32_t q[2] = {oa(nm, 0), SCRATCH + 0x3D0};
            uint32_t r = (uint32_t)calln("NtQueryFullAttributesFile", 2, q);
            CHECK((r == ST_SUCCESS) == (largo[i] >= 0) && (r != ST_SUCCESS || (int32_t)rd(SCRATCH + 0x3D0 + 0x28) == largo[i]));
            hechas[3]++;
        }
        if (it % 16 == 15) { /* lo contado (el rm de arriba no pasó por aquí) */
            kio_sync();
            CHECK(kio_ocupa_error(&k, 1) == antes);
        }
    }
    kio_cierre_lento(0);
    kio_sync();
    printf("3m cerrar sin esperar: %u escritos (%.1f ms en cerrarlos, no %u), %u leídos, %u borrados, %u preguntas\n", hechas[0], en_cerrar,
           hechas[0] * 20, hechas[1], hechas[2], hechas[3]);
    CHECK(hechas[0] > 60 && hechas[1] > 10 && hechas[2] > 10 && hechas[3] > 10 && en_cerrar < hechas[0] * 5);
    CHECK(!system("rm -f build-test/hdd/Partition1/TDATA/[Cc]ierre*"));
}

int main(int argc, char **argv)
{
    hw_set_frameskip(1); /* las pruebas del GPU dibujan cada cuadro */
    if (getenv("APU_HILO")) {
        apu_set_threaded(true); /* el audio en su hilo, como en la Switch */
    }
    CHECK(vm_init(&vm));
    CHECK(kernel_init(&k, &vm));
    CHECK(vm_alloc_at(&vm, SCRATCH, 0x1000));
    printf("funciones reales: %u\n", kernel_real_count(&k));
    CHECK(kernel_real_count(&k) >= 40);

    /* ---- contigua ---- */
    { /* v0.22.14: las que se contestan sin salir del JIT hacen lo mismo que las normales */
        static Cpu fc;
        fc.vm = &vm;
        const uint32_t CS = SCRATCH + 0x300, ST = SCRATCH + 0x380;
        unsigned fast = 0;
        for (unsigned n = 0; n < 4 * 3 * 2 * 2; n++) {
            uint32_t st[3] = {(uint32_t)((int)(n & 3) - 1), n / 4 % 3, n / 12 % 2 ? 5u : 0u}, got[4], ret, pop;
            unsigned ord = n / 24 ? 294 : 277;
            wr(CS, 0);
            wr(CS + 4, 0);
            memcpy(vm_host(&vm, CS + 0x10), st, 12);
            wr(ST, 0x1234);
            wr(ST + 4, CS);
            fc.r[R_ESP] = ST;
            bool ok = kps_fast_call(&k, &fc, ord, &ret, &pop);
            memcpy(got, vm_host(&vm, CS + 0x10), 12);
            got[3] = rd(CS + 4);
            memcpy(vm_host(&vm, CS + 0x10), st, 12);
            if (!ok) {
                CHECK(!memcmp(got, st, 12) && !got[3]);
                continue;
            }
            fast++;
            call(ord == 277 ? "RtlEnterCriticalSection" : "RtlLeaveCriticalSection", CS, 0, 0, 0, 0);
            CHECK(!memcmp(got, vm_host(&vm, CS + 0x10), 12) && got[3] == rd(CS + 4) && pop == 4 && ret == 0);
        }
        CHECK(fast >= 20);
        /* v0.20.49: y las mismas en x86 (kernel.c, k_candados): sin disputa, igual;
         * con disputa, llegan a K_ORD_CS_ESPERA / K_ORD_CS_DESPIERTA y C termina */
        unsigned solas = 0, aC = 0;
        int cur = k.cur;
        uint32_t et = k.threads[0].ethread, pcr = rd(K_KPCR_VA + 0x28);
        k.cur = 0;
        k.threads[0].ethread = 0x80024000u;
        wr(K_KPCR_VA + 0x28, 0x80024000u);
        for (unsigned n = 0; n < 4 * 3 * 3 * 2; n++) {
            uint32_t yo = rd(K_KPCR_VA + 0x28);
            uint32_t st[3] = {(uint32_t)((int)(n & 3) - 1), n / 4 % 3, n / 12 % 3 == 2 ? 5u : n / 12 % 3 ? yo : 0u}, got[4];
            unsigned ord = n / 36 ? 294 : 277;
            if ((st[2] == yo && !yo) || (ord == 294 && !st[1]) || (n / 12 % 3 == 0 && ord == 277 && !yo)) {
                continue; /* casos que no pueden darse */
            }
            wr(CS, 0);
            wr(CS + 4, 0);
            memcpy(vm_host(&vm, CS + 0x10), st, 12);
            wr(ST, K_STUB_HLT);
            wr(ST + 4, CS);
            cpu_init(&fc, &vm);
            fc.eip = k.tramp_va[ord];
            fc.r[R_ESP] = ST;
            CpuStop p = cpu_run(&fc, 1000);
            if (p == CPU_HLT) {
                CHECK(fc.r[R_ESP] == ST + 8);
                solas++;
            } else {
                CHECK(*(uint8_t *)vm_host(&vm, fc.eip - 4) == 0xCD && *(uint8_t *)vm_host(&vm, fc.eip - 2) == (uint8_t)(ord == 277 ? K_ORD_CS_ESPERA : K_ORD_CS_DESPIERTA));
                CHECK(ord == 294 ? st[1] == 1 && (int32_t)st[0] > 0 : (int32_t)st[0] >= 0 && st[2] != yo);
                aC++;
                if (ord == 277) {
                    CHECK(rd(CS + 0x10) == st[0] + 1);
                    continue; /* espera: lo prueban los hilos de más abajo */
                }
                k.cs_ya = true;
                call("RtlLeaveCriticalSection", CS, 0, 0, 0, 0);
                CHECK(!k.cs_ya);
            }
            memcpy(got, vm_host(&vm, CS + 0x10), 12);
            got[3] = rd(CS + 4);
            memcpy(vm_host(&vm, CS + 0x10), st, 12);
            wr(CS + 4, 0);
            call(ord == 277 ? "RtlEnterCriticalSection" : "RtlLeaveCriticalSection", CS, 0, 0, 0, 0);
            CHECK(!memcmp(got, vm_host(&vm, CS + 0x10), 12) && got[3] == rd(CS + 4));
        }
        k.cur = cur;
        k.threads[0].ethread = et;
        wr(K_KPCR_VA + 0x28, pcr);
        printf("secciones críticas en x86: %u solas, %u terminadas en C\n", solas, aC);
        CHECK(solas >= 15 && aC >= 5);
        for (unsigned n = 0; n < 2; n++) { /* KfRaiseIrql y KeRaiseIrqlToDpcLevel */
            cpu_init(&fc, &vm);
            wr(K_KPCR_VA + 0x24, 0x11223300u + n);
            wr(ST, K_STUB_HLT);
            fc.eip = k.tramp_va[n ? 129 : 160];
            fc.r[R_ESP] = ST;
            fc.r[R_ECX] = 7;
            CHECK(cpu_run(&fc, 100) == CPU_HLT && fc.r[R_EAX] == n && rd(K_KPCR_VA + 0x24) == (n ? 0x11223302u : 0x11223307u));
        }
        wr(K_KPCR_VA + 0x24, 0);
        cpu_init(&fc, &vm);
        uint32_t ret, pop;
        fc.r[R_ECX] = 7;
        CHECK(kps_fast_call(&k, &fc, 160, &ret, &pop) && pop == 0);
        CHECK(kps_fast_call(&k, &fc, 129, &ret, &pop) && ret == 7);
        fc.r[R_ECX] = 0;
        CHECK(kps_fast_call(&k, &fc, 161, &ret, &pop) && call("KeGetCurrentIrql", 0, 0, 0, 0, 0) == 0);
    }
    uint32_t free0 = vm_free_pages(&vm);
    uint32_t a = (uint32_t)call("MmAllocateContiguousMemory", 0x1000, 0, 0, 0, 0);
    CHECK(a >= 0x80000000u && a < 0x84000000u && !(a & 0xFFF));
    CHECK(vm_free_pages(&vm) == free0 - 1);
    wr(a, 0x12345678);
    CHECK(rd(a) == 0x12345678);
    uint32_t b = (uint32_t)call("MmAllocateContiguousMemory", 0x2001, 0, 0, 0, 0);
    CHECK(b && b != a);
    CHECK(call("MmQueryAllocationSize", b, 0, 0, 0, 0) == 0x3000);
    CHECK(call("MmGetPhysicalAddress", b, 0, 0, 0, 0) == (b & 0x7FFFFFFF));
    call("MmFreeContiguousMemory", a, 0, 0, 0, 0);
    uint32_t a2 = (uint32_t)call("MmAllocateContiguousMemory", 0x1000, 0, 0, 0, 0);
    CHECK(a2 == a); /* la más baja libre otra vez */
    /* Ex con límites y alineación: el bloque fijo de Halo desde 0x61000 */
    uint32_t c = (uint32_t)call("MmAllocateContiguousMemoryEx", 0x3000, 0x61000, 0x6FFFF, 0x2000, 4);
    CHECK(c && (c & 0x7FFFFFFF) >= 0x62000 && !((c & 0x7FFFFFFF) & 0x1FFF));
    CHECK((c & 0x7FFFFFFF) + 0x3000 <= 0x70000);
    /* un pedido imposible devuelve 0 */
    CHECK(call("MmAllocateContiguousMemoryEx", 0x20000, 0x61000, 0x6FFFF, 0, 4) == 0);
    { /* v0.22.4: con los primeros 16 MB llenos, 4 KB más ahí (el informe de
       * visibilidad de D3D) salen del área del kernel que nadie usa */
        uint32_t lleno[600], n = 0, v;
        for (uint32_t sz = 0x100000; sz >= 0x1000; sz >>= 1) {
            while (n < 600 && (v = (uint32_t)call("MmAllocateContiguousMemoryEx", sz, 0x61000, 0xFFFFFF, 0, 4)) != 0) {
                lleno[n++] = v;
            }
        }
        while (n < 600 && (v = (uint32_t)call("MmAllocateContiguousMemoryEx", 0x1000, 0, 0xFFFFFF, 0, 4)) != 0 &&
               (v & 0x7FFFFFFF) - 0x40000 >= 0x10000) {
            lleno[n++] = v;
        }
        CHECK(n < 600 && v == 0x80040000u);
        uint32_t v2 = (uint32_t)call("MmAllocateContiguousMemoryEx", 0x1000, 0, 0xFFFFFF, 0, 4);
        CHECK(v2 == 0x80041000u);
        call("MmFreeContiguousMemory", v, 0, 0, 0, 0);
        call("MmFreeContiguousMemory", v2, 0, 0, 0, 0);
        while (n) {
            call("MmFreeContiguousMemory", lleno[--n], 0, 0, 0, 0);
        }
    }

    /* ---- virtual ---- */
    wr(SCRATCH, 0);
    wr(SCRATCH + 4, 0x5000);
    CHECK(call("NtAllocateVirtualMemory", SCRATCH, 0, SCRATCH + 4, 0x3000, 4) == ST_SUCCESS);
    uint32_t v = rd(SCRATCH);
    CHECK(v >= 0x10000 && v < 0x7FFE0000 && !(v & 0xFFFF));
    CHECK(rd(SCRATCH + 4) == 0x5000);
    CHECK(vm_phys(&vm, v) != VM_NO_PHYS && vm_phys(&vm, v + 0x4000) != VM_NO_PHYS);
    /* no puede chocar con la reserva que ya existe */
    wr(SCRATCH + 8, v);
    wr(SCRATCH + 12, 0x1000);
    CHECK(call("NtAllocateVirtualMemory", SCRATCH + 8, 0, SCRATCH + 12, 0x2000, 4) == ST_CONFLICTING_ADDRESSES);
    /* NtQueryVirtualMemory */
    CHECK(call("NtQueryVirtualMemory", v + 0x1234, SCRATCH + 0x100, 0, 0, 0) == ST_SUCCESS);
    CHECK(rd(SCRATCH + 0x100) == v + 0x1000 && rd(SCRATCH + 0x104) == v && rd(SCRATCH + 0x10C) == 0x4000 &&
          rd(SCRATCH + 0x110) == 0x1000);
    /* liberar todo */
    uint32_t before = vm_free_pages(&vm);
    wr(SCRATCH + 4, 0);
    CHECK(call("NtFreeVirtualMemory", SCRATCH, SCRATCH + 4, 0x8000, 0, 0) == ST_SUCCESS);
    CHECK(vm_free_pages(&vm) == before + 5);
    CHECK(vm_phys(&vm, v) == VM_NO_PHYS);
    /* reservar en una dirección, luego commit de una parte y decommit */
    wr(SCRATCH, 0x00400000);
    wr(SCRATCH + 4, 0x100000);
    CHECK(call("NtAllocateVirtualMemory", SCRATCH, 0, SCRATCH + 4, 0x2000, 4) == ST_SUCCESS);
    CHECK(rd(SCRATCH) == 0x00400000 && vm_phys(&vm, 0x00400000) == VM_NO_PHYS);
    wr(SCRATCH, 0x00402000);
    wr(SCRATCH + 4, 0x1800);
    CHECK(call("NtAllocateVirtualMemory", SCRATCH, 0, SCRATCH + 4, 0x1000, 4) == ST_SUCCESS);
    CHECK(rd(SCRATCH) == 0x00402000 && rd(SCRATCH + 4) == 0x2000);
    CHECK(vm_phys(&vm, 0x00402000) != VM_NO_PHYS && vm_phys(&vm, 0x00403FFF) != VM_NO_PHYS);
    CHECK(vm_phys(&vm, 0x00404000) == VM_NO_PHYS);
    wr(SCRATCH, 0x00402000);
    wr(SCRATCH + 4, 0x1000);
    CHECK(call("NtFreeVirtualMemory", SCRATCH, SCRATCH + 4, 0x4000, 0, 0) == ST_SUCCESS);
    CHECK(vm_phys(&vm, 0x00402000) == VM_NO_PHYS && vm_phys(&vm, 0x00403000) != VM_NO_PHYS);
    /* commit fuera de reservas */
    wr(SCRATCH, 0x07000000);
    wr(SCRATCH + 4, 0x1000);
    CHECK(call("NtAllocateVirtualMemory", SCRATCH, 0, SCRATCH + 4, 0x1000, 4) == ST_NOT_COMMITTED);

    /* ---- pool ---- */
    uint32_t p1 = (uint32_t)call("ExAllocatePoolWithTag", 100, 0x41424344, 0, 0, 0);
    CHECK(p1 >= 0x80000000u && !(p1 & 0xF));
    CHECK(call("ExQueryPoolBlockSize", p1, 0, 0, 0, 0) == 100);
    uint32_t p2 = (uint32_t)call("ExAllocatePool", 0x3000, 0, 0, 0, 0); /* páginas propias */
    CHECK(p2 && call("ExQueryPoolBlockSize", p2, 0, 0, 0, 0) == 0x3000);
    wr(p2 + 0x2FFC, 7);
    CHECK(rd(p2 + 0x2FFC) == 7);
    uint32_t fp = vm_free_pages(&vm);
    call("ExFreePool", p2, 0, 0, 0, 0);
    CHECK(vm_free_pages(&vm) == fp + 4);
    call("ExFreePool", p1, 0, 0, 0, 0);
    uint32_t p3 = (uint32_t)call("ExAllocatePool", 100, 0, 0, 0, 0);
    CHECK(p3 == p1); /* el hueco se reutiliza */
    /* crecer el pool más allá de su primer trozo */
    uint32_t last = 0;
    for (int i = 0; i < 200; i++) {
        last = (uint32_t)call("ExAllocatePool", 1000, 0, 0, 0, 0);
    }
    CHECK(last != 0);

    /* ---- objetos ---- */
    CHECK(call("NtCreateEvent", SCRATCH + 0x20, 0, 1, 0, 0) == ST_SUCCESS);
    uint32_t he = rd(SCRATCH + 0x20);
    CHECK(he && !(he & 3));
    CHECK(call("NtSetEvent", he, SCRATCH + 0x24, 0, 0, 0) == ST_SUCCESS && rd(SCRATCH + 0x24) == 0);
    CHECK(call("NtSetEvent", he, SCRATCH + 0x24, 0, 0, 0) == ST_SUCCESS && rd(SCRATCH + 0x24) == 1);
    /* referencia por handle con el tipo correcto y con otro */
    uint32_t evtype = kernel_data_va(&k, "ExEventObjectType");
    uint32_t semtype = kernel_data_va(&k, "ExSemaphoreObjectType");
    CHECK(call("ObReferenceObjectByHandle", he, evtype, SCRATCH + 0x28, 0, 0) == ST_SUCCESS);
    uint32_t eo = rd(SCRATCH + 0x28);
    CHECK(eo && *vm_host(&vm, eo) == 1 /* sincronización */ && rd(eo + 4) == 1);
    CHECK(rd(eo - 0x10) == 2); /* PointerCount: creación + referencia */
    CHECK(call("ObReferenceObjectByHandle", he, semtype, SCRATCH + 0x28, 0, 0) == ST_OBJECT_TYPE_MISMATCH);
    CHECK(call("NtClose", he, 0, 0, 0, 0) == ST_SUCCESS);
    CHECK(call("NtClose", he, 0, 0, 0, 0) == ST_INVALID_HANDLE);
    CHECK(call("NtClose", 0, 0, 0, 0, 0) == ST_INVALID_HANDLE);
    /* semáforo */
    CHECK(call("NtCreateSemaphore", SCRATCH + 0x30, 0, 1, 3, 0) == ST_SUCCESS);
    uint32_t hs = rd(SCRATCH + 0x30);
    CHECK(call("NtReleaseSemaphore", hs, 2, SCRATCH + 0x34, 0, 0) == ST_SUCCESS && rd(SCRATCH + 0x34) == 1);
    CHECK(call("NtReleaseSemaphore", hs, 1, 0, 0, 0) == 0xC0000047u);
    CHECK(call("NtCreateSemaphore", SCRATCH + 0x30, 0, 5, 3, 0) == ST_INVALID_PARAMETER);
    /* mutex */
    CHECK(call("NtCreateMutant", SCRATCH + 0x38, 0, 1, 0, 0) == ST_SUCCESS);
    uint32_t hm = rd(SCRATCH + 0x38);
    CHECK(call("NtReleaseMutant", hm, SCRATCH + 0x3C, 0, 0, 0) == ST_SUCCESS && rd(SCRATCH + 0x3C) == 0);
    CHECK(call("NtReleaseMutant", hm, 0, 0, 0, 0) == 0xC0000046u);
    /* duplicar y cerrar el origen */
    CHECK(call("NtDuplicateObject", hm, SCRATCH + 0x40, 1, 0, 0) == ST_SUCCESS);
    CHECK(rd(SCRATCH + 0x40) != hm && call("NtClose", hm, 0, 0, 0, 0) == ST_INVALID_HANDLE);

    /* ---- estadísticas ---- */
    wr(SCRATCH + 0x200, 0x24);
    CHECK(call("MmQueryStatistics", SCRATCH + 0x200, 0, 0, 0, 0) == ST_SUCCESS);
    CHECK(rd(SCRATCH + 0x204) == 16384 && rd(SCRATCH + 0x208) == vm_free_pages(&vm));
    { /* v0.20.59: la cuenta guardada, al pedir y soltar memoria */
        const uint32_t P = SCRATCH + 0x240, c0 = rd(SCRATCH + 0x20C), r0 = rd(SCRATCH + 0x210);
#define ESTAD(c, r) (call("MmQueryStatistics", SCRATCH + 0x200, 0, 0, 0, 0) == ST_SUCCESS && rd(SCRATCH + 0x20C) == c0 + (c) && \
                     rd(SCRATCH + 0x210) == r0 + (r) && rd(SCRATCH + 0x208) == vm_free_pages(&vm))
        CHECK(ESTAD(0, 0));
        wr(P, 0), wr(P + 4, 0x40000);
        CHECK(call("NtAllocateVirtualMemory", P, 0, P + 4, 0x2000, 4) == ST_SUCCESS); /* solo reservar */
        const uint32_t b = rd(P);
        CHECK(ESTAD(0, 0x40000));
        for (int i = 0; i < 3; i++) {
            wr(P, b + 0x3000), wr(P + 4, 0x5000);
            CHECK(call("NtAllocateVirtualMemory", P, 0, P + 4, 0x1000, 4) == ST_SUCCESS);
            CHECK(ESTAD(0x5000, 0x40000) && ESTAD(0x5000, 0x40000));
            wr(P, b + 0x3000), wr(P + 4, 0x5000);
            CHECK(call("NtFreeVirtualMemory", P, P + 4, 0x4000, 0, 0) == ST_SUCCESS);
            CHECK(ESTAD(0, 0x40000));
        }
        wr(P, b), wr(P + 4, 0);
        CHECK(call("NtFreeVirtualMemory", P, P + 4, 0x8000, 0, 0) == ST_SUCCESS);
        CHECK(ESTAD(0, 0));
#undef ESTAD
    }
    wr(SCRATCH + 0x200, 0);
    CHECK(call("MmQueryStatistics", SCRATCH + 0x200, 0, 0, 0, 0) == ST_INVALID_PARAMETER);

    /* ---- pila del sistema ---- */
    uint32_t st = kmm_stack_alloc(&k, 0x3000);
    CHECK(st >= 0xD0000000u && vm_phys(&vm, st) != VM_NO_PHYS && vm_phys(&vm, st - 1) == VM_NO_PHYS);

    if (getenv("SOLO_MEMORIA")) {
        memoria_tests();
        return g_fail != 0;
    }
    thread_tests();
    extra_tests();
    flat_tests();
    dpc_espera_tests();
    voz_nula_tests();
    cobertura_tests();
    memoria_tests();
    carga_tests();
    espera_pasada_tests();
    mira_tests();
    adelanto_tests();
    sondeo_tests();
    dsp_tests();
    copia_tests();
    xmv_tests();
    if (argc > 1) {
        reloj_tests(argv[1]);
    }
    excepciones_tests();
    sombras_tests();
    hw_tests();
    capa_video_tests();
    if (argc > 1) {
        io_tests(argv[1]);
    }
    {
        /* el volcado (botón − en la Switch): RAM, páginas y estado en texto */
        char msg[160];
        CHECK(dump_text(&g_run, "build-test/parada.txt") && !system("grep -q '^CÓDIGO' build-test/parada.txt"));
        CHECK(dump_state(&g_run, NULL, "build-test/volcado", msg, sizeof(msg)));
        {
            /* v0.18.89: cada volcado en su carpeta con identificador.txt */
            char d1[256], d2[256], p1[300];
            CHECK(dump_game(&g_run, NULL, "prueba.iso", "build-test/volcados", d1, sizeof(d1), msg, sizeof(msg)));
            CHECK(dump_game(&g_run, NULL, "prueba.iso", "build-test/volcados", d2, sizeof(d2), msg, sizeof(msg)));
            CHECK(strcmp(d1, d2) != 0 && strstr(d1, "_sin_nombre__00000000_") != NULL);
            snprintf(p1, sizeof(p1), "%s/identificador.txt", d2);
            FILE *fi = fopen(p1, "r");
            char l1[128] = {0}, l2[128] = {0};
            CHECK(fi && fgets(l1, sizeof(l1), fi) && fgets(l2, sizeof(l2), fi) && !strncmp(l2, "Juego: (sin nombre)", 19));
            if (fi) {
                fclose(fi);
            }
            printf("  volcados: %s\n", d2);
            for (int i = 0; i < 2; i++) { /* 69 MB cada uno: no se quedan */
                static const char *const n[] = {"ram.bin", "paginas.bin", "identificador.txt", "estado.txt"};
                for (int j = 0; j < 4; j++) {
                    snprintf(p1, sizeof(p1), "%s/%s", i ? d2 : d1, n[j]);
                    remove(p1);
                }
                CHECK(rmdir(i ? d2 : d1) == 0);
            }
        }
        FILE *f = fopen("build-test/volcado/estado.txt", "r");
        CHECK(f != NULL);
        if (f) {
            char line[256];
            CHECK(fgets(line, sizeof(line), f) && !strncmp(line, "XboxNX volcado", 14));
            fclose(f);
        }
        f = fopen("build-test/volcado/ram.bin", "rb");
        CHECK(f && fseek(f, 0, SEEK_END) == 0 && ftell(f) == (long)VM_RAM_SIZE);
        if (f) {
            fclose(f);
        }
    }

    block_tests();
    seg_tests();
    curva_tests();
    sys_tests();

    vm_free(&vm);
    printf(g_fail ? "%d fallos\n" : "todo bien\n", g_fail);
    return g_fail ? 1 : 0;
}
