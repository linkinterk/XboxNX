/* parches.c: solo el juego y el código que son. SPDX-License-Identifier: GPL-3.0-or-later */
#include "parches.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

static Vm vm;
#define BASE 0x10000u
#define SPAN 0x40000u

/* La función de la carga: guarda, llama a la hora, resta, y compara con 16. */
static const uint8_t k_cod[22] = {0x51, 0x55, 0x56, 0x8B, 0xE9, 0xE8, 1, 2, 3, 4, 0x8B, 0x75, 0x18, 0x8B, 0xC8, 0x2B, 0xCE, 0x83, 0xF9, 0x10, 0x0F, 0x82};

static void imagen(uint32_t titulo)
{
    static uint8_t z[VM_PAGE];
    for (uint32_t i = 0; i < VM_PAGE; i++) {
        z[i] = (uint8_t)(i % 7 ? i * 31 : 0x51); /* muchos principios falsos */
    }
    for (uint32_t p = 0; p < SPAN; p += VM_PAGE) {
        if (p != 0x20000) { /* una página sin memoria en medio */
            CHECK(vm_write(&vm, BASE + p, z, VM_PAGE));
        }
    }
    vm_wr32(&vm, BASE + 0x118, BASE + 0x180);
    vm_wr32(&vm, BASE + 0x180 + 8, titulo);
}

int main(void)
{
    const uint32_t en[] = {BASE + 0x7CF0, BASE + 0x9000 - 5, BASE + 0x9000 - 20, BASE + SPAN - 22, BASE + 0x1000};
    CHECK(vm_init(&vm));
    CHECK(vm_alloc_at(&vm, BASE, 0x20000) && vm_alloc_at(&vm, BASE + 0x21000, SPAN - 0x21000));
    if (fails) {
        return 1;
    }
    for (unsigned i = 0; i < sizeof(en) / sizeof(en[0]); i++) {
        imagen(0x4D530051u);
        CHECK(vm_write(&vm, en[i], k_cod, sizeof(k_cod)));
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 1);
        uint8_t r[22];
        CHECK(vm_read(&vm, en[i], r, sizeof(r)) && r[19] == 2);
        r[19] = 0x10;
        CHECK(!memcmp(r, k_cod, sizeof(r))); /* nada más cambió */
        CHECK(strstr(parches_nota(), "Conker"));
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0); /* ya no es ese código */
    }
    { /* v0.20.42: la copia del inicio: el código nuevo, al final del encabezado, si está vacío */
        static const uint8_t cod[56] = {0x56, 0x57, 0x6A, 1, 0x8B, 0xF8, 0xE8, 9, 9, 9, 9, 0x83, 0xC4, 4, 0x8B, 0xF0, 0xE8, 0xFB, 0x0F, 0, 0,
                                        0x6A, 3, 0xE8, 0xF4, 0x1F, 0, 0, 0x50, 0xE8, 0xEE, 0x2F, 0, 0, 0x85, 0xC0, 0x75, 8,
                                        0xF7, 0x46, 8, 0x10, 0x41, 0, 0, 0xC3, 0xA1, 9, 9, 9, 9, 0x85, 0xC0, 0x75, 9, 0xE8};
        static const uint8_t cero[112];
        const uint32_t va = BASE + 0x5000, cv = BASE + 0x1000 - 112;
        uint8_t r[56], c[112];
        imagen(0x4D530051u);
        CHECK(vm_write(&vm, va, cod, sizeof(cod)));
        vm_wr32(&vm, BASE + 0x108, 0xE40);
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0 && strstr(parches_nota(), "no tiene dónde ir")); /* ocupado */
        CHECK(vm_read(&vm, va, r, sizeof(r)) && !memcmp(r, cod, sizeof(r)));
        CHECK(vm_write(&vm, cv, cero, sizeof(cero)));
        vm_wr32(&vm, BASE + 0x108, 0xFD0); /* el encabezado llega hasta ahí */
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0);
        vm_wr32(&vm, BASE + 0x108, 0xE40);
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 1);
        CHECK(vm_read(&vm, va, r, sizeof(r)) && va + 21 + vm_rd32(&vm, va + 17) == cv);
        memcpy(r + 17, cod + 17, 4);
        CHECK(!memcmp(r, cod, sizeof(r))); /* solo a dónde llama */
        CHECK(vm_read(&vm, cv, c, sizeof(c)) && c[0] == 0x53 && c[7] == 0xE8 && cv + 12 + vm_rd32(&vm, cv + 8) == va + 21 + 0xFFB);
        unsigned j = 0;
        for (unsigned i = 0; i + 5 < sizeof(c); i++) { /* con un botón: a donde sigue cuando el video se acaba */
            j += c[i] == 0xE9 && cv + i + 5 + vm_rd32(&vm, cv + i + 1) == va + 38 + 8 + 9;
        }
        CHECK(j == 1);
        imagen(0x4D530051u); /* si lo que sigue es otra cosa, no se toca */
        CHECK(vm_write(&vm, va, cod, sizeof(cod)) && vm_write(&vm, cv, cero, sizeof(cero)));
        vm_wr32(&vm, BASE + 0x108, 0xE40);
        *vm_host(&vm, va + 55) = 0x90;
        CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0);
    }
    /* otro juego; apagado; dos veces; ninguna */
    imagen(0x4D530064u);
    CHECK(vm_write(&vm, en[0], k_cod, sizeof(k_cod)) && parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0 && *vm_host(&vm, en[0] + 19) == 0x10);
    CHECK(!parches_nota()[0]);
    imagen(0x4D530051u);
    CHECK(vm_write(&vm, en[0], k_cod, sizeof(k_cod)));
    parches_on = false;
    CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0 && *vm_host(&vm, en[0] + 19) == 0x10 && strstr(parches_nota(), "apagado"));
    parches_on = true;
    CHECK(vm_write(&vm, en[1], k_cod, sizeof(k_cod)));
    CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0 && *vm_host(&vm, en[0] + 19) == 0x10 && *vm_host(&vm, en[1] + 19) == 0x10);
    CHECK(strstr(parches_nota(), "más de una vez"));
    imagen(0x4D530051u);
    CHECK(parches_aplicar(&vm, BASE, SPAN, 0x80014700u) == 0 && strstr(parches_nota(), "no está"));
    printf(fails ? "parches: %d fallas\n" : "parches: todo bien\n", fails);
    return fails != 0;
}
