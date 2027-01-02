/*
 * XboxNX — análisis de un juego.
 */
#include "game.h"
#include "idioma.h"

#include <stdlib.h>
#include <string.h>

static void root_cb(void *ctx, const char *name, uint32_t size, bool is_dir)
{
    Game *g = ctx;
    if (g->nroot >= GAME_MAX_ROOT) {
        return;
    }
    GameRootEntry *e = &g->root[g->nroot++];
    strncpy(e->name, name, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = 0;
    e->size = size;
    e->is_dir = is_dir;
}

static void count_thunks(Game *g)
{
    uint32_t off, avail;
    if (!xbe_va_to_file(&g->xbe, g->xbe.kernel_thunk, &off, &avail)) {
        return;
    }
    /* El kernel de Xbox tiene 366 exportaciones; la tabla termina en 0. */
    uint32_t n = avail / 4;
    if (n > 512) {
        n = 512;
    }
    uint8_t *buf = malloc(n * 4u);
    if (!buf) {
        return;
    }
    if (xdisc_read(&g->disc, &g->xbe_file, off, buf, n * 4u)) {
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *p = buf + i * 4;
            uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            if (!v) {
                break;
            }
            g->kernel_imports++;
            uint16_t ord = (uint16_t)(v & 0xFFFF);
            if ((v & 0x80000000u) && ord > g->max_ordinal) {
                g->max_ordinal = ord;
            }
        }
    }
    free(buf);
}

/* La imagen del juego: $$XTIMAGE, si no la de partidas guardadas $$XSIMAGE. */
static void load_icon(Game *g)
{
    static const char *names[] = {"$$XTIMAGE", "$$XSIMAGE"};
    for (unsigned n = 0; n < 2; n++) {
        for (unsigned i = 0; i < g->xbe.nsections; i++) {
            const XbeSection *s = &g->xbe.sections[i];
            if (strcmp(s->name, names[n]) != 0 || !s->raw_size || s->raw_size > 4u * 1024 * 1024) {
                continue;
            }
            uint8_t *buf = malloc(s->raw_size);
            if (!buf) {
                return;
            }
            if (xdisc_read(&g->disc, &g->xbe_file, s->raw_off, buf, s->raw_size) &&
                xpr_decode(buf, s->raw_size, &g->icon) == 0) {
                free(buf);
                return;
            }
            free(buf);
        }
    }
}

/* Las cabeceras de un XBE. */
static int read_xbe(const XDisc *d, const XDiscFile *xf, XbeInfo *x, char *err, size_t cap)
{
    /* Primero 4 KiB para saber el tamaño de las cabeceras. */
    uint8_t first[0x1000];
    uint32_t len = xf->size < sizeof(first) ? xf->size : (uint32_t)sizeof(first);
    if (!xdisc_read(d, xf, 0, first, len)) {
        snprintf(err, cap, TR("No se pudo leer default.xbe"));
        return XBE_ERR_SHORT;
    }
    uint32_t hsize = len >= 0x10C ? (uint32_t)first[0x108] | ((uint32_t)first[0x109] << 8) |
                                        ((uint32_t)first[0x10A] << 16) | ((uint32_t)first[0x10B] << 24)
                                  : 0;
    if (hsize < len || hsize > 16u * 1024 * 1024 || hsize > xf->size) {
        hsize = len;
    }
    uint8_t *hdr = malloc(hsize ? hsize : 1);
    if (!hdr) {
        snprintf(err, cap, "Sin memoria");
        return XBE_ERR_SHORT;
    }
    if (!xdisc_read(d, xf, 0, hdr, hsize)) {
        free(hdr);
        snprintf(err, cap, TR("No se pudieron leer las cabeceras del XBE"));
        return XBE_ERR_SHORT;
    }
    int rc = xbe_parse(hdr, hsize, x);
    free(hdr);
    if (rc != XBE_OK) {
        snprintf(err, cap, "XBE invalido: %s", xbe_error(rc));
    }
    return rc;
}

const XDisc *game_xbe_src(const Game *g) { return g->upd ? &g->upd_file : &g->disc; }

bool game_use_xbe(Game *g, const char *name, const char *host)
{
    if (g->other) {
        if (g->upd) {
            xdisc_close(&g->upd_file);
        }
        g->xbe_file = g->base_file;
        g->xbe = g->base_xbe;
        g->other = g->upd = false;
    }
    if (g->xbe_rc != XBE_OK || (!name && !host)) {
        return g->xbe_rc == XBE_OK;
    }
    static XbeInfo x;
    XDisc d;
    XDiscFile f;
    char err[128];
    if (host ? !xdisc_open_file(&d, host, &f) : !xdisc_find(&g->disc, name, &f) || (f.attr & 0x10)) {
        return false;
    }
    if (read_xbe(host ? &d : &g->disc, &f, &x, err, sizeof(err)) != XBE_OK) {
        if (host) {
            xdisc_close(&d);
        }
        return false;
    }
    g->base_file = g->xbe_file;
    g->base_xbe = g->xbe;
    if (host) {
        g->upd_file = d;
        g->upd = true;
    }
    g->xbe_file = f;
    g->xbe = x;
    g->other = true;
    return true;
}

bool game_open(Game *g, const char *path)
{
    memset(g, 0, sizeof(*g));
    g->xbe_rc = XBE_ERR_SHORT;
    if (!xdisc_open(&g->disc, path)) {
        strcpy(g->error, "No es una imagen de Xbox (no se encontro XDVDFS)");
        return false;
    }
    g->disc_ok = true;

    XDiscFile root = xdisc_root(&g->disc);
    xdisc_list(&g->disc, &root, root_cb, g);

    if (!xdisc_find(&g->disc, "default.xbe", &g->xbe_file)) {
        strcpy(g->error, "La imagen no tiene default.xbe");
        return false;
    }
    g->xbe_found = true;

    g->xbe_rc = read_xbe(&g->disc, &g->xbe_file, &g->xbe, g->error, sizeof(g->error));
    if (g->xbe_rc != XBE_OK) {
        return false;
    }
    count_thunks(g);
    load_icon(g);
    return true;
}

void game_close(Game *g)
{
    ximage_free(&g->icon);
    if (g->upd) {
        xdisc_close(&g->upd_file);
        g->upd = false;
    }
    xdisc_close(&g->disc);
}

unsigned game_xdk_build(const Game *g)
{
    const XbeLib *l = xbe_find_lib(&g->xbe, "XAPILIB");
    if (!l) {
        l = xbe_find_lib(&g->xbe, "XAPILIBP");
    }
    return l ? l->build : 0;
}
