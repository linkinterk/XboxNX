/* v0.20.79: las ISO de una memoria USB (memusb.c) y la lectura que aguanta que la
 * quiten (disc.c). Aquí las "memorias" son carpetas. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disc.h"
#include "memusb.h"

static char g_base[200];

static void pon(const char *ruta, size_t n, unsigned semilla, bool xbox)
{
    char p[700];
    snprintf(p, sizeof(p), "%s/%s", g_base, ruta);
    for (char *c = p + strlen(g_base) + 1; *c; c++) {
        if (*c == '/') {
            *c = 0;
            mkdir(p, 0777);
            *c = '/';
        }
    }
    FILE *f = fopen(p, "wb");
    assert(f);
    uint8_t *b = calloc(1, n ? n : 1);
    for (size_t i = 0; i < n; i++) {
        b[i] = (uint8_t)((i * 2654435761u + semilla) >> 13);
    }
    if (xbox && n >= 34 * 2048) { /* la cabecera del disco, con una raíz vacía en el sector 33 */
        uint8_t *v = b + 32 * 2048;
        memset(v, 0, 2048);
        memcpy(v, "MICROSOFT*XBOX*MEDIA", 20);
        memcpy(v + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20);
        v[20] = 33;
        v[25] = 8;
    }
    assert(fwrite(b, 1, n, f) == n);
    fclose(f);
    free(b);
}

static bool hay(const MemusbIso *l, int n, const char *dir, const char *file, uint64_t size)
{
    char d[500];
    snprintf(d, sizeof(d), "%s%s%s", g_base, *dir ? "/" : "", dir);
    for (int i = 0; i < n; i++) {
        if (!strcmp(l[i].dir, d) && !strcmp(l[i].file, file)) {
            assert(l[i].size == size);
            return true;
        }
    }
    return false;
}

/* ---- una memoria que va y viene ---- */

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static char g_puesta[16]; /* "u0", "u1" o nada */
static unsigned g_sello;
static int g_esperas, g_yas, g_vuelve_en = -1;
static const char *g_vuelve_como;
static bool g_dejar;

static void pone(const char *cual)
{
    pthread_mutex_lock(&g_m);
    if (*cual) {
        g_sello++;
    }
    snprintf(g_puesta, sizeof(g_puesta), "%s", cual);
    pthread_mutex_unlock(&g_m);
}

static unsigned sello(const char *r)
{
    const char *p = strstr(r, "/u");
    pthread_mutex_lock(&g_m);
    unsigned s = p && *g_puesta && !strncmp(p + 1, g_puesta, 2) ? g_sello : 0;
    pthread_mutex_unlock(&g_m);
    return s;
}

static bool busca(char *r, size_t cap, uint64_t size)
{
    char p[700];
    const char *d = strstr(r, "/u");
    struct stat st;
    char pu[sizeof(g_puesta)];
    pthread_mutex_lock(&g_m);
    memcpy(pu, g_puesta, sizeof(pu));
    pthread_mutex_unlock(&g_m);
    if (!d || !*pu) {
        return false;
    }
    snprintf(p, sizeof(p), "%s/%s%s", g_base, pu, d + 3);
    if (stat(p, &st) != 0 || (uint64_t)st.st_size != size || strlen(p) >= cap) {
        return false;
    }
    strcpy(r, p);
    return true;
}

static bool espera(void)
{
    __atomic_add_fetch(&g_esperas, 1, __ATOMIC_RELAXED);
    usleep(1000);
    if (g_vuelve_en >= 0 && --g_vuelve_en < 0) {
        pone(g_vuelve_como);
    }
    return !g_dejar;
}

static void ya(void) { g_yas++; }

static int g_atiende;
static void atiende(void) { __atomic_add_fetch(&g_atiende, 1, __ATOMIC_RELAXED); }

static XDisc g_d;
static void *otro(void *p)
{
    uint8_t b[2048];
    assert(xdisc_read_abs(&g_d, 50 * 2048, b, sizeof(b)));
    return p;
}

static void mira(const XDisc *d, unsigned semilla)
{
    uint8_t b[5000];
    for (uint64_t off = 40 * 2048; off < 100 * 2048; off += 12345) {
        assert(xdisc_read_abs(d, off, b, sizeof(b)));
        for (unsigned i = 0; i < sizeof(b); i++) {
            assert(b[i] == (uint8_t)(((off + i) * 2654435761u + semilla) >> 13));
        }
    }
}

int main(void)
{
    snprintf(g_base, sizeof(g_base), "/tmp/memusb_%d", (int)getpid());
    assert(mkdir(g_base, 0777) == 0);

    /* la lista */
    pon("raiz.iso", 10, 0, false);
    pon("leeme.txt", 10, 0, false);
    pon("Juegos Xbox/halo.iso", 20, 0, false);
    pon("Juegos Xbox/partido.1.xiso", 30, 0, false);
    pon("Juegos Xbox/partido.2.xiso", 30, 0, false);
    pon("Juegos Xbox/._halo.iso", 5, 0, false);
    pon("a/b/c/hondo.ISO", 40, 0, false);
    pon("a/b/c/d/muy_hondo.iso", 40, 0, false);
    pon("$RECYCLE.BIN/borrado.iso", 40, 0, false);
    pon("System Volume Information/x.iso", 40, 0, false);
    static MemusbIso l[64];
    int n = memusb_recorre(g_base, l, 64);
    assert(n == 4);
    assert(hay(l, n, "", "raiz.iso", 10) && hay(l, n, "Juegos Xbox", "halo.iso", 20));
    assert(hay(l, n, "Juegos Xbox", "partido.1.xiso", 30) && hay(l, n, "a/b/c", "hondo.ISO", 40));
    for (int i = 0; i < 700; i++) { /* un disco lleno de carpetas: las de juegos, antes */
        char p[64];
        snprintf(p, sizeof(p), "cosas %03d/foto.jpg", i);
        pon(p, 1, 0, false);
    }
    n = memusb_recorre(g_base, l, 64);
    assert(hay(l, n, "Juegos Xbox", "halo.iso", 20) && hay(l, n, "", "raiz.iso", 10));
    assert(memusb_recorre(g_base, l, 2) == 2);
    assert(memusb_recorre("/no/existe", l, 64) == 0);

    /* la lectura */
    static const XDiscUsb u = {sello, busca, espera, ya, atiende};
    xdisc_usb(&u);
    pon("u0/xbox/j.iso", 120 * 2048, 7, true);
    pon("u1/xbox/j.iso", 120 * 2048, 7, true);
    pon("sd/j.iso", 120 * 2048, 9, true);
    char p[300], q[300];
    snprintf(p, sizeof(p), "%s/u0/xbox/j.iso", g_base);
    snprintf(q, sizeof(q), "%s/sd/j.iso", g_base);
    pone("u0");
    XDisc d, s;
    assert(xdisc_open(&d, p) && d.sello && xdisc_open(&s, q) && !s.sello);
    assert(xdisc_image_size(&d) == 120 * 2048 && d.id != s.id);
    mira(&d, 7);
    mira(&s, 9);
    assert(!g_esperas && !g_yas);
    /* se quita y vuelve con otro nombre, a las 5 vueltas */
    pone("");
    g_vuelve_en = 4, g_vuelve_como = "u1";
    mira(&d, 7);
    assert(g_esperas == 5 && g_yas == 1 && strstr(d.ruta, "/u1/"));
    /* se durmió la consola: otra vez la misma, ya puesta */
    pone("u1");
    g_esperas = 0;
    mira(&d, 7);
    assert(!g_esperas && d.sello == g_sello);
    /* una lectura que falla con la memoria puesta: se abre otra vez */
    int nada = open("/dev/null", O_RDONLY);
    assert(dup2(nada, d.fd) == d.fd);
    close(nada);
    mira(&d, 7);
    assert(!g_esperas);
    /* otro hilo espera a la memoria con el candado tomado: este lo sabe */
    pone("");
    g_d = d;
    g_vuelve_en = -1;
    pthread_t th;
    pthread_create(&th, NULL, otro, NULL);
    while (!__atomic_load_n(&g_esperas, __ATOMIC_RELAXED)) {
        usleep(100);
    }
    pthread_t th2;
    pthread_create(&th2, NULL, otro, NULL);
    while (!__atomic_load_n(&g_atiende, __ATOMIC_RELAXED)) {
        usleep(100);
    }
    pone("u1");
    pthread_join(th, NULL);
    pthread_join(th2, NULL);
    d = g_d;
    g_esperas = 0;
    /* fuera de la imagen no es culpa de la memoria: no se espera */
    uint8_t b[4096];
    g_yas = 0;
    assert(!xdisc_read_abs(&d, 119 * 2048, b, sizeof(b)) && !g_esperas && !g_yas);
    /* la de la SD, aunque no haya memoria */
    pone("");
    mira(&s, 9);
    assert(!g_esperas);
    /* se dejó de esperar: falla ya, y las que siguen también, sin esperar otra vez */
    g_dejar = true;
    assert(!xdisc_read_abs(&d, 40 * 2048, b, sizeof(b)) && g_esperas == 1 && d.dejado);
    assert(!xdisc_read_abs(&d, 40 * 2048, b, sizeof(b)) && g_esperas == 1);
    xdisc_close(&d);
    /* al abrirla otra vez, todo de nuevo */
    g_dejar = false;
    pone("u0");
    assert(xdisc_open(&d, p));
    mira(&d, 7);
    /* volvió otra memoria, con otra ISO del mismo nombre: no es esa */
    pon("u1/xbox/j.iso", 121 * 2048, 8, true);
    pone("u1");
    g_esperas = 0, g_vuelve_en = 2, g_vuelve_como = "u0";
    mira(&d, 7);
    assert(g_esperas == 3);
    xdisc_close(&d);
    xdisc_close(&s);

    snprintf(p, sizeof(p), "rm -rf %s", g_base);
    assert(system(p) == 0);
    puts("memusb: todo bien");
    return 0;
}
