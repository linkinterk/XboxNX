/*
 * XboxNX — juegos en una memoria USB (ver memusb.h)
 */
#define _GNU_SOURCE
#include "memusb.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include "disc.h"

/* ---- buscar las ISO ---- */

#define CARPETAS 400   /* un disco con medio Windows adentro: hasta aquí */
#define HONDO 3
#define MS_MAX 5000

typedef struct Carpeta {
    char ruta[224];
    uint8_t hondo;
    bool antes, vista;
} Carpeta;

static bool es_iso(const char *n)
{
    const char *p = strrchr(n, '.');
    return p && (!strcasecmp(p, ".iso") || !strcasecmp(p, ".xiso")) && !xdisc_is_tail_part(n);
}

static bool suena(const char *n)
{
    static const char *const k[] = {"xbox", "juego", "game", "iso", "rom", "jogo", "jeux", "spiel", "gioc"};
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (strcasestr(n, k[i])) {
            return true;
        }
    }
    return false;
}

static bool sobra(const char *n)
{
    static const char *const k[] = {"System Volume Information", "Windows", "Program Files", "Program Files (x86)",
                                    "ProgramData", "Android", "Nintendo", "atmosphere", "node_modules"};
    if (n[0] == '.' || n[0] == '$') {
        return true;
    }
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (!strcasecmp(n, k[i])) {
            return true;
        }
    }
    return false;
}

static unsigned ms_de(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (unsigned)((b.tv_sec - a->tv_sec) * 1000 + (b.tv_nsec - a->tv_nsec) / 1000000);
}

int memusb_recorre(const char *raiz, MemusbIso *out, int max)
{
    Carpeta *c = calloc(CARPETAS, sizeof(*c));
    int nc = 0, n = 0;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!c) {
        return 0;
    }
    if (snprintf(c[0].ruta, sizeof(c[0].ruta), "%s", raiz) < (int)sizeof(c[0].ruta)) {
        nc = 1;
    }
    while (n < max && ms_de(&t0) < MS_MAX) {
        int i = -1;
        for (int j = 0; j < nc; j++) { /* la que sigue: las que suenan a juegos, antes */
            if (!c[j].vista && (i < 0 || (c[j].antes && !c[i].antes))) {
                i = j;
            }
        }
        if (i < 0) {
            break;
        }
        c[i].vista = true;
        char p[sizeof(c[0].ruta) + 260];
        /* la raíz de un aparato es "ums0:/"; las demás, sin la barra final */
        size_t l = strlen(c[i].ruta);
        snprintf(p, sizeof(p), "%s%s", c[i].ruta, l && c[i].ruta[l - 1] == ':' ? "/" : "");
        DIR *d = opendir(p);
        struct dirent *e;
        while (d && n < max && (e = readdir(d))) {
            const char *nom = e->d_name;
            if (nom[0] == '.') { /* también los "._juego.iso" que deja una Mac */
                continue;
            }
            bool iso = es_iso(nom);
            if (!iso && (e->d_type == DT_REG || c[i].hondo >= HONDO || nc == CARPETAS || sobra(nom))) {
                continue;
            }
            struct stat st;
            snprintf(p, sizeof(p), "%s/%s", c[i].ruta, nom);
            if (e->d_type == DT_DIR && !iso) {
                st.st_mode = S_IFDIR;
            } else if (stat(p, &st) != 0) {
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                if (c[i].hondo < HONDO && nc < CARPETAS && !sobra(nom) && strlen(p) < sizeof(c[0].ruta)) {
                    memcpy(c[nc].ruta, p, strlen(p) + 1);
                    c[nc].hondo = (uint8_t)(c[i].hondo + 1);
                    c[nc++].antes = c[i].antes || suena(nom);
                }
            } else if (iso && strlen(nom) < sizeof(out[0].file)) {
                snprintf(out[n].dir, sizeof(out[n].dir), "%s", c[i].ruta);
                memcpy(out[n].file, nom, strlen(nom) + 1);
                out[n++].size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
            }
        }
        if (d) {
            closedir(d);
        }
    }
    free(c);
    return n;
}

/* ---- lo que está puesto ---- */

#define APARATOS 8

typedef struct Aparato {
    char name[32];    /* "ums0:" */
    int id;
    unsigned lun, parte;
    unsigned sello;
    const char *tipo;
    uint64_t cabe;
} Aparato;

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static Aparato g_ap[APARATOS];
static int g_n;
static unsigned g_cambios;

/* En qué puesto va el aparato de esa ruta (con g_mx tomado) */
static int de_ruta(const char *ruta)
{
    for (int i = 0; i < g_n; i++) {
        size_t l = strlen(g_ap[i].name);
        if (l && !strncmp(ruta, g_ap[i].name, l)) {
            return i;
        }
    }
    return -1;
}

unsigned memusb_cambios(void) { return __atomic_load_n(&g_cambios, __ATOMIC_ACQUIRE); }

int memusb_n(void)
{
    pthread_mutex_lock(&g_mx);
    int n = g_n;
    pthread_mutex_unlock(&g_mx);
    return n;
}

unsigned memusb_sello(const char *ruta)
{
    pthread_mutex_lock(&g_mx);
    int i = de_ruta(ruta);
    unsigned s = i < 0 ? 0 : g_ap[i].sello;
    pthread_mutex_unlock(&g_mx);
    return s;
}

const char *memusb_cual(const char *ruta, char *out, size_t cap)
{
    pthread_mutex_lock(&g_mx);
    int i = de_ruta(ruta);
    if (i < 0) {
        snprintf(out, cap, "%s", "");
    } else {
        snprintf(out, cap, "%s, %u GB", g_ap[i].tipo, (unsigned)(g_ap[i].cabe / 1000000000u));
    }
    pthread_mutex_unlock(&g_mx);
    return out;
}

bool memusb_busca(char *ruta, size_t cap, uint64_t size)
{
    const char *dentro = strchr(ruta, ':');
    if (!dentro) {
        return false;
    }
    char names[APARATOS][32], p[600], q[600];
    pthread_mutex_lock(&g_mx);
    int n = g_n;
    for (int i = 0; i < n; i++) {
        memcpy(names[i], g_ap[i].name, sizeof(names[i]));
    }
    pthread_mutex_unlock(&g_mx);
    snprintf(q, sizeof(q), "%s", dentro + 1);
    for (int i = 0; i < n; i++) {
        struct stat st;
        int l = snprintf(p, sizeof(p), "%s%s", names[i], q);
        if (l > 0 && (size_t)l < cap && (size_t)l < sizeof(p) && stat(p, &st) == 0 && (uint64_t)st.st_size == size) {
            memcpy(ruta, p, (size_t)l + 1);
            return true;
        }
    }
    return false;
}

int memusb_isos(MemusbIso *out, int max)
{
    char names[APARATOS][32];
    pthread_mutex_lock(&g_mx);
    int ap = g_n, n = 0;
    for (int i = 0; i < ap; i++) {
        memcpy(names[i], g_ap[i].name, sizeof(names[i]));
    }
    pthread_mutex_unlock(&g_mx);
    for (int i = 0; i < ap && n < max; i++) {
        n += memusb_recorre(names[i], out + n, max - n);
    }
    return n;
}

#ifdef __SWITCH__
#include "usbms/usbhsfs.h"

static bool g_abierto;

/* En el hilo de la biblioteca, cada vez que algo se conecta o se quita. Los que
 * siguen puestos conservan su número. */
static void cambio(const UsbHsFsDevice *dev, u32 cuantos, void *nada)
{
    (void)nada;
    static unsigned sellos;
    Aparato a[APARATOS];
    int n = 0;
    memset(a, 0, sizeof(a));
    pthread_mutex_lock(&g_mx);
    for (u32 i = 0; dev && i < cuantos && n < APARATOS; i++) {
        Aparato *x = &a[n++];
        snprintf(x->name, sizeof(x->name), "%s", dev[i].name);
        x->id = dev[i].usb_if_id;
        x->lun = dev[i].lun;
        x->parte = dev[i].fs_idx;
        x->tipo = LIBUSBHSFS_FS_TYPE_STR(dev[i].fs_type);
        x->cabe = dev[i].capacity;
        for (int j = 0; j < g_n; j++) {
            if (!strcmp(g_ap[j].name, x->name) && g_ap[j].id == x->id && g_ap[j].lun == x->lun && g_ap[j].parte == x->parte) {
                x->sello = g_ap[j].sello;
            }
        }
        if (!x->sello) {
            x->sello = ++sellos;
        }
    }
    memcpy(g_ap, a, sizeof(g_ap));
    g_n = n;
    pthread_mutex_unlock(&g_mx);
    __atomic_add_fetch(&g_cambios, 1, __ATOMIC_RELEASE);
}

void memusb_abre(void)
{
    if (g_abierto) {
        return;
    }
    /* solo para leer: quitarla sin avisar no le hace daño */
    usbHsFsSetFileSystemMountFlags(UsbHsFsMountFlags_ReadOnly | UsbHsFsMountFlags_ShowHiddenFiles | UsbHsFsMountFlags_IgnoreCaseSensitivity);
    usbHsFsSetPopulateCallback(cambio, NULL);
    g_abierto = R_SUCCEEDED(usbHsFsInitialize(0));
}

void memusb_cierra(void)
{
    if (g_abierto) {
        g_abierto = false;
        usbHsFsExit();
        pthread_mutex_lock(&g_mx);
        g_n = 0;
        pthread_mutex_unlock(&g_mx);
    }
}
#else
void memusb_abre(void) {}
void memusb_cierra(void) {}
#endif
