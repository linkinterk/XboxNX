/* XboxNX v0.20.56 — ¿están todas las instrucciones del Pentium III? Cada código de
 * una y dos bytes, con sus 8 variantes de modrm, en memoria y con registros: las que
 * el intérprete no conoce tienen que ser justo las que ese procesador tampoco (o las
 * pocas de la lista, que un juego no usa). SPDX-License-Identifier: GPL-3.0-or-later
 * gcc -std=gnu11 -O1 -Isource -o cpu_todas tests/cpu_todas.c source/cpu.c source/vm.c -lm */
#include <stdio.h>
#include <string.h>
#include "cpu.h"
static Vm vm;
static Cpu c;
#define COD 0x100000u
static bool falta(const uint8_t *b, unsigned n)
{
    uint8_t t[32] = {0};
    memcpy(t, b, n);
    vm_write(&vm, COD, t, sizeof(t));
    cpu_init(&c, &vm);
    c.use_blocks = false;
    for (int i = 0; i < 8; i++) {
        c.r[i] = i == 1 ? 1 : 0x200800;
    }
    c.eip = COD;
    c.stop = CPU_RUNNING;
    return cpu_run(&c, 1) == CPU_UNIMPL;
}
/* las que no existen en un Pentium III, o no están documentadas (8 bits: en memoria /0-/7; otros 8: con registros) */
static unsigned no_hay(bool dos, unsigned o)
{
    if (!dos) {
        switch (o) {
        case 0x62: return 0xFFFF;                 /* bound: con estos registros se sale de sus límites */
        case 0x8D: case 0xC4: case 0xC5: return 0xFF00;
        case 0x63: /* arpl */
        case 0x6C: case 0x6D: case 0x6E: case 0x6F: /* puertos en serie: ningún juego */
        case 0x9A: case 0xEA: /* a otro segmento */
        case 0xCD: case 0xF1: return 0xFFFF;
        case 0xD4: return 0x0001;                 /* entre cero */
        case 0xD9: return 0x0C02;
        case 0xDA: return 0xD000;
        case 0xDB: return 0xC052;
        case 0xDD: return 0xC222;
        case 0xDE: return 0x0400;
        case 0xDF: return 0x9E02;
        case 0xFE: return 0xFCFC;
        case 0xFF: return 0xA8A8;
        default: return 0;
        }
    }
    switch (o) {
    case 0x00: return 0xC0C0;
    case 0x01: return 0xAF20;
    case 0x71: case 0x72: return 0xABFF;
    case 0x73: return 0xBBFF;
    case 0xAE: return 0x1FF0;
    case 0xB2: case 0xB4: case 0xB5: return 0xFF00;
    case 0xBA: return 0x0F0F;
    case 0xC7: return 0xFFFD;
    case 0xF7: return 0x00FF;
    default: break;
    }
    static const uint8_t sse2[] = {0x04, 0x05, 0x07, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x34, 0x35, 0x5A, 0x5B, 0x6C, 0x6D, 0x78, 0x79,
                                   0x7A, 0x7B, 0x7C, 0x7D, 0xA6, 0xA7, 0xAA, 0xB8, 0xB9, 0xC3, 0xD0, 0xD4, 0xD6, 0xE6, 0xF0, 0xF4, 0xFB, 0xFF};
    return memchr(sse2, (int)o, sizeof(sse2)) || (o >= 0x19 && o <= 0x1E) || (o >= 0x24 && o <= 0x27) || (o >= 0x36 && o <= 0x3F) ? 0xFFFF : 0;
}
int main(void)
{
    static const uint8_t pref[] = {0x0F, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0, 0xF2, 0xF3};
    if (!vm_init(&vm) || !vm_alloc_at(&vm, COD, 8192) || !vm_alloc_at(&vm, 0x200000, 65536)) {
        return 1;
    }
    unsigned mal = 0, hay = 0;
    for (int dos = 0; dos < 2; dos++) {
        for (unsigned o = 0; o < 256; o++) {
            if (!dos && memchr(pref, (int)o, sizeof(pref))) {
                continue;
            }
            unsigned f = 0;
            for (unsigned k = 0; k < 16; k++) {
                uint8_t b[3];
                unsigned n = 0;
                if (dos) {
                    b[n++] = 0x0F;
                }
                b[n++] = (uint8_t)o;
                b[n++] = (uint8_t)((k & 7) << 3 | (k & 8 ? 0xC1 : 0));
                f |= (unsigned)falta(b, n) << k;
            }
            hay += (unsigned)__builtin_popcount(~f & 0xFFFF);
            if (f & ~no_hay(dos, o)) {
                printf("FALTA %s%02X: %04X\n", dos ? "0F " : "", o, f & ~no_hay(dos, o));
                mal++;
            }
        }
    }
    const uint8_t dbg[] = {0xCD, 0x2D, 0xCC, 0x90};
    falta(dbg, sizeof(dbg));
    if (c.eip != COD + 3) {
        printf("FALTA int 2D\n");
        mal++;
    }
    printf("instrucciones del Pentium III: %u formas, %s\n", hay, mal ? "MAL" : "todo bien");
    return mal != 0;
}
