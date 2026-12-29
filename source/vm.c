/*
 * XboxNX — memoria del Xbox.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* memfd_create */
#endif
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SWITCH__)
#include <malloc.h>
#include <switch.h>
#elif defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

#define VPAGES (1u << 20)                 /* 4 GB / 4 KB */
#define PPAGES (VM_RAM_SIZE / VM_PAGE)    /* 16384 */

static void *alloc_aligned(size_t align, size_t size)
{
    void *p = NULL;
#if defined(__SWITCH__)
    p = aligned_alloc(align, size);
#else
    if (posix_memalign(&p, align, size) != 0) {
        p = NULL;
    }
#endif
    return p;
}

#include "vm_flat.inc"

void vm_set_code(Vm *vm, uint32_t p)
{
    vm->code[p] = 1;
    if (vm->fslow) {
        vm_flat_code_changed(vm, p);
    }
}

bool vm_init(Vm *vm)
{
    memset(vm, 0, sizeof(*vm));
    bool want_flat = !getenv("VM_SIN_PLANA");
    if (!want_flat) {
        snprintf(vm->flat_why, sizeof(vm->flat_why), "apagada (sin_fastmem.txt)");
    }
    if (!plat_init(vm, want_flat) || !vm->ram) {
        plat_fini(vm);
        memset(vm, 0, sizeof(*vm));
        return false;
    }
    vm->pt = calloc(VPAGES, sizeof(uint32_t));
    vm->used = calloc(PPAGES, 1);
    vm->fija = calloc(PPAGES, 1);
    vm->code = calloc(PPAGES, 1);
    vm->gen = calloc(PPAGES, sizeof(uint32_t));
    vm->cbits = calloc(PPAGES, sizeof(uint8_t *));
    vm->vgen = calloc(VPAGES, sizeof(uint32_t));
    vm->rev = calloc(PPAGES, sizeof(uint32_t));
    if (!vm->vgen || !vm->rev || !vm->ram || !vm->pt || !vm->used || !vm->fija || !vm->code || !vm->gen || !vm->cbits) {
        vm_free(vm);
        return false;
    }
    memset(vm->ram, 0, VM_RAM_SIZE);
    /* El espejo de toda la RAM física en 0x80000000. */
    for (uint32_t p = 0; p < PPAGES; p++) {
        vm->pt[(VM_MIRROR_BASE / VM_PAGE) + p] = p + 1;
        vm->pt[(VM_WC_BASE / VM_PAGE) + p] = p + 1; /* v0.20.13 */
    }
    if (vm->flat) {
        vm->fslow = malloc(VPAGES);
        vm->inflat = calloc(VPAGES, 1);
        if (!vm->fslow || !vm->inflat) {
            vm_free(vm);
            return false;
        }
        memset(vm->fslow, VM_FS_RD | VM_FS_WR | VM_FS_RD2 | VM_FS_WR2, VPAGES);
        for (uint32_t p = 0; p < PPAGES; p++) { /* el espejo ya está en la ventana */
            vm->inflat[(VM_MIRROR_BASE / VM_PAGE) + p] = 1;
            fs_page(vm, (VM_MIRROR_BASE / VM_PAGE) + p);
        }
        /* si no se puede ver otra vez, queda por la tabla de páginas (sin
         * contar en flat_fails: apagaría la memoria plana entera) */
        if (plat_map(vm, VM_WC_BASE, 0, VM_RAM_SIZE)) {
            if (add_run(vm, VM_WC_BASE, 0, VM_RAM_SIZE)) {
                for (uint32_t p = 0; p < PPAGES; p++) {
                    vm->inflat[(VM_WC_BASE / VM_PAGE) + p] = 1;
                    fs_page(vm, (VM_WC_BASE / VM_PAGE) + p);
                }
            } else {
                plat_unmap(vm, VM_WC_BASE, 0, VM_RAM_SIZE);
            }
        }
    }
    /* La página 0 física queda reservada (nadie debería recibirla). */
    vm->used[0] = 1;
    vm->pages_used = 1;
    vm->next_free = PPAGES - 1;
    return true;
}

void vm_free(Vm *vm)
{
    if (vm->flat) {
        for (unsigned i = 0; i < vm->nruns; i++) {
            plat_unmap(vm, vm->runs[i].va, vm->runs[i].pa, vm->runs[i].len);
        }
    }
    plat_fini(vm);
    free(vm->runs);
    free(vm->fslow);
    free(vm->inflat);
    free(vm->rev);
    free(vm->pt);
    free(vm->used);
    free(vm->fija);
    free(vm->code);
    free(vm->gen);
    free(vm->vgen);
    if (vm->cbits) {
        for (uint32_t p = 0; p < PPAGES; p++) {
            free(vm->cbits[p]);
        }
        free(vm->cbits);
    }
    memset(vm, 0, sizeof(*vm));
}

void vm_mark_code(Vm *vm, uint32_t p, uint32_t off, uint32_t end)
{
    if (!vm->cbits) {
        return;
    }
    if (!vm->cbits[p]) {
        vm->cbits[p] = calloc(512, 1);
        if (!vm->cbits[p]) {
            return; /* sin el mapa: cualquier escritura en la página cuenta */
        }
    }
    for (uint32_t i = off; i < end && i < 4096; i++) {
        vm->cbits[p][i >> 3] |= (uint8_t)(1u << (i & 7));
    }
}

bool vm_claim_phys(Vm *vm, uint32_t pa, uint32_t len)
{
    if (pa % VM_PAGE || (uint64_t)pa + len > VM_RAM_SIZE) {
        return false;
    }
    uint32_t first = pa / VM_PAGE, n = (len + VM_PAGE - 1) / VM_PAGE;
    for (uint32_t i = 0; i < n; i++) {
        if (vm->used[first + i]) {
            return false;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        vm->used[first + i] = 1;
    }
    vm->pages_used += n;
    return true;
}

/* La memoria virtual toma las páginas libres más altas (como hakuX): los
 * bloques contiguos y los que los juegos ponen en direcciones fijas abajo
 * (Halo, desde 0x61000) quedan libres. */
static uint32_t take_page(Vm *vm)
{
    for (uint32_t i = 0; i < PPAGES; i++) {
        uint32_t p = (vm->next_free + PPAGES - i) % PPAGES;
        if (!vm->used[p]) {
            vm->used[p] = 1;
            vm->pages_used++;
            vm->next_free = p;
            memset(vm->ram + (size_t)p * VM_PAGE, 0, VM_PAGE);
            vm_touch(vm, p);
            return p;
        }
    }
    return VM_NO_PHYS;
}

static void mark(Vm *vm, uint32_t first, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        vm->used[first + i] = 1;
    }
    vm->pages_used += n;
    memset(vm->ram + (size_t)first * VM_PAGE, 0, (size_t)n * VM_PAGE);
    for (uint32_t i = 0; i < n; i++) {
        vm_touch(vm, first + i);
    }
}

uint32_t vm_alloc_phys(Vm *vm, uint32_t size, uint32_t lo, uint32_t hi, uint32_t align)
{
    uint32_t n = (size + VM_PAGE - 1) / VM_PAGE;
    if (!n) {
        n = 1;
    }
    uint32_t step = align > VM_PAGE ? align / VM_PAGE : 1;
    uint32_t last = (hi && hi < VM_RAM_SIZE ? hi : VM_RAM_SIZE) / VM_PAGE;
    uint32_t first = (lo + VM_PAGE - 1) / VM_PAGE;
    first = (first + step - 1) / step * step;
    for (uint32_t p = first; p + n <= last; p += step) {
        uint32_t k = 0;
        while (k < n && !vm->used[p + k]) {
            k++;
        }
        if (k == n) {
            mark(vm, p, n);
            return p * VM_PAGE;
        }
        /* saltar más allá de la página ocupada, al siguiente múltiplo */
        p = ((p + k) / step) * step;
    }
    return VM_NO_PHYS;
}

uint32_t vm_alloc_phys_high(Vm *vm, uint32_t size)
{
    int64_t n = (size + VM_PAGE - 1) / VM_PAGE;
    if (!n || n >= (int64_t)PPAGES) {
        return VM_NO_PHYS;
    }
    int64_t p = (int64_t)PPAGES - n;
    while (p >= 1) {
        int64_t busy = -1;
        for (int64_t k = n - 1; k >= 0; k--) {
            if (vm->used[p + k]) {
                busy = p + k;
                break;
            }
        }
        if (busy < 0) {
            mark(vm, (uint32_t)p, (uint32_t)n);
            return (uint32_t)p * VM_PAGE;
        }
        p = busy - n; /* el bloque termina justo debajo de la ocupada */
    }
    return VM_NO_PHYS;
}

/* v0.20.40: lo mismo, con el resto de dividir entre 64 KB igual al de va: así la
 * ventana plana queda mapeada en páginas de 64 KB (el sistema las usa si las dos
 * direcciones coinciden), y el procesador, que recuerda pocas páginas, alcanza
 * dieciséis veces más memoria con las mismas. */
#define GRANDE 16u /* páginas de 4 KB */
static uint32_t alloc_high_igual(Vm *vm, uint32_t size, uint32_t va)
{
    int64_t n = (size + VM_PAGE - 1) / VM_PAGE, r = va / VM_PAGE % GRANDE;
    if (n < (int64_t)GRANDE || n >= (int64_t)PPAGES) {
        return VM_NO_PHYS;
    }
    int64_t p = (int64_t)PPAGES - n;
    while (p >= 1) {
        p -= (p - r) & (GRANDE - 1);
        if (p < 1) {
            break;
        }
        int64_t busy = -1;
        for (int64_t k = n - 1; k >= 0; k--) {
            if (vm->used[p + k]) {
                busy = p + k;
                break;
            }
        }
        if (busy < 0) {
            mark(vm, (uint32_t)p, (uint32_t)n);
            return (uint32_t)p * VM_PAGE;
        }
        p = busy - n;
    }
    return VM_NO_PHYS;
}

void vm_free_phys(Vm *vm, uint32_t pa, uint32_t size)
{
    uint32_t first = pa / VM_PAGE, n = (size + VM_PAGE - 1) / VM_PAGE;
    for (uint32_t i = 0; i < n && first + i < PPAGES; i++) {
        if (vm->used[first + i] && first + i != 0) {
            vm->used[first + i] = 0;
            vm->fija[first + i] = 0;
            vm->pages_used--;
            vm_touch(vm, first + i);
        }
    }
}

static uint32_t g_cambios;
uint32_t vm_cambios(void) { return __atomic_load_n(&g_cambios, __ATOMIC_RELAXED); }

void vm_unmap(Vm *vm, uint32_t va, uint32_t len)
{
    __atomic_add_fetch(&g_cambios, 1, __ATOMIC_RELAXED);
    uint64_t end = ((uint64_t)va + len + VM_PAGE - 1) & ~(uint64_t)(VM_PAGE - 1);
    uint32_t v0 = va / VM_PAGE, v1 = (uint32_t)(end / VM_PAGE), lo = 0, hi = 0;
    if (vm->flat && v1 > v0) {
        flat_unmap_range(vm, v0, v1, &lo, &hi); /* v0.18.88: antes de cambiar pt */
    }
    for (uint64_t a = va & ~(VM_PAGE - 1); a < end; a += VM_PAGE) {
        if ((a >= VM_MIRROR_BASE && a < VM_MIRROR_END) || (a >= VM_WC_BASE && a < VM_WC_END)) {
            continue;
        }
        uint32_t *e = &vm->pt[a / VM_PAGE];
        if (*e) {
            if (vm->rev && vm->rev[*e - 1] == a / VM_PAGE + 1) {
                vm->rev[*e - 1] = 0;
            }
            vm_free_phys(vm, (*e - 1) * VM_PAGE, VM_PAGE);
            *e = 0;
            vm->vgen[a / VM_PAGE]++;
        }
    }
    if (vm->flat && v1 > v0) {
        flat_map_range(vm, lo, hi); /* lo de esos tramos que sigue con RAM, otra vez */
        for (uint32_t v = v0; v < v1; v++) {
            fs_page(vm, v);
        }
    }
}

uint32_t vm_free_pages(const Vm *vm)
{
    return PPAGES - vm->pages_used;
}

/* v0.20.56: un bloque de páginas seguidas cuando no hay tantas libres juntas. El
 * kernel del Xbox corre a otra parte las que estorban: las de la memoria virtual del
 * juego, que él ve por la tabla de páginas y no se entera. Por eso existen
 * MmLockUnlockBufferPages y MmLockUnlockPhysicalPage: una página cuya dirección
 * física la usa un aparato se fija para que no la muevan (vm->fija).
 * Se elige el lugar donde hay que mover menos. */
typedef struct {
    uint32_t v, p;
} Mueve;
static int por_v(const void *a, const void *b)
{
    uint32_t x = ((const Mueve *)a)->v, y = ((const Mueve *)b)->v;
    return x < y ? -1 : x > y;
}
uint32_t vm_junta(Vm *vm, uint32_t size, uint32_t lo, uint32_t hi, uint32_t align)
{
    uint32_t n = (size + VM_PAGE - 1) / VM_PAGE;
    n = n ? n : 1;
    if (!vm->rev || vm_free_pages(vm) < n) {
        return VM_NO_PHYS; /* de verdad no hay */
    }
    const uint32_t step = align > VM_PAGE ? align / VM_PAGE : 1;
    const uint32_t last = (hi && hi < VM_RAM_SIZE ? hi : VM_RAM_SIZE) / VM_PAGE;
    uint32_t first = (lo + VM_PAGE - 1) / VM_PAGE;
    first = (first + step - 1) / step * step;
    uint32_t *sum = malloc((PPAGES + 1) * 2 * sizeof(uint32_t)), *no = sum + PPAGES + 1; /* ocupadas, y las que no se mueven, hasta p */
    Mueve *m = malloc((n + 1) * sizeof(Mueve));
    if (!sum || !m) {
        free(sum), free(m);
        return VM_NO_PHYS;
    }
    sum[0] = no[0] = 0;
    for (uint32_t p = 0; p < PPAGES; p++) {
        const uint32_t v = vm->rev[p];
        const bool mueve = v && vm->pt[v - 1] == p + 1 && !(vm->fija[p] & 127);
        /* de una que el juego preguntó dónde está, mejor ni acercarse: solo si no hay otra */
        sum[p + 1] = sum[p] + (vm->used[p] ? vm->fija[p] ? 4096 : 1 : 0);
        no[p + 1] = no[p] + (vm->used[p] && !mueve);
    }
    uint32_t mejor = VM_NO_PHYS, menos = ~0u;
    for (uint32_t p = first; p + n <= last; p += step) {
        if (no[p + n] == no[p] && sum[p + n] - sum[p] < menos) {
            menos = sum[p + n] - sum[p];
            mejor = p;
        }
    }
    free(sum);
    if (mejor == VM_NO_PHYS) {
        free(m);
        return VM_NO_PHYS;
    }
    unsigned k = 0;
    for (uint32_t p = mejor; p < mejor + n; p++) {
        if (vm->used[p]) {
            m[k++] = (Mueve){vm->rev[p] - 1, p};
        }
    }
    /* en el orden en que las ve el juego, a las libres más altas en orden: las
     * que iban seguidas casi siempre lo siguen (menos tramos en la ventana) */
    qsort(m, k, sizeof(Mueve), por_v);
    uint32_t d = PPAGES;
    for (unsigned falta = k; falta;) {
        d--;
        falta -= !vm->used[d] && (d < mejor || d >= mejor + n);
    }
    for (unsigned i = 0; i < k;) {
        unsigned j = i + 1;
        while (j < k && m[j].v == m[j - 1].v + 1) {
            j++;
        }
        uint32_t a = 0, b = 0;
        if (vm->flat) {
            flat_unmap_range(vm, m[i].v, m[j - 1].v + 1, &a, &b);
        }
        for (; i < j; i++) {
            while (vm->used[d] || (d >= mejor && d < mejor + n)) {
                d++;
            }
            const uint32_t v = m[i].v, p = m[i].p;
            memcpy(vm->ram + (size_t)d * VM_PAGE, vm->ram + (size_t)p * VM_PAGE, VM_PAGE);
            vm_touch(vm, p); /* lo traducido de esta página ya no vale */
            vm_touch(vm, d);
            vm->used[d] = 1, vm->used[p] = 0;
            vm->rev[p] = 0, vm->rev[d] = v + 1;
            vm->pt[v] = d + 1;
            vm->vgen[v]++;
            vm->movidas++;
        }
        if (vm->flat) {
            flat_map_range(vm, a, b);
        }
    }
    free(m);
    mark(vm, mejor, n);
    return mejor * VM_PAGE;
}

bool vm_alloc_at(Vm *vm, uint32_t va, uint32_t len)
{
    __atomic_add_fetch(&g_cambios, 1, __ATOMIC_RELAXED);
    if (!len) {
        return true;
    }
    uint64_t end = ((uint64_t)va + len + VM_PAGE - 1) & ~(uint64_t)(VM_PAGE - 1);
    if ((end > VM_MIRROR_BASE && va < VM_MIRROR_END) || (end > VM_WC_BASE && va < VM_WC_END)) {
        return false; /* el espejo no se reasigna */
    }
    uint32_t v0 = va / VM_PAGE, v1 = (uint32_t)(end / VM_PAGE);
    bool ok = true;
    for (uint32_t v = v0; v < v1 && ok;) {
        if (vm->pt[v]) {
            v++;
            continue;
        }
        /* v0.18.88: cada hueco con páginas físicas seguidas (las más altas
         * libres), así la ventana plana lo ve en un solo tramo; si no hay
         * tantas seguidas, de a una como antes */
        uint32_t s = v;
        while (v < v1 && !vm->pt[v]) {
            v++;
        }
        uint32_t pa = alloc_high_igual(vm, (v - s) * VM_PAGE, s * VM_PAGE);
        if (pa == VM_NO_PHYS) {
            pa = vm_alloc_phys_high(vm, (v - s) * VM_PAGE);
        }
        for (uint32_t k = s; k < v; k++) {
            uint32_t p = pa != VM_NO_PHYS ? pa / VM_PAGE + (k - s) : take_page(vm);
            if (p == VM_NO_PHYS) {
                ok = false;
                break;
            }
            vm->pt[k] = p + 1;
            vm->vgen[k]++;
            if (vm->rev) {
                vm->rev[p] = k + 1;
            }
        }
    }
    if (vm->flat) {
        flat_map_range(vm, v0, v1);
    }
    return ok;
}

uint32_t vm_phys(const Vm *vm, uint32_t va)
{
    uint32_t e = vm->pt[va / VM_PAGE];
    return e ? (e - 1) * VM_PAGE + (va % VM_PAGE) : VM_NO_PHYS;
}

uint8_t *vm_host(const Vm *vm, uint32_t va)
{
    uint32_t pa = vm_phys(vm, va);
    return pa == VM_NO_PHYS ? NULL : vm->ram + pa;
}

bool vm_read(const Vm *vm, uint32_t va, void *buf, size_t len)
{
    uint8_t *out = buf;
    while (len) {
        uint8_t *h = vm_host(vm, va);
        if (!h) {
            return false;
        }
        size_t n = VM_PAGE - (va % VM_PAGE);
        if (n > len) {
            n = len;
        }
        memcpy(out, h, n);
        out += n;
        va += (uint32_t)n;
        len -= n;
    }
    return true;
}

bool vm_write(Vm *vm, uint32_t va, const void *buf, size_t len)
{
    const uint8_t *in = buf;
    while (len) {
        uint8_t *h = vm_host(vm, va);
        if (!h) {
            return false;
        }
        size_t n = VM_PAGE - (va % VM_PAGE);
        if (n > len) {
            n = len;
        }
        memcpy(h, in, n);
        vm_touch_range(vm, (uint32_t)((h - vm->ram) / VM_PAGE), (uint32_t)(va % VM_PAGE), (uint32_t)n);
        in += n;
        va += (uint32_t)n;
        len -= n;
    }
    return true;
}

void vm_wrote(Vm *vm, uint32_t va, size_t len)
{
    while (len) {
        uint8_t *h = vm_host(vm, va);
        size_t n = VM_PAGE - (va % VM_PAGE);
        if (n > len) {
            n = len;
        }
        if (h) {
            vm_touch_range(vm, (uint32_t)((h - vm->ram) / VM_PAGE), (uint32_t)(va % VM_PAGE), (uint32_t)n);
        }
        va += (uint32_t)n;
        len -= n;
    }
}

uint32_t vm_rd32(const Vm *vm, uint32_t va)
{
    uint8_t b[4] = {0};
    vm_read(vm, va, b, 4);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

bool vm_wr32(Vm *vm, uint32_t va, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return vm_write(vm, va, b, 4);
}
