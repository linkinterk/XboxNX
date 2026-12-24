/*
 * XboxNX — carga el XBE en la memoria del Xbox.
 */
#include "loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha1.h"

#define XBE_SECTIONS     0x120
#define XBE_TLS_DIR      0x12C
#define XBE_STACK_COMMIT 0x130
#define SEC_HDR_SIZE     0x38
#define SEC_REFS         0x18
#define SEC_DIGEST       0x24

static void fail(LoadReport *r, const char *msg, const char *what)
{
    snprintf(r->error, sizeof(r->error), "%s%s%s", msg, what ? " " : "", what ? what : "");
    r->ok = false;
}

/* El SHA-1 de una sección: el de su tamaño (32 bits) seguido de sus bytes. */
static bool digest_matches(const uint8_t *data, uint32_t len, const uint8_t want[20])
{
    uint8_t got[20], lenb[4] = {(uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    Sha1 s;
    sha1_init(&s);
    sha1_update(&s, lenb, 4);
    sha1_update(&s, data, len);
    sha1_final(&s, got);
    return memcmp(got, want, 20) == 0;
}

bool loader_load(Vm *vm, Kernel *k, const Game *g, LoadReport *r)
{
    memset(r, 0, sizeof(*r));
    const XbeInfo *x = &g->xbe;
    if (g->xbe_rc != XBE_OK) {
        fail(r, "El XBE no es válido", NULL);
        return false;
    }
    uint32_t base = x->base, hdr_size = x->sizeof_headers;
    if (hdr_size < 0x180 || hdr_size > g->xbe_file.size || base % VM_PAGE) {
        fail(r, "Cabecera del XBE inválida", NULL);
        return false;
    }
    r->base = base;
    r->entry = x->entry;
    r->span = (x->sizeof_image > hdr_size ? x->sizeof_image : hdr_size);
    r->span = (r->span + VM_PAGE - 1) & ~(VM_PAGE - 1);
    if ((uint64_t)base + r->span > VM_MIRROR_BASE) {
        fail(r, "La imagen no cabe en la memoria del juego", NULL);
        return false;
    }

    /* cabeceras en la base */
    uint8_t *hdr = malloc(hdr_size);
    if (!hdr || !vm_alloc_at(vm, base, hdr_size) || !xdisc_read(game_xbe_src(g), &g->xbe_file, 0, hdr, hdr_size) ||
        !vm_write(vm, base, hdr, hdr_size)) {
        free(hdr);
        fail(r, "No se pudieron cargar las cabeceras", NULL);
        return false;
    }
    r->tls_dir = vm_rd32(vm, base + XBE_TLS_DIR);
    r->stack_commit = vm_rd32(vm, base + XBE_STACK_COMMIT);
    uint32_t sec_hdrs = vm_rd32(vm, base + XBE_SECTIONS);

    /* secciones */
    r->sections_total = x->nsections;
    for (unsigned i = 0; i < x->nsections; i++) {
        const XbeSection *s = &x->sections[i];
        if (!(s->flags & XBE_SEC_PRELOAD)) {
            r->sec_state[i] = SEC_LATER;
            r->sections_later++;
            continue;
        }
        if (s->va < base || (uint64_t)s->va + s->vsize > (uint64_t)base + r->span) {
            r->sec_state[i] = SEC_FAILED;
            free(hdr);
            fail(r, "Sección fuera de la imagen:", s->name);
            return false;
        }
        if (!vm_alloc_at(vm, s->va, s->vsize)) {
            r->sec_state[i] = SEC_FAILED;
            free(hdr);
            fail(r, "Sin memoria para la sección", s->name);
            return false;
        }
        uint8_t *data = s->raw_size ? malloc(s->raw_size) : NULL;
        if (s->raw_size && (!data || !xdisc_read(game_xbe_src(g), &g->xbe_file, s->raw_off, data, s->raw_size))) {
            free(data);
            free(hdr);
            r->sec_state[i] = SEC_FAILED;
            fail(r, "No se pudo leer la sección", s->name);
            return false;
        }
        uint32_t n = s->raw_size < s->vsize ? s->raw_size : s->vsize;
        if (n) {
            vm_write(vm, s->va, data, n);
        }
        uint8_t want[20];
        bool good = vm_read(vm, sec_hdrs + i * SEC_HDR_SIZE + SEC_DIGEST, want, 20) &&
                    digest_matches(data ? data : (const uint8_t *)"", s->raw_size, want);
        free(data);
        r->sec_state[i] = good ? SEC_LOADED_OK : SEC_LOADED_BAD;
        if (good) {
            r->sha_ok++;
        } else {
            r->sha_bad++;
        }
        /* cargada una vez, como cuenta XeLoadSection */
        vm_wr32(vm, sec_hdrs + i * SEC_HDR_SIZE + SEC_REFS, 1);
        r->sections_loaded++;
    }
    free(hdr);

    uint32_t backed = 0;
    for (uint32_t p = base; p < base + r->span; p += VM_PAGE) {
        backed += vm_phys(vm, p) != VM_NO_PHYS ? VM_PAGE : 0;
    }
    r->backed_kb = backed >> 10;

    /* tabla de thunks del kernel: 0x80000000 | ordinal, termina en 0 */
    for (uint32_t t = x->kernel_thunk; r->nimports < K_ORDINAL_MAX; t += 4) {
        if (vm_phys(vm, t) == VM_NO_PHYS) {
            fail(r, "La tabla del kernel no está en memoria", NULL);
            return false;
        }
        uint32_t v = vm_rd32(vm, t);
        if (!v) {
            break;
        }
        if (!(v & 0x80000000u)) {
            fail(r, "Un thunk del kernel no es un ordinal", NULL);
            return false;
        }
        unsigned ord = v & 0x7FFFFFFFu;
        const KExport *e = kernel_export(ord);
        uint32_t target = kernel_resolve(k, ord);
        if (!e || !target) {
            char b[32];
            snprintf(b, sizeof(b), "%u", ord);
            fail(r, "Ordinal del kernel desconocido:", b);
            return false;
        }
        vm_wr32(vm, t, target);
        LoadImport *im = &r->imports[r->nimports++];
        im->ordinal = ord;
        im->name = e->name;
        /* v0.18.89: lo que de verdad tiene el kernel (las de kextra también) */
        im->kind = e->kind == KX_DATA ? KX_DATA
                   : !k->impl[ord]     ? KX_TODO
                   : kernel_is_partial(ord) ? KX_PARTIAL
                                            : KX_IMPL;
        im->target = target;
        if (im->kind == KX_DATA) {
            r->n_data++;
        } else if (im->kind == KX_IMPL) {
            r->n_impl++;
        } else if (im->kind == KX_PARTIAL) {
            r->n_partial++;
        } else {
            r->n_todo++;
        }
    }

    kmm_add_image(k, base, r->span);
    k->xbe_base = base;
    k->xbe_sector = g->xbe_file.sector;
    k->xbe_size = g->xbe_file.size;
    k->xbe_src = game_xbe_src(g);
    kernel_title_loaded(k, k->boot_path[0] ? k->boot_path : "\\Device\\CdRom0\\default.xbe");
    if (k->boot_page) {
        /* v0.20.4: LaunchDataPage sobrevive al reinicio: ahí lee el nuevo
         * ejecutable para qué lo abrieron */
        KCall c = {.k = k, .vm = vm};
        c.a[0] = VM_PAGE;
        uint32_t slot = kernel_data_va(k, "LaunchDataPage"), va = slot && k->impl[165] ? (uint32_t)k->impl[165](&c) : 0;
        if (!va || !vm_write(vm, va, k->boot_page, VM_PAGE)) {
            fail(r, "Sin memoria para los datos del reinicio", NULL);
            return false;
        }
        vm_wr32(vm, slot, va);
    }
    vm_read(vm, x->entry, r->entry_bytes, sizeof(r->entry_bytes));
    r->ram_used_kb = vm->pages_used * (VM_PAGE / 1024);
    r->ok = true;
    return true;
}

/* La comprobación (la misma biblioteca en cada update.xbe):
 *   cmp [ebp+x], 0 / je fin / push 4 / call [HalReturnToFirmware] / mov edi, 10000h
 * con el resultado en una variable que empezó en cero (and [ebp+y], 0). En vez
 * de apagar: el resultado a 1, y al final. */
bool loader_allow_font(Vm *vm, const LoadReport *r)
{
    static uint8_t b[0x10000 + 64];
    for (uint32_t va = r->base; va < r->base + r->span; va += 0x10000 - 32) {
        uint32_t n = 0;
        while (n < 0x10000 && va + n < r->base + r->span) {
            uint8_t *p = vm_host(vm, va + n);
            uint32_t c = VM_PAGE - ((va + n) % VM_PAGE);
            c = c > 0x10000 - n ? 0x10000 - n : c;
            if (p) {
                memcpy(b + n, p, c);
            } else {
                memset(b + n, 0, c);
            }
            n += c;
        }
        for (uint32_t i = 0; i + 26 <= n; i++) {
            const uint8_t *q = b + i;
            if (q[0] != 0x83 || q[1] != 0xBD || q[6] || q[7] != 0x0F || q[8] != 0x84 || q[10] || q[11] || q[12] || q[13] != 0x6A ||
                q[14] != 4 || q[15] != 0xFF || q[16] != 0x15 || q[21] != 0xBF || q[22] || q[23] || q[24] != 1 || q[25]) {
                continue;
            }
            uint32_t at = va + i + 13, to = q[9]; /* je: desde aquí mismo */
            uint8_t w[0x110];
            if (to < 6 || to - 6 > 127 || at < r->base + sizeof(w) || !vm_read(vm, at - sizeof(w), w, sizeof(w))) {
                continue;
            }
            for (int j = (int)sizeof(w) - 4; j >= 0; j--) {
                if (w[j] == 0x83 && w[j + 1] == 0x65 && !w[j + 3]) {
                    const uint8_t fix[6] = {0xC6, 0x45, w[j + 2], 1, 0xEB, (uint8_t)(to - 6)};
                    return vm_write(vm, at, fix, sizeof(fix));
                }
            }
        }
    }
    return false;
}
