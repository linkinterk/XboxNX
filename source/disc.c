/*
 * XboxNX — lector de XDVDFS.
 *
 * Adaptado de hakuX (native/core/xdvdfs.c, GPL-3.0-or-later).
 *
 * Descriptor de volumen en el sector 32 de la partición del juego:
 * "MICROSOFT*XBOX*MEDIA", sector y tamaño de la raíz. Una carpeta es un
 * árbol binario de entradas:
 *   u16 izquierda, u16 derecha (offsets en dwords; 0 = ninguno; 0xFFFF
 *                               rellena el final de un sector)
 *   u32 sector, u32 tamaño
 *   u8 atributos, u8 largo del nombre, nombre
 */
#define _FILE_OFFSET_BITS 64
#include "disc.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/types.h>
#include <unistd.h>

static const char k_magic[] = "MICROSOFT*XBOX*MEDIA";
/* XISO extraída, luego volcados completos XGD1 / XGD2 / XGD3. */
static const uint64_t k_part_offsets[] = {0, 0x18300000ull, 0xFD90000ull, 0x2080000ull};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Etapa 5: directo al descriptor, en una sola lectura (antes stdio la partía
 * en trozos de 64 KB: en la SD de la Switch cada trozo es una llamada al
 * sistema de archivos, y los mapas de Halo 2 cargaban a ~8 MB/s). */
/* v0.18.72: con candado. Desde la v0.18.71 el hilo de las lecturas en
 * segundo plano también lee la imagen; lseek + read sin candado dejaba que
 * un hilo moviera la posición del otro y el juego recibía datos de otro
 * sitio del disco (punteros rotos: Halo 2 se paraba con "acceso a memoria
 * sin mapear"). */
static pthread_mutex_t g_read_mx = PTHREAD_MUTEX_INITIALIZER;

static bool read_fd(int fd, uint8_t *p, size_t len, uint64_t off)
{
    bool ok = lseek(fd, (off_t)off, SEEK_SET) != (off_t)-1;
    while (ok && len) {
        ssize_t r = read(fd, p, len);
        if (r <= 0) {
            ok = false;
            break;
        }
        p += r;
        len -= (size_t)r;
    }
    return ok;
}

/* (con g_read_mx tomado) */
static bool lee(const XDisc *d, void *buf, size_t len, uint64_t off)
{
    int fd = d->fd;
    bool ok = true;
    if (!d->nmore) {
        ok = read_fd(fd, buf, len, off);
    } else { /* v0.18.87: partida: cada trozo lo suyo */
        uint8_t *p = buf;
        for (int i = 0; ok && len && i <= d->nmore; i++) {
            if (off >= d->size[i]) {
                off -= d->size[i];
                continue;
            }
            size_t n = d->size[i] - off < len ? (size_t)(d->size[i] - off) : len;
            ok = read_fd(i ? fileno(d->more[i - 1]) : fd, p, n, off);
            p += n;
            len -= n;
            off = 0;
        }
        ok = ok && !len;
    }
    return ok;
}

static const XDiscUsb *g_usb;
void xdisc_usb(const XDiscUsb *u) { g_usb = u; }

void xdisc_atiende(void)
{
    if (g_usb) {
        g_usb->atiende();
    }
}

static bool abre(XDisc *d, const char *path);
static void cierra(XDisc *d);

static uint64_t mide(const XDisc *d)
{
    uint64_t t = d->size[0];
    for (int i = 0; i < d->nmore; i++) {
        t += d->size[i + 1];
    }
    return t;
}

/* v0.20.79: la misma ISO, abierta otra vez (con g_read_mx tomado) */
static bool reabre(XDisc *d)
{
    XDisc n;
    memset(&n, 0, sizeof(n));
    memcpy(n.ruta, d->ruta, sizeof(n.ruta));
    if (!g_usb->busca(n.ruta, sizeof(n.ruta), d->size[0])) {
        return false;
    }
    char r[sizeof(n.ruta)];
    memcpy(r, n.ruta, sizeof(r));
    if (!abre(&n, r) || !n.sello || n.nmore != d->nmore || memcmp(n.size, d->size, sizeof(n.size))) {
        cierra(&n);
        return false;
    }
    cierra(d);
    d->f = n.f;
    d->fd = n.fd;
    memcpy(d->more, n.more, sizeof(d->more));
    d->nmore = n.nmore;
    __atomic_store_n(&d->sello, n.sello, __ATOMIC_RELAXED);
    memcpy(d->ruta, n.ruta, sizeof(d->ruta));
    return true;
}

XDiscUsbCuenta xdisc_usb_cuenta;

static bool lee_y_cuenta(const XDisc *d, void *buf, size_t len, uint64_t off)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    bool ok = lee(d, buf, len, off);
    clock_gettime(CLOCK_MONOTONIC, &b);
    uint64_t ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000u + (uint64_t)b.tv_nsec - (uint64_t)a.tv_nsec;
    XDiscUsbCuenta *c = &xdisc_usb_cuenta;
    c->lecturas++;
    c->bytes += ok ? len : 0;
    c->ns += ns;
    c->ns_max = ns > c->ns_max ? ns : c->ns_max;
    return ok;
}

static bool lee_usb(XDisc *d, void *buf, size_t len, uint64_t off)
{
    if (d->dejado || !g_usb) {
        return false;
    }
    /* con la memoria quitada, lo abierto ni se toca */
    if (g_usb->sello(d->ruta) == d->sello && lee_y_cuenta(d, buf, len, off)) {
        return true;
    }
    uint64_t total = mide(d);
    if (off > total || len > total - off) {
        return false; /* la ISO está incompleta: no es culpa de la memoria */
    }
    bool ok = false;
    for (int mal = 0; !ok && mal < 40;) { /* unos 2 segundos */
        if (reabre(d)) {
            xdisc_usb_cuenta.vueltas++;
            ok = lee_y_cuenta(d, buf, len, off);
            if (ok) {
                break;
            }
            mal += g_usb->sello(d->ruta) == d->sello; /* parece puesta y no se deja leer: o es
                * que se acaba de ir y todavía no se nota, o está dañada */
        }
        if (!g_usb->espera()) {
            d->dejado = true;
            break;
        }
    }
    g_usb->ya();
    return ok;
}

static bool read_at(const XDisc *d, void *buf, size_t len, uint64_t off)
{
    const bool usb = __atomic_load_n(&d->sello, __ATOMIC_RELAXED) != 0;
    if (!usb) {
        pthread_mutex_lock(&g_read_mx);
    } else {
        while (pthread_mutex_trylock(&g_read_mx) != 0) {
            const struct timespec t = {0, 200000};
            xdisc_atiende();
            nanosleep(&t, NULL);
        }
    }
    bool ok = d->f && (usb ? lee_usb((XDisc *)d, buf, len, off) : lee(d, buf, len, off));
    pthread_mutex_unlock(&g_read_mx);
    return ok;
}

/* v0.18.87: "nombre.N.iso" / "nombre.N.xiso": dónde está la N (NULL: no es) */
static const char *part_digit(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot - name < 3 || (strcasecmp(dot, ".iso") && strcasecmp(dot, ".xiso"))) {
        return NULL;
    }
    return dot[-2] == '.' && dot[-1] >= '1' && dot[-1] <= '8' ? dot - 1 : NULL;
}

bool xdisc_is_tail_part(const char *name)
{
    const char *n = part_digit(name);
    return n && *n >= '2';
}

static uint64_t file_size(FILE *f)
{
    struct stat st;
    return fstat(fileno(f), &st) == 0 && st.st_size > 0 ? (uint64_t)st.st_size : 0;
}

/* El archivo y sus trozos, sin mirar qué hay dentro */
static bool abre(XDisc *d, const char *path)
{
    static unsigned ids;
    memset(d, 0, sizeof(*d));
    d->fd = -1;
    d->id = __atomic_add_fetch(&ids, 1, __ATOMIC_RELAXED);
    d->sello = g_usb && strlen(path) < sizeof(d->ruta) ? g_usb->sello(path) : 0;
    if (d->sello) {
        strcpy(d->ruta, path);
    }
    d->f = fopen(path, "rb");
    if (!d->f) {
        return false;
    }
    setvbuf(d->f, NULL, _IONBF, 0); /* solo se lee por el descriptor */
    d->fd = fileno(d->f);
    d->size[0] = file_size(d->f);
    const char *pn = part_digit(path);
    if (pn && *pn == '1') { /* v0.18.87: los demás trozos */
        char next[1024];
        for (int i = 2; i <= 8 && strlen(path) < sizeof(next); i++) {
            strcpy(next, path);
            next[pn - path] = (char)('0' + i);
            FILE *f = fopen(next, "rb");
            if (!f) {
                break;
            }
            setvbuf(f, NULL, _IONBF, 0);
            d->more[d->nmore++] = f;
            d->size[d->nmore] = file_size(f);
        }
    }
    return true;
}

bool xdisc_open(XDisc *d, const char *path)
{
    if (!abre(d, path)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_part_offsets) / sizeof(k_part_offsets[0]); i++) {
        uint8_t vd[XDISC_SECTOR];
        uint64_t off = k_part_offsets[i];
        if (!read_at(d, vd, sizeof(vd), off + 32ull * XDISC_SECTOR)) {
            continue;
        }
        if (memcmp(vd, k_magic, 20) == 0 && memcmp(vd + 0x7EC, k_magic, 20) == 0) {
            d->part_off = off;
            d->root_sector = rd32(vd + 20);
            d->root_size = rd32(vd + 24);
            return true;
        }
    }
    xdisc_close(d);
    return false;
}

bool xdisc_open_file(XDisc *d, const char *path, XDiscFile *out)
{
    memset(out, 0, sizeof(*out));
    if (!abre(d, path)) {
        return false;
    }
    uint64_t n = d->size[0];
    if (!n || n > 0x7FFFFFFFu) {
        xdisc_close(d);
        return false;
    }
    out->size = (uint32_t)n;
    return true;
}

static void dirs_olvidar(void);

/* v0.20.79: lo abierto en una memoria que se quitó no se cierra: cerrarlo toca
 * cosas suyas que ya se soltaron (se pierden unos pocos KB) */
static void cierra(XDisc *d)
{
    bool esta = !d->sello || (g_usb && g_usb->sello(d->ruta) == d->sello);
    if (d->f && esta) {
        fclose(d->f);
    }
    for (int i = 0; i < d->nmore && esta; i++) {
        fclose(d->more[i]);
    }
    d->nmore = 0;
    d->f = NULL;
    d->fd = -1;
}

void xdisc_close(XDisc *d)
{
    if (d->f) {
        dirs_olvidar();
    }
    pthread_mutex_lock(&g_read_mx);
    cierra(d);
    d->size[0] = 0;
    pthread_mutex_unlock(&g_read_mx);
}

XDiscFile xdisc_root(const XDisc *d)
{
    XDiscFile r = {d->root_sector, d->root_size, 0x10};
    return r;
}

const char *xdisc_kind(const XDisc *d)
{
    switch (d->part_off) {
    case 0: return "XISO";
    case 0x18300000ull: return "Disco completo XGD1";
    case 0xFD90000ull: return "Disco completo XGD2";
    case 0x2080000ull: return "Disco completo XGD3";
    default: return "?";
    }
}

static bool name_eq(const uint8_t *a, size_t alen, const char *b, size_t blen)
{
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        if (toupper(a[i]) != toupper((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

/* Recorrido en profundidad de todo el árbol. */
static bool dir_search(const uint8_t *dir, uint32_t size, uint32_t off, const char *name,
                       size_t namelen, XDiscFile *out, unsigned depth)
{
    if (off + 14 > size || depth > 64) {
        return false;
    }
    const uint8_t *e = dir + off;
    uint16_t left = rd16(e), right = rd16(e + 2);
    if (left == 0xFFFF && right == 0xFFFF && e[12] == 0xFF) {
        return false; /* relleno */
    }
    uint8_t nlen = e[13];
    if (off + 14 + nlen <= size && name_eq(e + 14, nlen, name, namelen)) {
        out->sector = rd32(e + 4);
        out->size = rd32(e + 8);
        out->attr = e[12];
        return true;
    }
    return (left && left != 0xFFFF && dir_search(dir, size, left * 4u, name, namelen, out, depth + 1)) ||
           (right && right != 0xFFFF && dir_search(dir, size, right * 4u, name, namelen, out, depth + 1));
}

static uint8_t *read_dir(const XDisc *d, const XDiscFile *dir)
{
    if (!(dir->attr & 0x10) || !dir->size || dir->size > 16u * 1024 * 1024) {
        return NULL;
    }
    uint8_t *buf = malloc(dir->size);
    if (!buf) {
        return NULL;
    }
    if (!read_at(d, buf, dir->size, d->part_off + (uint64_t)dir->sector * XDISC_SECTOR)) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* v0.20.49: las carpetas del disco ya leídas. Cada búsqueda las leía otra vez de
 * la SD: Max Payne, al cargar, pregunta por unos 3000 archivos que no están (0,6 ms
 * cada uno, dos segundos en total). La imagen no cambia mientras está abierta. Si
 * otro hilo está aquí, se lee como antes. */
#define DIRS_MAX 64
#define DIRS_BYTES (4u << 20)
static struct DirGuardada {
    unsigned id;
    uint64_t part_off;
    uint32_t sector, size;
    uint8_t *buf;
} g_dirs[DIRS_MAX];
static unsigned g_ndirs, g_dirs_bytes;
static bool g_dirs_uso;
unsigned xdisc_dirs_leidas; /* de la SD (pruebas) */

static void dirs_olvidar(void)
{
    while (__atomic_test_and_set(&g_dirs_uso, __ATOMIC_ACQUIRE)) {
    }
    for (unsigned i = 0; i < g_ndirs; i++) {
        free(g_dirs[i].buf);
    }
    g_ndirs = g_dirs_bytes = 0;
    __atomic_clear(&g_dirs_uso, __ATOMIC_RELEASE);
}

/* La carpeta dir (con g_dirs_uso tomado); no se libera. */
static const uint8_t *dir_guardada(const XDisc *d, const XDiscFile *dir)
{
    for (unsigned i = 0; i < g_ndirs; i++) {
        const struct DirGuardada *g = &g_dirs[i];
        if (g->sector == dir->sector && g->size == dir->size && g->id == d->id && g->part_off == d->part_off) {
            return g->buf;
        }
    }
    uint8_t *buf = read_dir(d, dir);
    if (!buf) {
        return NULL;
    }
    xdisc_dirs_leidas++;
    if (g_ndirs == DIRS_MAX || g_dirs_bytes + dir->size > DIRS_BYTES) {
        for (unsigned i = 0; i < g_ndirs; i++) {
            free(g_dirs[i].buf);
        }
        g_ndirs = g_dirs_bytes = 0;
    }
    g_dirs[g_ndirs++] = (struct DirGuardada){d->id, d->part_off, dir->sector, dir->size, buf};
    g_dirs_bytes += dir->size;
    return buf;
}

bool xdisc_find(const XDisc *d, const char *path, XDiscFile *out)
{
    XDiscFile cur = xdisc_root(d);
    const char *p = path;
    while (*p) {
        while (*p == '\\' || *p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *end = p;
        while (*end && *end != '\\' && *end != '/') {
            end++;
        }
        bool ok = false;
        if ((cur.attr & 0x10) && !__atomic_test_and_set(&g_dirs_uso, __ATOMIC_ACQUIRE)) {
            const uint8_t *g = dir_guardada(d, &cur);
            ok = g && dir_search(g, cur.size, 0, p, (size_t)(end - p), &cur, 0);
            __atomic_clear(&g_dirs_uso, __ATOMIC_RELEASE);
        } else {
            uint8_t *dir = read_dir(d, &cur);
            ok = dir && dir_search(dir, cur.size, 0, p, (size_t)(end - p), &cur, 0);
            free(dir);
        }
        if (!ok) {
            return false;
        }
        p = end;
    }
    *out = cur;
    return true;
}

bool xdisc_read(const XDisc *d, const XDiscFile *f, uint64_t off, void *buf, size_t len)
{
    if (off > f->size || len > f->size - off) {
        return false;
    }
    return read_at(d, buf, len, d->part_off + (uint64_t)f->sector * XDISC_SECTOR + off);
}

uint64_t xdisc_abs(const XDisc *d, const XDiscFile *f) { return d->part_off + (uint64_t)f->sector * XDISC_SECTOR; }

bool xdisc_read_abs(const XDisc *d, uint64_t abs, void *buf, size_t len) { return read_at(d, buf, len, abs); }

uint64_t xdisc_image_size(const XDisc *d)
{
    return mide(d);
}

static int walk(const uint8_t *dir, uint32_t size, uint32_t off, unsigned depth,
                void (*fn)(void *, const char *, uint32_t, bool), void *ctx)
{
    if (off + 14 > size || depth > 64) {
        return 0;
    }
    const uint8_t *e = dir + off;
    uint16_t left = rd16(e), right = rd16(e + 2);
    if (left == 0xFFFF && right == 0xFFFF && e[12] == 0xFF) {
        return 0;
    }
    int n = 0;
    if (left && left != 0xFFFF) {
        n += walk(dir, size, left * 4u, depth + 1, fn, ctx);
    }
    uint8_t nlen = e[13];
    if (off + 14 + nlen <= size) {
        char name[256];
        memcpy(name, e + 14, nlen);
        name[nlen] = 0;
        fn(ctx, name, rd32(e + 8), (e[12] & 0x10) != 0);
        n++;
    }
    if (right && right != 0xFFFF) {
        n += walk(dir, size, right * 4u, depth + 1, fn, ctx);
    }
    return n;
}

int xdisc_list(const XDisc *d, const XDiscFile *dir,
               void (*fn)(void *ctx, const char *name, uint32_t size, bool is_dir), void *ctx)
{
    uint8_t *buf = read_dir(d, dir);
    if (!buf) {
        return -1;
    }
    int n = walk(buf, dir->size, 0, 0, fn, ctx);
    free(buf);
    return n;
}

/* v0.20.30: el final de lo que apunta una carpeta, y sus carpetas */
static void fin_dir(const XDisc *d, const XDiscFile *dir, unsigned hondo, uint64_t *fin);

static void fin_walk(const XDisc *d, const uint8_t *b, uint32_t size, uint32_t off, unsigned depth, unsigned hondo,
                     uint64_t *fin)
{
    if (off + 14 > size || depth > 64) {
        return;
    }
    const uint8_t *e = b + off;
    uint16_t left = rd16(e), right = rd16(e + 2);
    if (left == 0xFFFF && right == 0xFFFF && e[12] == 0xFF) {
        return;
    }
    XDiscFile f = {rd32(e + 4), rd32(e + 8), e[12]};
    if (f.size) {
        uint64_t x = xdisc_abs(d, &f) + f.size;
        *fin = x > *fin ? x : *fin;
        if (f.attr & 0x10) {
            fin_dir(d, &f, hondo + 1, fin);
        }
    }
    if (left && left != 0xFFFF) {
        fin_walk(d, b, size, left * 4u, depth + 1, hondo, fin);
    }
    if (right && right != 0xFFFF) {
        fin_walk(d, b, size, right * 4u, depth + 1, hondo, fin);
    }
}

static void fin_dir(const XDisc *d, const XDiscFile *dir, unsigned hondo, uint64_t *fin)
{
    uint8_t *b = hondo < 16 ? read_dir(d, dir) : NULL;
    if (b) {
        fin_walk(d, b, dir->size, 0, 0, hondo, fin);
        free(b);
    }
}

uint64_t xdisc_fin(const XDisc *d)
{
    XDiscFile r = xdisc_root(d);
    uint64_t fin = xdisc_abs(d, &r) + r.size;
    if (!d->f || !r.size) {
        return 0;
    }
    fin_dir(d, &r, 0, &fin);
    return fin;
}
