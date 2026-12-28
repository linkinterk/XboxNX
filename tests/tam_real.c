/* v0.20.50: cuánto ocupa traducido el código de un juego, siguiendo todo lo que
 * se alcanza desde el principio de cada función, como al correr (con las partes
 * que se repiten en varios bloques). Con una captura de la RAM.
 * Uso: tam_real ram.bin VA LARGO DESDE_RAM [cada cuántas funciones] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../source/cpu.h"

size_t cpu_test_jit(Cpu *c, uint32_t eip, unsigned *ninsn, size_t *code_bytes);
unsigned cpu_test_succ(Cpu *c, uint32_t eip, uint32_t *out);

int main(int argc, char **argv)
{
    if (argc < 5) {
        return 2;
    }
    uint32_t va = strtoul(argv[2], NULL, 0), len = strtoul(argv[3], NULL, 0), off = strtoul(argv[4], NULL, 0);
    unsigned cada = argc > 5 ? (unsigned)atoi(argv[5]) : 1;
    FILE *f = fopen(argv[1], "rb");
    uint8_t *t = malloc(len);
    if (!f || !t || fseek(f, (long)off, SEEK_SET) || fread(t, 1, len, f) != len) {
        return 1;
    }
    fclose(f);
    static Vm vm;
    static Cpu c;
    uint32_t p0 = va & ~0xFFFu, pn = ((va + len + 0xFFF) & ~0xFFFu) - p0;
    if (!vm_init(&vm) || !vm_alloc_at(&vm, p0, pn)) {
        return 1;
    }
    for (uint32_t i = 0; i < len; i++) {
        *vm_host(&vm, va + i) = t[i];
    }
    cpu_init(&c, &vm);
    c.use_blocks = true;
    c.jit_hot = 1;
    c.fpu_cw = 0x027F;
    uint8_t *visto = calloc(1, len), *ins = calloc(1, len);
    uint32_t *cola = malloc(sizeof(uint32_t) * (len + 100));
    uint32_t nq = 0, nf = 0;
    /* funciones: tras CC o C3, alineadas a 16 */
    for (uint32_t i = 16; i + 16 < len; i += 16) {
        if ((t[i - 1] == 0xCC || t[i - 1] == 0x90 || t[i - 1] == 0xC3) && t[i] != 0xCC && t[i] != 0x90 && t[i] != 0) {
            if (nf++ % cada == 0) {
                cola[nq++] = i;
                visto[i] = 1;
            }
        }
    }
    unsigned long long code = 0, insns = 0, blocks = 0, unicas = 0;
    for (uint32_t q = 0; q < nq; q++) {
        uint32_t eip = va + cola[q];
        unsigned ni = 0;
        size_t cb = 0;
        if (!cpu_test_jit(&c, eip, &ni, &cb)) {
            continue;
        }
        code += cb;
        insns += ni;
        blocks++;
        uint32_t s[80];
        unsigned k = cpu_test_succ(&c, eip, s);
        for (unsigned i = 0; i < k; i++) {
            uint32_t d = s[i] - va;
            if (d < len && !visto[d]) {
                visto[d] = 1;
                cola[nq++] = d;
            }
        }
        (void)ins;
    }
    (void)unicas;
    printf("%u funciones, %llu bloques, %llu instrucciones (%.1f por bloque), código %.2f MB (%.0f por bloque, %.1f por instrucción; %.2f por byte del juego)\n",
           (nf + cada - 1) / cada, blocks, insns, (double)insns / (double)blocks, (double)code / 1048576.0, (double)code / (double)blocks,
           (double)code / (double)insns, (double)code / (double)len);
    return 0;
}
