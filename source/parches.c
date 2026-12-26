/* Cambios chicos al código de un juego, ya cargado en memoria (v0.20.27).
 * La ISO no se toca. SPDX-License-Identifier: GPL-3.0-or-later */
#include "parches.h"
#include <stdio.h>
#include <string.h>

bool parches_on = true;
static char g_nota[160];
const char *parches_nota(void) { return g_nota; }

typedef struct Parche {
    uint32_t titulo;
    const char *que;
    uint8_t pat[32], mask[32]; /* mask 0: cualquier byte */
    unsigned n, off;           /* lo que mide, y qué byte cambia */
    uint8_t de, a;
} Parche;

/* Conker: la función que avanza la carga de un nivel mira la hora y, si no
 * pasaron 16 ms desde la última vez, no hace nada. Cargando, el juego la llama
 * en un bucle, y un nivel son más de 200 pasos: 3.4 s aunque leer y
 * descomprimir tarde mucho menos. Con 2 ms, cada vuelta del bucle avanza.
 * Jugando se llama una vez por cuadro (33 ms): ahí no cambia nada. */
static const Parche k_parches[] = {
    {0x4D530051u, "Conker: la carga avanza cada 2 ms en vez de cada 16",
     {0x51, 0x55, 0x56, 0x8B, 0xE9, 0xE8, 0, 0, 0, 0, 0x8B, 0x75, 0x18, 0x8B, 0xC8, 0x2B, 0xCE, 0x83, 0xF9, 0x10, 0x0F, 0x82},
     {1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
     22, 19, 0x10, 0x02},
};

static bool igual(const uint8_t *b, const Parche *p)
{
    for (unsigned i = 0; i < p->n; i++) {
        if (p->mask[i] && b[i] != p->pat[i]) {
            return false;
        }
    }
    return true;
}

/* Dónde está el código, o 0; *veces: cuántas (hasta 2). */
static uint32_t buscar(Vm *vm, uint32_t base, uint32_t span, const Parche *p, unsigned *veces)
{
    static uint8_t b[VM_PAGE + 32];
    uint32_t va = 0;
    *veces = 0;
    for (uint32_t pg = base & ~(VM_PAGE - 1); pg - base < span || pg < base; pg += VM_PAGE) {
        if (!vm_host(vm, pg)) {
            continue;
        }
        /* con el principio de la siguiente: puede quedar entre dos páginas */
        uint32_t n = VM_PAGE;
        if (!vm_read(vm, pg, b, n)) {
            continue;
        }
        if (vm_host(vm, pg + VM_PAGE) && vm_read(vm, pg + VM_PAGE, b + n, p->n - 1)) {
            n += p->n - 1;
        }
        for (uint32_t i = 0; i + p->n <= n; i++) {
            const uint8_t *h = memchr(b + i, p->pat[0], n - p->n + 1 - i);
            if (!h) {
                break;
            }
            i = (uint32_t)(h - b);
            if (igual(h, p)) {
                if (++*veces > 1) {
                    return 0;
                }
                va = pg + i;
            }
        }
    }
    return va;
}

unsigned parches_aplicar(Vm *vm, uint32_t base, uint32_t span)
{
    g_nota[0] = 0;
    uint32_t cert = vm_host(vm, base + 0x118) ? vm_rd32(vm, base + 0x118) : 0;
    uint32_t titulo = cert && vm_host(vm, cert + 8) ? vm_rd32(vm, cert + 8) : 0;
    unsigned hechos = 0;
    for (unsigned i = 0; i < sizeof(k_parches) / sizeof(k_parches[0]); i++) {
        const Parche *p = &k_parches[i];
        if (p->titulo != titulo) {
            continue;
        }
        if (!parches_on) {
            snprintf(g_nota, sizeof(g_nota), "%s: apagado (sin_parches.txt)", p->que);
            continue;
        }
        unsigned veces;
        uint32_t va = buscar(vm, base, span, p, &veces);
        uint8_t *h = va ? vm_host(vm, va + p->off) : NULL;
        if (h && *h == p->de) {
            *h = p->a;
            hechos++;
            snprintf(g_nota, sizeof(g_nota), "%s (en %08X)", p->que, (unsigned)va);
        } else {
            snprintf(g_nota, sizeof(g_nota), "%s: no se pudo, ese código %s", p->que, veces > 1 ? "está más de una vez" : "no está");
        }
    }
    return hechos;
}
