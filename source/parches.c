/* Cambios chicos al código de un juego, ya cargado en memoria (v0.20.27).
 * La ISO no se toca. SPDX-License-Identifier: GPL-3.0-or-later */
#include "parches.h"
#include "kernel.h"
#include <stdio.h>
#include <string.h>

bool parches_on = true;
static char g_nota[320];
const char *parches_nota(void) { return g_nota; }

#define PAT_MAX 40
typedef struct Parche {
    uint32_t titulo;
    const char *que;
    uint8_t pat[PAT_MAX], mask[PAT_MAX]; /* mask 0: cualquier byte */
    unsigned n, off;           /* lo que mide, y qué byte cambia */
    uint8_t de, a;
    unsigned (*cueva)(Vm *vm, uint32_t base, uint32_t va, uint32_t tick); /* v0.20.42: en vez de un byte, código aparte; 0: no se pudo */
} Parche;

/* v0.20.42. Conker, el video del inicio: mientras corre, el juego copia al
 * disco duro lo que usa el menú (unos 130 MB), y hasta que no termina no hace
 * caso a los botones. Copia un pedazo de 128 KB por cuadro: un millar de
 * cuadros. En la consola pasa la primera vez, y cada vez que otros juegos le
 * quitaron su partición de caché. Su función de carga se puede llamar las veces
 * que haga falta (el propio juego lo hace en un bucle cuando espera algo): aquí,
 * mientras quede algo por copiar, se llama durante 8 ms de cada cuadro, durmiendo
 * de a 1 ms entre una y otra, que es cuando la tarjeta trabaja.
 * v0.20.44: y si se aprieta un botón antes de que termine, se sigue por donde
 * sigue el juego cuando el video se acaba solo: carga el menú con su barra, que
 * espera lo que falte. (Saltarlo de una vez no: el menú saldría sin sus sonidos.)
 * va: push esi / push edi / push 1 / mov edi, eax / call botones / add esp, 4 /
 * mov esi, eax / call CARGAR / push 3 / call GESTOR / push eax / call FALTA /
 * test eax, eax / jne SIGUE (sin mirar los botones) / test [esi + 8], BOTONES ...
 * SIGUE: mov eax, [video] / test eax, eax / jne (sigue el video) / ACABA...
 * El código nuevo va al final de la página del encabezado, que está vacío, y se
 * le llama en lugar de a CARGAR. */
#define CUEVA_N 112u
#define ORD_KeDelayExecutionThread 99u
static uint32_t destino(Vm *vm, uint32_t call) { return call + 5 + vm_rd32(vm, call + 1); }
static unsigned cueva_copia(Vm *vm, uint32_t base, uint32_t va, uint32_t tick)
{
    const uint32_t cargar = destino(vm, va + 16), gestor = destino(vm, va + 23), falta = destino(vm, va + 29);
    const uint32_t enc = vm_rd32(vm, base + 0x108), cv = base + ((enc + VM_PAGE - 1) & ~(VM_PAGE - 1)) - CUEVA_N;
    uint8_t c[CUEVA_N] = {0}, v[CUEVA_N];
    if (!tick || !enc || cv < base + enc || !vm_read(vm, cv, v, CUEVA_N) || memcmp(c, v, CUEVA_N) || !vm_host(vm, cargar) ||
        !vm_host(vm, gestor) || !vm_host(vm, falta)) {
        return 0;
    }
    uint8_t s[9], q[10]; /* desde el jne: a dónde, y los botones; y lo que hay allá */
    if (!vm_read(vm, va + 36, s, sizeof(s)) || s[2] != 0xF7 || s[3] != 0x46 || s[4] != 0x08 || s[1] > 0x7F ||
        !vm_read(vm, va + 38 + s[1], q, sizeof(q)) || q[0] != 0xA1 || q[5] != 0x85 || q[6] != 0xC0 || q[7] != 0x75 || q[9] != 0xE8) {
        return 0;
    }
    const uint32_t acaba = va + 38 + s[1] + 9;
    unsigned n = 0;
#define B1(x) (c[n++] = (uint8_t)(x))
#define B4(x) do { uint32_t x_ = (x); memcpy(c + n, &x_, 4); n += 4; } while (0)
#define CALL(d) do { B1(0xE8); B4((d) - (cv + n + 4)); } while (0)
    B1(0x53);                                 /* push ebx */
    B1(0x8B), B1(0x1D); B4(tick);             /* mov ebx, [KeTickCount] */
    const unsigned otra = n;
    CALL(cargar);
    B1(0x6A), B1(3);                          /* push 3 */
    CALL(gestor);
    B1(0x50);                                 /* push eax */
    CALL(falta);
    B1(0x85), B1(0xC0);                       /* test eax, eax */
    B1(0x74); const unsigned s1 = n; B1(0);   /* jz fin */
    B1(0xA1); B4(tick);                       /* mov eax, [KeTickCount] */
    B1(0x2B), B1(0xC3);                       /* sub eax, ebx */
    B1(0x83), B1(0xF8), B1(8);                /* cmp eax, 8 */
    B1(0x73); const unsigned s2 = n; B1(0);   /* jae tope */
    B1(0x68); B4(cv + CUEVA_N - 8);           /* push &(-1 ms) */
    B1(0x6A), B1(0);                          /* push 0: no alertable */
    B1(0x6A), B1(1);                          /* push UserMode */
    B1(0xB8); B4(K_VA + K_TRAMPS + ORD_KeDelayExecutionThread * 8u);
    B1(0xFF), B1(0xD0);                       /* call eax */
    B1(0xEB); const unsigned s3 = n; B1(0);   /* jmp otra */
    c[s1] = (uint8_t)(n - (s1 + 1)), c[s3] = (uint8_t)(otra - (s3 + 1));
    B1(0x5B), B1(0xC3);                       /* fin: pop ebx / ret */
    c[s2] = (uint8_t)(n - (s2 + 1));
    B1(0x5B);                                 /* tope: pop ebx */
    for (unsigned i = 2; i < 9; i++) {
        B1(s[i]);                             /* test dword [esi + 8], BOTONES */
    }
    B1(0x75), B1(1), B1(0xC3);                /* jne / ret: nadie apretó */
    B1(0x83), B1(0xC4), B1(4);                /* add esp, 4: no vuelve ahí */
    B1(0xE9); B4(acaba - (cv + n + 4));       /* jmp ACABA */
#undef B1
#undef B4
#undef CALL
    _Static_assert(CUEVA_N < 128, "saltos cortos");
    if (n > CUEVA_N - 8) {
        return 0;
    }
    static const int32_t ms[2] = {-10000, -1};
    memcpy(c + CUEVA_N - 8, ms, 8);
    return vm_write(vm, cv, c, CUEVA_N) && vm_wr32(vm, va + 17, cv - (va + 21)) ? 1 : 0;
}

/* Conker: la función que avanza la carga de un nivel mira la hora y, si no
 * pasaron 16 ms desde la última vez, no hace nada. Cargando, el juego la llama
 * en un bucle, y un nivel son más de 200 pasos: 3.4 s aunque leer y
 * descomprimir tarde mucho menos. Con 2 ms, cada vuelta del bucle avanza.
 * Jugando se llama una vez por cuadro (33 ms): ahí no cambia nada. */
static const Parche k_parches[] = {
    {0x4D530051u, "Conker: la carga avanza cada 2 ms en vez de cada 16",
     {0x51, 0x55, 0x56, 0x8B, 0xE9, 0xE8, 0, 0, 0, 0, 0x8B, 0x75, 0x18, 0x8B, 0xC8, 0x2B, 0xCE, 0x83, 0xF9, 0x10, 0x0F, 0x82},
     {1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
     22, 19, 0x10, 0x02, NULL},
    {0x4D530051u, "Conker: el video del inicio se puede saltar mientras copia",
     {0x56, 0x57, 0x6A, 0x01, 0x8B, 0xF8, 0xE8, 0, 0, 0, 0, 0x83, 0xC4, 0x04, 0x8B, 0xF0, 0xE8, 0, 0, 0, 0, 0x6A, 0x03,
      0xE8, 0, 0, 0, 0, 0x50, 0xE8, 0, 0, 0, 0, 0x85, 0xC0, 0x75},
     {1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1},
     37, 16, 0xE8, 0, cueva_copia},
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
    static uint8_t b[VM_PAGE + PAT_MAX];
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

unsigned parches_aplicar(Vm *vm, uint32_t base, uint32_t span, uint32_t tick)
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
        size_t l = strlen(g_nota);
        char *nota = g_nota + l;
        const char *sep = l ? " · " : "";
        if (!parches_on) {
            snprintf(nota, sizeof(g_nota) - l, "%s%s: apagado (sin_parches.txt)", sep, p->que);
            continue;
        }
        unsigned veces;
        uint32_t va = buscar(vm, base, span, p, &veces);
        uint8_t *h = va ? vm_host(vm, va + p->off) : NULL;
        bool ok = h && *h == p->de;
        if (ok && p->cueva) {
            ok = p->cueva(vm, base, va, tick) != 0;
        } else if (ok) {
            *h = p->a;
        }
        if (ok) {
            hechos++;
            snprintf(nota, sizeof(g_nota) - l, "%s%s (en %08X)", sep, p->que, (unsigned)va);
        } else {
            snprintf(nota, sizeof(g_nota) - l, "%s%s: no se pudo, ese código %s", sep, p->que,
                     veces > 1 ? "está más de una vez" : va ? "no tiene dónde ir" : "no está");
        }
    }
    return hechos;
}
