/* XboxNX — funciones que devuelven su resultado en los flags (como la de acos y
 * asin: compara, ret, y el que llama lee ZF). El JIT las anota; con más de 256 las
 * que seguían se daban por muertas (v0.20.53). Miles, cada una con su llamada, y
 * antes de cada una unos flags guardados que dicen lo contrario. */
#include <stdio.h>
#include <string.h>
#include "cpu.h"
#define N 6000u
#define COD 0x100000u
#define FUN 0x400000u
#define PILA 0x800000u
static uint8_t g_cod[N * 32 + 64];
#define B(x) (g_cod[n++] = (uint8_t)(x))
#define D(x) do { uint32_t v_ = (x); memcpy(g_cod + n, &v_, 4), n += 4; } while (0)
int main(void)
{
    static Vm vm;
    static Cpu c;
    unsigned n = 0, bien = 0;
    if (!vm_init(&vm) || !vm_alloc_at(&vm, COD, sizeof(g_cod) + 4096) || !vm_alloc_at(&vm, FUN, N * 16 + 4096) || !vm_alloc_at(&vm, PILA, 4096)) {
        return 1;
    }
    for (unsigned i = 0; i < N; i++) {
        uint8_t f[16] = {0x3B, 0xC1, 0x74, 0x01, 0xC3, 0xC3}; /* cmp eax, ecx; je +1; ret; ret */
        vm_write(&vm, FUN + i * 16, f, sizeof(f));
        unsigned igual = i * 7 % 3 == 0;
        bien += igual;
        B(0xB8); D(igual);                       /* mov eax, ¿iguales? */
        B(0x3B), B(igual ? 0xD3 : 0xD2);         /* cmp edx, ebx / cmp edx, edx: los de antes, al revés */
        B(0x9C), B(0x9D);                        /* pushfd; popfd: quedan guardados */
        B(0xE8); D(FUN + i * 16 - (COD + n + 4)); /* call */
        B(0x75), B(0x01);                        /* jne +1 */
        B(0x46);                                 /* inc esi */
    }
    B(0xF4);
    vm_write(&vm, COD, g_cod, n);
    int mal = 0;
    for (int modo = 0; modo < 3; modo++) {
        cpu_init(&c, &vm);
        c.use_blocks = modo > 0;
        c.jit_hot = modo > 1;
        for (int v = 0; v < 3; v++) { /* la segunda y la tercera, con lo ya traducido */
            c.eip = COD, c.r[4] = PILA + 0x800, c.r[6] = 0, c.r[1] = 1, c.r[2] = 5, c.r[3] = 6;
            c.stop = CPU_RUNNING;
            CpuStop st = CPU_LIMIT;
            for (int k = 0; k < 1000 && st == CPU_LIMIT; k++) {
                st = cpu_run(&c, 100000);
            }
            if (st != CPU_HLT || c.r[6] != bien) {
                printf("FALLO modo %d vuelta %d: para %d, %u de %u\n", modo, v, st, (unsigned)c.r[6], bien);
                mal++;
            }
        }
    }
    printf("funciones que devuelven flags: %u, %s\n", N, mal ? "MAL" : "todo bien");
    return mal != 0;
}
