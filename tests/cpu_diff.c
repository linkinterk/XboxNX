/*
 * XboxNX — conductor de pruebas del intérprete para tests/cpu_diff.py.
 *
 * Lee casos por stdin, uno por línea:
 *   <código hex> <8 registros> <eflags> <memoria hex 256 bytes> <pila hex 32 bytes en ESP0-16>
 * Ejecuta UNA instrucción en 0x1000 con la memoria en 0x100000 (o, con una
 * "m" al final de la línea, todas las del código: las pruebas de coma
 * flotante de tests/fp_diff.py) y escribe:
 *   <stop> <eip> <8 registros> <eflags> <memoria hex>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../source/cpu.h"

#define CODE_VA 0x1000u
#define MEM_VA  0x100000u
#define MEM_LEN 256u
#define STACK_VA 0x200000u

static int hexval(char ch)
{
    return ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10;
}

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (s[0] && s[1] && n < cap) {
        out[n++] = (uint8_t)(hexval(s[0]) << 4 | hexval(s[1]));
        s += 2;
    }
    return n;
}

int main(void)
{
    static Vm vm;
    /* v0.20.76: CPU_CRUZA=k: el código, a k bytes del final de su página (sigue en la otra) */
    const uint32_t code_va = CODE_VA + (getenv("CPU_CRUZA") ? 0x1000u - (uint32_t)atoi(getenv("CPU_CRUZA")) : 0);
    if (!vm_init(&vm) || !vm_alloc_at(&vm, CODE_VA, 0x2000) || !vm_alloc_at(&vm, MEM_VA, 0x2000) ||
        !vm_alloc_at(&vm, STACK_VA - 0x1000, 0x2000)) {
        return 1;
    }
    /* v0.20.13: la referencia (Unicorn) no tiene la RAM en 0xF0000000; aquí
     * tampoco, o un bt con un desplazamiento al azar que cae ahí parece un
     * error (la prueba de la ventana está en kernel_test.c) */
    for (uint32_t v = VM_WC_BASE >> 12; v < VM_WC_END >> 12; v++) {
        vm.pt[v] = 0;
        if (vm.fslow) {
            vm.fslow[v] = VM_FS_RD | VM_FS_WR | VM_FS_RD2 | VM_FS_WR2;
        }
    }
    static char line[8192], code_hex[512], mem_hex[1024], stk_hex[128], multi[8];
    while (fgets(line, sizeof(line), stdin)) {
        unsigned r[9];
        multi[0] = 0;
        if (sscanf(line, "%511s %x %x %x %x %x %x %x %x %x %1023s %127s %7s", code_hex, &r[0], &r[1], &r[2], &r[3],
                   &r[4], &r[5], &r[6], &r[7], &r[8], mem_hex, stk_hex, multi) < 12) {
            continue;
        }
        uint8_t code[256] = {0}, mem[MEM_LEN];
        size_t n = unhex(code_hex, code, sizeof(code));
        unhex(mem_hex, mem, MEM_LEN);
        static uint8_t fill[0x2000];
        memset(fill, 0x90, sizeof(fill));
        vm_write(&vm, CODE_VA, fill, sizeof(fill));
        vm_write(&vm, code_va, code, n);
        /* v0.18.87: la página entera igual en cada caso (los operandos de
         * dirección fija leen fuera de MEM_LEN: antes quedaba lo del caso anterior) */
        /* v0.18.88: dos páginas (con la memoria plana, cruzar a una sin mapear
         * no se mira: en el Xbox también es un fallo) */
        static uint8_t page[0x2000]; /* ceros, como la de Unicorn */
        vm_write(&vm, MEM_VA, page, sizeof(page));
        vm_write(&vm, MEM_VA, mem, MEM_LEN);
        static uint8_t zero[0x2000];
        vm_write(&vm, STACK_VA - 0x1000, zero, sizeof(zero));
        uint8_t stk_in[32];
        unhex(stk_hex, stk_in, sizeof(stk_in));
        vm_write(&vm, STACK_VA - 16, stk_in, sizeof(stk_in));
        Cpu c;
        cpu_init(&c, &vm);
        for (int i = 0; i < 8; i++) {
            c.r[i] = r[i];
        }
        c.flags = r[8];
        c.eip = code_va;
        /* CPU_BLOQUES=1: por los bloques decodificados (cpu_run de a una) */
        static void *blocks;
        c.use_blocks = getenv("CPU_BLOQUES") != NULL;
        c.jit_hot = getenv("CPU_JIT") != NULL; /* JIT (solo ARM64): traducir a la primera */
        c.blocks = blocks;
        /* CPU_BLOQUES_N=k: las k instrucciones de una vez (dentro de un bloque) */
        const char *nk = getenv("CPU_BLOQUES_N");
        CpuStop st = c.use_blocks ? cpu_run(&c, nk && multi[0] == 'm' ? (uint64_t)atoi(nk) : 1) : cpu_step(&c);
        if (st == CPU_LIMIT) {
            st = CPU_RUNNING;
        }
        for (int steps = 0; multi[0] == 'm' && st == CPU_RUNNING && c.eip != code_va + n && steps < 256; steps++) {
            st = c.use_blocks ? cpu_run(&c, 1) : cpu_step(&c);
            if (st == CPU_LIMIT) {
                st = CPU_RUNNING;
            }
        }
        blocks = c.blocks;
        vm_read(&vm, MEM_VA, mem, MEM_LEN);
        printf("%d %x", (int)st, c.eip);
        for (int i = 0; i < 8; i++) {
            printf(" %x", c.r[i]);
        }
        printf(" %x ", c.flags);
        for (unsigned i = 0; i < MEM_LEN; i++) {
            printf("%02x", mem[i]);
        }
        /* la pila cerca de ESP inicial */
        uint8_t stk[32];
        vm_read(&vm, STACK_VA - 16, stk, sizeof(stk));
        printf(" ");
        for (unsigned i = 0; i < sizeof(stk); i++) {
            printf("%02x", stk[i]);
        }
        if (getenv("CPU_DIFF_XMM")) { /* v0.18.80: también los xmm y mm (block_seq) */
            const uint8_t *x = (const uint8_t *)&c.fp.xmm, *m = (const uint8_t *)&c.fp.mm;
            printf(" ");
            for (unsigned i = 0; i < sizeof(c.fp.xmm); i++) {
                printf("%02x", x[i]);
            }
            printf(" ");
            for (unsigned i = 0; i < sizeof(c.fp.mm); i++) {
                printf("%02x", m[i]);
            }
        }
        printf("\n");
        fflush(stdout);
    }
    vm_free(&vm);
    return 0;
}
