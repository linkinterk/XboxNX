/*
 * XboxNX — pasar juegos a la consola por Wi-Fi (v0.20.30). Ver recibir.h.
 *
 * Un hilo atiende la red (poll, sin bloquearse nunca: la Switch tiene muy
 * pocas sesiones de red y una llamada que espera ocupa una) y, por cada juego
 * que llega, otro escribe en la tarjeta. Entre los dos, NTROZOS trozos: la red
 * y la tarjeta trabajan a la vez.
 *
 * v0.20.45: un .zip o un .7z llega igual, queda como juego.zip.listo, y otro
 * hilo saca la ISO (descomprime.c) y lo borra.
 */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include "recibir.h"
#include "idioma.h"
#include "descomprime.h"
#include "disc.h"
#include "recibir_pagina.h"
#include "insignia_pagina.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch.h>
#include "net.h"
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define TROZO (2u << 20)
#define NTROZOS 4u
#define NSUB 2         /* juegos llegando a la vez */
#define NCON 12
#define NPARTES 8      /* disc.c lee hasta juego.8.iso */
#define COLA 65536u    /* lo último que ya está, para saber si es el mismo archivo */

enum { C_LIBRE, C_WEB, C_FTP };
enum { W_LEE, W_CUERPO, W_CHICO, W_ESPERA, W_MANDA, W_CIERRA };
enum { D_NADA, D_LISTA, D_SUBE, D_ESPERA };

typedef struct Sub {
    bool usada;
    char nombre[REC_NOMBRE];
    uint64_t total;                   /* 0: no se sabe */
    uint64_t recibido;                /* contando lo que ya había */
    uint64_t antes;                   /* para medir la velocidad */
    bool cambiar;                     /* hay otro con ese nombre: se reemplaza */
    bool huerfana;                    /* se cortó: nadie espera la respuesta */
    uint8_t *buf[NTROZOS];
    size_t len[NTROZOS];
    size_t lleno;                     /* del trozo que se está llenando */
    int fd;
    unsigned parte;                   /* la .parte en la que va (1...) */
    uint64_t en_parte;
    bool grande;                      /* la tarjeta admite archivos de más de 4 GB */
    pthread_t th;
    /* con mx: */
    pthread_mutex_t mx;
    pthread_cond_t cv;
    unsigned puesto, sacado;
    bool fin, entero, acabo, fallo, listo;
    bool comprimido;                  /* v0.20.45: llegó un .zip o .7z y falta sacarle la ISO */
    char nota[120];
    _Atomic uint64_t escrito;         /* ya en la tarjeta, contando lo que había */
} Sub;

typedef struct Con {
    int tipo, fd, fase;
    uint64_t visto;                   /* la última vez que pasó algo (ms) */
    char in[8192];
    size_t nin;
    char *out;                        /* lo que falta mandar */
    size_t nout, pout;
    Sub *sub;
    uint64_t falta;                   /* del cuerpo */
    uint8_t *chico;                   /* v0.20.33: un dato de Insignia, que cabe en la memoria */
    size_t nchico;
    char dato[32];
    bool foto;                        /* v0.20.81: es una imagen de fondo, con el nombre en lista */
    /* FTP */
    int pfd, dfd, que;
    char *lista;
    size_t nlista, plista;
    uint64_t rest;
    bool adios;
} Con;

static struct {
    bool on;
    _Atomic bool quit;
    pthread_t th;
    char dir[256], version[24], insignia[256];
    int web, ftp;
    Con con[NCON];
    Sub sub[NSUB];
    int llegaron;
    uint64_t ultimo;                  /* dónde terminó el último tramo */
    unsigned lineas;                  /* de recibir.txt */
    char ip_visto[24];
    pthread_mutex_t mx;               /* lo que ve la pantalla */
    RecInfo info;
    char fondos[256], fondo[REC_NOMBRE]; /* v0.20.81: la carpeta de las imágenes, y la última que llegó */
} R = {.web = -1, .ftp = -1, .mx = PTHREAD_MUTEX_INITIALIZER};

static struct {
    int web, ftp;
    uint64_t tope;                    /* de cada archivo en FAT32: 4 GB menos 16 MB */
    bool fat32;
} P = {REC_WEB, REC_FTP, 0xFF000000ull, false};

void recibir_prueba(int web, int ftp, uint64_t trozo, bool fat32)
{
    P.web = web, P.ftp = ftp, P.tope = trozo, P.fat32 = fat32;
}

/* v0.20.45: lo que llegó comprimido */
#define NABRE 8
typedef struct Abre {
    char nombre[REC_NOMBRE], iso[REC_NOMBRE], nota[120];
    RecEstado estado;                 /* REC_ABRIENDO, REC_LISTO, REC_MAL o REC_CORTADO */
    uint64_t hecho, total;
} Abre;
static struct {
    bool on;                          /* hay un hilo (lo sabe solo el de la red) */
    pthread_t th;
    _Atomic bool para, acabo;
    bool mirar;                       /* buscar en la carpeta si hay otro */
    uint64_t antes;
    char nombre[REC_NOMBRE];
    Sub s;                            /* la ISO que va saliendo */
    unsigned sacadas;
    bool habia, guarda;               /* ya estaba esa ISO; no borrar lo que llegó */
    char nota[120], iso[REC_NOMBRE];
    Abre que[NABRE];                  /* cómo le fue a cada uno, para la página (con R.mx) */
} X;

/* v0.20.38: las otras consolas (solo del hilo de la red; la pantalla ve R.info) */
static struct {
    int fd, puerto;
    uint32_t id, difusion;            /* a todos los de esta red (orden de la red) */
    uint64_t dijo;
    char nombre[40];
    int n;
    struct { RecOtra o; uint32_t id; uint64_t visto; } v[REC_OTRAS];
} V = {.fd = -1, .puerto = REC_VOZ};

void recibir_prueba_voz(int puerto, const char *difusion, const char *nombre)
{
    V.puerto = puerto;
    V.difusion = inet_addr(difusion);
    snprintf(V.nombre, sizeof(V.nombre), "%s", nombre);
}

static uint64_t ahora(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* v0.20.46: los hilos de pthread nacen con la prioridad más baja (0x3B; un número
 * mayor es menos). La red y la tarjeta casi siempre esperan: van por delante del
 * que descomprime, que usa todo el procesador que le den, en cualquier núcleo. Al
 * revés, como en la 0.20.45, la página se quedaba sin respuesta. */
#define PRIO_RED 0x2D
#define PRIO_TARJETA 0x2E
#define PRIO_ABRE 0x3B
static void nucleo(int c, uint32_t mascara, uint32_t prio)
{
#ifdef __SWITCH__
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, c, mascara);
    svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
#else
    (void)c, (void)mascara, (void)prio;
#endif
}

/* v0.20.37, recibir.txt: qué pasó con cada envío (se empieza de nuevo cada vez
 * que se abre la pantalla), para ver por qué se cortó. */
#ifdef __SWITCH__
#define REGISTRO "sdmc:/switch/XboxNX/recibir.txt"
#endif
#define apunta recibir_apunta
void recibir_apunta(const char *f, ...)
{
#ifdef REGISTRO
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx);
    FILE *o = R.lineas < 400 ? fopen(REGISTRO, R.lineas ? "a" : "w") : NULL;
    R.lineas++;
    if (o) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        fprintf(o, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
        va_list v;
        va_start(v, f);
        vfprintf(o, f, v);
        va_end(v);
        fputc('\n', o);
        fclose(o);
    }
    pthread_mutex_unlock(&mx);
#else
    (void)f;
#endif
}

/* ---- nombres y archivos ----
 * En la Switch, un archivo abierto para escribir no se puede abrir otra vez, y
 * stat lo abre para mirar cuánto mide: con uno que se está escribiendo, falla. */

static const char *extension(const char *n)
{
    const char *d = strrchr(n, '.');
    return d && (!strcasecmp(d, ".iso") || !strcasecmp(d, ".xiso")) ? d : NULL;
}

static bool nombre_sano(const char *s, char *o)
{
    for (const char *p = s; *p; p++) { /* sin carpetas */
        if (*p == '/' || *p == '\\') {
            s = p + 1;
        }
    }
    while (*s == ' ') {
        s++;
    }
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') {
        n--;
    }
    if (!n || n > REC_NOMBRE - 20 || s[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        o[i] = (unsigned char)s[i] < 32 || s[i] == 127 || strchr("<>:\"|?*", s[i]) ? '_' : s[i];
    }
    o[n] = 0;
    return true;
}

bool recibir_nombre(const char *s, char *o)
{
    if (!nombre_sano(s, o)) {
        return false;
    }
    const char *e = extension(o);
    return (e && e != o) || arc_nombre(o);
}

static void ruta(char *o, size_t cap, const char *n) { snprintf(o, cap, "%s/%s", R.dir, n); }

static void ruta_parte(char *o, size_t cap, const char *n, unsigned k)
{
    if (k == 1) {
        snprintf(o, cap, "%s/%s.parte", R.dir, n);
    } else {
        snprintf(o, cap, "%s/%s.parte%u", R.dir, n, k);
    }
}

/* v0.20.45: juego.zip ya entero, esperando a que se saque la ISO */
static void ruta_listo(char *o, size_t cap, const char *n, unsigned k)
{
    if (k == 1) {
        snprintf(o, cap, "%s/%s.listo", R.dir, n);
    } else {
        snprintf(o, cap, "%s/%s.listo%u", R.dir, n, k);
    }
}

/* juego.iso, trozo k: juego.k.iso */
static void ruta_trozo(char *o, size_t cap, const char *n, unsigned k)
{
    const char *e = extension(n);
    snprintf(o, cap, "%s/%.*s.%u%s", R.dir, (int)(e - n), n, k, e);
}

/* ¿ya es un trozo suelto (juego.1.iso, juego.2.iso...)? */
static bool es_trozo(const char *n)
{
    const char *e = extension(n);
    return e && e - n >= 3 && e[-2] == '.' && e[-1] >= '1' && e[-1] <= '8';
}

static bool mide(const char *p, uint64_t *t)
{
    struct stat st;
    if (stat(p, &st) != 0 || S_ISDIR(st.st_mode)) {
        return false;
    }
    *t = (uint64_t)st.st_size;
    return true;
}

/* Lo que hay a medias de un juego; *partes: en cuántos archivos (0: nada). */
static uint64_t a_medias(const char *n, unsigned *partes)
{
    uint64_t sum = 0, t;
    char p[512];
    unsigned k = 0;
    while (k < NPARTES && (ruta_parte(p, sizeof(p), n, k + 1), mide(p, &t))) {
        sum += t;
        k++;
    }
    *partes = k;
    return sum;
}

/* El juego ya entero en la tarjeta (en uno o en varios archivos). */
static bool entero(const char *n, uint64_t *t)
{
    char p[512];
    const bool arc = arc_nombre(n);
    ruta(p, sizeof(p), n);
    if (!arc && mide(p, t)) {
        return true;
    }
    uint64_t x;
    *t = 0;
    unsigned k = 0;
    while (k < NPARTES && ((arc ? ruta_listo : ruta_trozo)(p, sizeof(p), n, k + 1), mide(p, &x))) {
        *t += x;
        k++;
    }
    return k > 0;
}

static void borra_medias(const char *n)
{
    char p[512];
    for (unsigned k = 1; k <= NPARTES; k++) {
        ruta_parte(p, sizeof(p), n, k);
        remove(p);
    }
}

static void borra_listo(const char *n)
{
    char p[512];
    for (unsigned k = 1; k <= NPARTES; k++) {
        ruta_listo(p, sizeof(p), n, k);
        remove(p);
    }
}

static uint64_t libre(void)
{
    struct statvfs v;
    return statvfs(R.dir, &v) == 0 ? (uint64_t)v.f_bavail * v.f_frsize : 0;
}

/* FNV-1a de los últimos COLA bytes de lo que hay a medias (que mide t en total). */
static uint32_t cola(const char *n, unsigned partes, uint64_t t)
{
    uint32_t h = 2166136261u;
    uint8_t *b = malloc(COLA);
    uint64_t saltar = t > COLA ? t - COLA : 0, m;
    char p[512];
    for (unsigned k = 1; b && k <= partes; k++) {
        ruta_parte(p, sizeof(p), n, k);
        if (!mide(p, &m) || saltar >= m) {
            saltar -= saltar >= m ? m : 0;
            continue;
        }
        int fd = open(p, O_RDONLY);
        ssize_t r = fd >= 0 && lseek(fd, (off_t)saltar, SEEK_SET) >= 0 ? 1 : 0;
        while (r > 0 && (r = read(fd, b, COLA)) > 0) {
            for (ssize_t i = 0; i < r; i++) {
                h = (h ^ b[i]) * 16777619u;
            }
        }
        if (fd >= 0) {
            close(fd);
        }
        saltar = 0;
    }
    free(b);
    return h;
}

/* ---- lo que ve la pantalla ---- */

/* El de ese nombre, y si no está, uno nuevo arriba (con R.mx). */
static RecItem *item(const char *n)
{
    RecInfo *f = &R.info;
    for (int i = 0; i < f->n; i++) {
        if (!strcmp(f->item[i].nombre, n)) {
            return &f->item[i];
        }
    }
    f->n = f->n < REC_ITEMS ? f->n + 1 : REC_ITEMS;
    memmove(&f->item[1], &f->item[0], (size_t)(f->n - 1) * sizeof(f->item[0]));
    memset(&f->item[0], 0, sizeof(f->item[0]));
    snprintf(f->item[0].nombre, sizeof(f->item[0].nombre), "%s", n);
    return &f->item[0];
}

static void anota(const Sub *s, RecEstado e, const char *nota)
{
    pthread_mutex_lock(&R.mx);
    RecItem *t = item(s->nombre);
    t->total = s->total;
    t->hecho = s->recibido;
    t->estado = e;
    if (e != REC_LLEGANDO) {
        t->mbs = 0;
    }
    snprintf(t->nota, sizeof(t->nota), "%s", nota);
    pthread_mutex_unlock(&R.mx);
}

/* ---- a la tarjeta ---- */

/* Al llegar al tope de FAT32: ¿la tarjeta deja crecer el archivo? (exFAT) Si
 * no, lo que sigue va en otro. */
static bool agranda(Sub *s)
{
    off_t prueba = (off_t)(P.tope + 0x1100000ull); /* 4 GB y 1 MB */
    struct stat st;
    bool si = !P.fat32 && ftruncate(s->fd, prueba) == 0 && fstat(s->fd, &st) == 0 && st.st_size == prueba;
    if (ftruncate(s->fd, (off_t)s->en_parte) != 0 && si) {
        return false;
    }
    if (si) {
        s->grande = true;
        return true;
    }
    close(s->fd);
    s->fd = -1;
    if (s->parte >= NPARTES) {
        snprintf(s->nota, sizeof(s->nota), TR("Es demasiado grande"));
        return false;
    }
    char p[512];
    ruta_parte(p, sizeof(p), s->nombre, ++s->parte);
    s->en_parte = 0;
    s->fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    return s->fd >= 0;
}

/* v0.20.37: la tarjeta falló al escribir: otra vez el archivo, en donde iba. */
static bool reabre(Sub *s)
{
    char p[512];
    if (s->fd >= 0) {
        close(s->fd);
    }
    ruta_parte(p, sizeof(p), s->nombre, s->parte);
    s->fd = open(p, O_WRONLY);
    return s->fd >= 0 && lseek(s->fd, 0, SEEK_END) >= (off_t)s->en_parte && ftruncate(s->fd, (off_t)s->en_parte) == 0 &&
           lseek(s->fd, (off_t)s->en_parte, SEEK_SET) == (off_t)s->en_parte;
}

static bool escribe(Sub *s, const uint8_t *b, size_t n)
{
    unsigned fallas = 0;
    while (n) {
        if (!s->grande && s->en_parte >= P.tope && !agranda(s)) {
            break;
        }
        size_t q = !s->grande && s->en_parte + n > P.tope ? (size_t)(P.tope - s->en_parte) : n;
        ssize_t r = write(s->fd, b, q);
        if (r <= 0) { /* v0.20.37: a veces es de un momento: hasta 5 veces, unos 5 segundos */
            int e = errno;
            apunta("%s: la tarjeta no escribió en %llu (error %d, intento %u)", s->nombre, (unsigned long long)s->escrito, e, fallas + 1);
            if (e == ENOSPC || fallas >= 5) {
                errno = e;
                break;
            }
            usleep(150000u << fallas++);
            if (!reabre(s)) {
                apunta("%s: no se volvió a abrir (error %d)", s->nombre, errno);
            }
            continue;
        }
        fallas = 0;
        b += r;
        n -= (size_t)r;
        s->en_parte += (uint64_t)r;
        s->escrito += (uint64_t)r;
    }
    if (n && !s->nota[0]) {
        snprintf(s->nota, sizeof(s->nota), "%s",
                 errno == ENOSPC || libre() < n ? TR("La tarjeta SD está llena") : TR("No se pudo escribir en la tarjeta SD"));
    }
    return !n;
}

/* ---- v0.20.45: comprimidos ---- */

/* Los archivos de R.dir que forman uno solo (por la tarjeta en FAT32), seguidos. */
typedef struct Junto {
    int fd[NPARTES];
    uint64_t mide[NPARTES];
    unsigned n;
} Junto;

static bool junto_lee(void *u, uint64_t off, void *b, size_t n)
{
    Junto *j = u;
    uint8_t *o = b;
    for (unsigned k = 0; k < j->n && n; k++) {
        if (off >= j->mide[k]) {
            off -= j->mide[k];
            continue;
        }
        while (n && off < j->mide[k]) {
            size_t q = n > j->mide[k] - off ? (size_t)(j->mide[k] - off) : n;
            ssize_t r = lseek(j->fd[k], (off_t)off, SEEK_SET) == (off_t)off ? read(j->fd[k], o, q) : -1;
            if (r <= 0) {
                return false;
            }
            o += r, off += (uint64_t)r, n -= (size_t)r;
        }
        off = 0;
    }
    return !n;
}

static bool junto_abre(Junto *j, ArcFuente *f, const char *n, void (*donde)(char *, size_t, const char *, unsigned))
{
    char p[512];
    j->n = 0;
    *f = (ArcFuente){j, 0, junto_lee};
    while (j->n < NPARTES && (donde(p, sizeof(p), n, j->n + 1), mide(p, &j->mide[j->n]))) {
        j->fd[j->n] = open(p, O_RDONLY);
        if (j->fd[j->n] < 0) {
            break;
        }
        f->largo += j->mide[j->n++];
    }
    return j->n > 0;
}

static void junto_cierra(Junto *j)
{
    while (j->n) {
        close(j->fd[--j->n]);
    }
}

/* Llegó un comprimido: ¿está hasta el final? Queda esperando su turno. */
static bool termina_arc(Sub *s)
{
    char a[512], b[512];
    Junto j;
    ArcFuente f;
    bool bien = junto_abre(&j, &f, s->nombre, ruta_parte) && arc_completo(&f);
    junto_cierra(&j);
    if (!bien) {
        const char *q = strrchr(s->nombre, '.') + 1;
        if (s->total) { /* llegó tal como está en la computadora: volver a mandarlo no lo arregla */
            borra_medias(s->nombre);
            snprintf(s->nota, sizeof(s->nota), TR("Ese %s está dañado o incompleto: no se puede descomprimir"), q);
            return true;
        }
        snprintf(s->nota, sizeof(s->nota), TR("Quedó incompleto"));
        return false;
    }
    borra_listo(s->nombre);
    for (unsigned k = 1; k <= s->parte; k++) {
        ruta_parte(a, sizeof(a), s->nombre, k);
        ruta_listo(b, sizeof(b), s->nombre, k);
        if (rename(a, b) != 0) {
            snprintf(s->nota, sizeof(s->nota), TR("No se pudo ponerle su nombre"));
            return false;
        }
    }
    s->comprimido = true;
    return true;
}

/* Llegó todo: con su nombre de verdad, y se mira que la imagen esté completa. */
static bool termina(Sub *s)
{
    char a[512], b[512];
    uint64_t t;
    if (arc_nombre(s->nombre)) {
        return termina_arc(s);
    }
    if (entero(s->nombre, &t)) {
        if (!s->cambiar) {
            snprintf(s->nota, sizeof(s->nota), TR("Ya había un juego con ese nombre"));
            return false;
        }
        ruta(b, sizeof(b), s->nombre);
        remove(b);
        for (unsigned k = 1; !es_trozo(s->nombre) && k <= NPARTES; k++) {
            ruta_trozo(b, sizeof(b), s->nombre, k);
            if (remove(b) != 0) {
                break;
            }
        }
    }
    for (unsigned k = 1; k <= s->parte; k++) {
        ruta_parte(a, sizeof(a), s->nombre, k);
        if (s->parte == 1) {
            ruta(b, sizeof(b), s->nombre);
        } else {
            ruta_trozo(b, sizeof(b), s->nombre, k);
        }
        if (rename(a, b) != 0) {
            snprintf(s->nota, sizeof(s->nota), TR("No se pudo ponerle su nombre"));
            return false;
        }
    }
    if (es_trozo(s->nombre)) {
        return true;
    }
    XDisc d;
    if (s->parte > 1) {
        ruta_trozo(b, sizeof(b), s->nombre, 1);
    } else {
        ruta(b, sizeof(b), s->nombre);
    }
    if (!xdisc_open(&d, b)) {
        snprintf(s->nota, sizeof(s->nota), TR("Llegó, pero no parece una ISO de Xbox original"));
        return true;
    }
    uint64_t fin = xdisc_fin(&d), hay = xdisc_image_size(&d);
    xdisc_close(&d);
    if (hay >= fin) {
        return true;
    }
    unsigned faltan = (unsigned)((fin - hay) >> 20) + 1;
    if (s->total) { /* llegó tal como está en la computadora */
        snprintf(s->nota, sizeof(s->nota), TR("La ISO original está incompleta: le faltan %u MB"), faltan);
        return true;
    }
    /* por FTP no se sabe cuánto medía: se cortó. Otra vez a medias, para seguir */
    for (unsigned k = 1; k <= s->parte; k++) {
        ruta_parte(a, sizeof(a), s->nombre, k);
        if (s->parte == 1) {
            ruta(b, sizeof(b), s->nombre);
        } else {
            ruta_trozo(b, sizeof(b), s->nombre, k);
        }
        rename(b, a);
    }
    snprintf(s->nota, sizeof(s->nota), TR("Quedó incompleto: faltan %u MB"), faltan);
    return false;
}

static void *escritor(void *arg)
{
    Sub *s = arg;
    nucleo(2, 1u << 2, PRIO_TARJETA);
    for (;;) {
        pthread_mutex_lock(&s->mx);
        while (s->sacado == s->puesto && !s->fin) {
            pthread_cond_wait(&s->cv, &s->mx);
        }
        bool nada = s->sacado == s->puesto, mal = s->fallo;
        unsigned i = s->sacado % NTROZOS;
        pthread_mutex_unlock(&s->mx);
        if (nada) {
            break;
        }
        mal = mal || !escribe(s, s->buf[i], s->len[i]);
        pthread_mutex_lock(&s->mx);
        s->fallo = mal;
        s->sacado++;
        pthread_mutex_unlock(&s->mx);
    }
    if (s->fd >= 0 && close(s->fd) != 0) {
        s->fallo = true;
    }
    s->fd = -1;
    bool listo = !s->fallo && s->entero && termina(s);
    pthread_mutex_lock(&s->mx);
    s->listo = listo;
    s->fallo = s->fallo || (s->entero && !listo);
    s->acabo = true;
    pthread_mutex_unlock(&s->mx);
    return NULL;
}

static bool hay_sitio(Sub *s)
{
    pthread_mutex_lock(&s->mx);
    bool r = s->puesto - s->sacado < NTROZOS;
    pthread_mutex_unlock(&s->mx);
    return r;
}

static void entrega(Sub *s)
{
    pthread_mutex_lock(&s->mx);
    s->len[s->puesto % NTROZOS] = s->lleno;
    s->puesto++;
    s->lleno = 0;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mx);
}

/* No llega más. ent: está completo. */
static void sub_fin(Sub *s, bool ent)
{
    if (s->lleno) {
        entrega(s);
    }
    pthread_mutex_lock(&s->mx);
    s->entero = ent;
    s->fin = true;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mx);
}

static bool sub_mira(Sub *s, bool *fallo)
{
    pthread_mutex_lock(&s->mx);
    bool a = s->acabo;
    *fallo = s->fallo;
    pthread_mutex_unlock(&s->mx);
    return a;
}

/* v0.20.45: cómo va un comprimido, en la pantalla y para la página. iso: ya
 * quedó, y la línea pasa a llevar su nombre. */
static void abre_anota(const char *n, RecEstado e, const char *iso, const char *nota, uint64_t hecho, uint64_t total)
{
    pthread_mutex_lock(&R.mx);
    Abre *q = NULL;
    for (int i = 0; i < NABRE && !q; i++) {
        q = !strcmp(X.que[i].nombre, n) ? &X.que[i] : NULL;
    }
    if (!q) { /* el más viejo se olvida */
        memmove(&X.que[1], &X.que[0], (NABRE - 1) * sizeof(X.que[0]));
        q = &X.que[0];
        snprintf(q->nombre, sizeof(q->nombre), "%s", n);
    }
    q->estado = e, q->hecho = hecho, q->total = total;
    snprintf(q->iso, sizeof(q->iso), "%s", iso);
    snprintf(q->nota, sizeof(q->nota), "%s", nota);
    RecItem *t = item(n);
    t->estado = e, t->hecho = hecho, t->total = total, t->mbs = 0, t->quieto = 0;
    snprintf(t->nota, sizeof(t->nota), "%s", nota);
    if (e == REC_LISTO && iso[0]) {
        snprintf(t->nombre, sizeof(t->nombre), "%s", iso);
    }
    pthread_mutex_unlock(&R.mx);
}

/* Ya terminó su hilo: a la pantalla cómo quedó, y libre para otro. sigue: era
 * un tramo, y el que viene llega en otra petición. */
static void sub_suelta(Sub *s, bool sigue)
{
    pthread_join(s->th, NULL);
    if (s->comprimido) {
        s->recibido = s->total = s->escrito;
        apunta("%s: llegó entero, %llu; falta descomprimirlo", s->nombre, (unsigned long long)s->escrito);
        abre_anota(s->nombre, REC_ABRIENDO, "", "", 0, 0);
        X.mirar = true;
    } else if (s->listo) {
        R.llegaron++;
        s->recibido = s->escrito;
        s->total = s->escrito;
        apunta("%s: llegó entero, %llu %s", s->nombre, (unsigned long long)s->escrito, s->nota);
        anota(s, REC_LISTO, s->nota);
    } else if (s->fallo) {
        apunta("%s: mal en %llu: %s", s->nombre, (unsigned long long)s->escrito, s->nota);
        anota(s, REC_MAL, s->nota[0] ? s->nota : "No se pudo guardar");
    } else {
        s->recibido = s->escrito;
        R.ultimo = s->escrito;
        if (!sigue) {
            apunta("%s: se cortó en %llu", s->nombre, (unsigned long long)s->escrito);
        }
        anota(s, sigue ? REC_LLEGANDO : REC_CORTADO, "");
    }
    pthread_mutex_destroy(&s->mx);
    pthread_cond_destroy(&s->cv);
    s->usada = false;
}

static void con_corta(Con *c);

/* ¿Ese juego todavía se está guardando? El navegador volvió a intentar y el
 * envío de antes no se había dado por cortado: que termine ya. */
static bool sigue_guardando(const char *n)
{
    for (int i = 0; i < NSUB; i++) {
        if (R.sub[i].usada && !strcmp(R.sub[i].nombre, n)) {
            for (int k = 0; k < NCON; k++) {
                if (R.con[k].tipo && R.con[k].sub == &R.sub[i]) {
                    con_corta(&R.con[k]);
                }
            }
            return true;
        }
    }
    return false;
}

/* El hilo que escribe, con el archivo ya abierto (si no se puede, lo cierra). */
static bool sub_empieza(Sub *s, const char *n, uint64_t desde, uint64_t total, bool cambiar, int fd, unsigned partes, uint64_t en)
{
    uint8_t *b[NTROZOS];
    memcpy(b, s->buf, sizeof(b));
    memset(s, 0, sizeof(*s));
    memcpy(s->buf, b, sizeof(b));
    bool mem = true;
    for (unsigned i = 0; i < NTROZOS; i++) {
        s->buf[i] = s->buf[i] ? s->buf[i] : malloc(TROZO);
        mem = mem && s->buf[i];
    }
    snprintf(s->nombre, sizeof(s->nombre), "%s", n);
    s->total = total;
    s->recibido = s->antes = desde;
    s->escrito = desde;
    s->cambiar = cambiar;
    s->fd = fd;
    s->parte = partes;
    s->en_parte = en;
    s->grande = en > P.tope;
    pthread_mutex_init(&s->mx, NULL);
    pthread_cond_init(&s->cv, NULL);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    s->usada = mem && pthread_create(&s->th, &at, escritor, s) == 0;
    pthread_attr_destroy(&at);
    if (!s->usada) {
        close(fd);
    }
    return s->usada;
}

/* Un juego que empieza (o sigue) en el byte desde. NULL: por qué no, en *cod
 * (como los de HTTP) y err. */
static Sub *sub_abre(const char *n, uint64_t desde, uint64_t total, bool cambiar, int *cod, char *err, size_t cap)
{
    Sub *s = NULL;
    *cod = 503;
    if (sigue_guardando(n)) {
        snprintf(err, cap, TR("Un momento: terminando de guardar lo anterior"));
        return NULL;
    }
    if (X.on && (!strcmp(X.nombre, n) || (X.s.usada && !strcmp(X.s.nombre, n)))) {
        snprintf(err, cap, TR("Un momento: se está descomprimiendo uno con ese nombre"));
        return NULL;
    }
    for (int i = 0; i < NSUB; i++) {
        s = s ? s : R.sub[i].usada ? NULL : &R.sub[i];
    }
    if (!s) {
        snprintf(err, cap, TR("Ya están llegando %d juegos"), NSUB);
        return NULL;
    }
    *cod = 409;
    uint64_t t;
    if (!cambiar && entero(n, &t)) {
        snprintf(err, cap, TR("Ya hay un juego con ese nombre"));
        return NULL;
    }
    unsigned partes;
    if (desde == 0) {
        borra_medias(n);
    }
    if (a_medias(n, &partes) != desde) {
        snprintf(err, cap, TR("Lo que hay guardado mide otra cosa"));
        return NULL;
    }
    /* un comprimido y su ISO, que mide lo mismo o más, están los dos un rato */
    uint64_t lib = libre(), hace = total - (total ? desde : 0) + (arc_nombre(n) ? total : 0);
    if (hace > lib) {
        *cod = 507;
        snprintf(err, cap, TR("No cabe: faltan %.1f GB libres en la tarjeta SD%s"), (double)(hace - lib) / 1073741824.0 + 0.05,
                 arc_nombre(n) ? TR(", para el comprimido y su ISO") : "");
        return NULL;
    }
    char p[512];
    uint64_t en = 0;
    partes = partes ? partes : 1;
    ruta_parte(p, sizeof(p), n, partes);
    *cod = 500;
    /* v0.20.37: cuánto mide, antes de abrirlo. Al revés, en la Switch fallaba
     * siempre: ningún juego pasaba del primer tramo. */
    bool ok = !desde || mide(p, &en);
    int fd = ok ? open(p, O_WRONLY | O_CREAT, 0666) : -1;
    if (fd < 0 || lseek(fd, (off_t)en, SEEK_SET) != (off_t)en) {
        apunta("%s: no se pudo abrir para seguir en %llu (error %d)", n, (unsigned long long)desde, errno);
        snprintf(err, cap, TR("No se pudo escribir en la tarjeta SD"));
        if (fd >= 0) {
            close(fd);
        }
        return NULL;
    }
    if (!sub_empieza(s, n, desde, total, cambiar, fd, partes, en)) {
        snprintf(err, cap, TR("No hay memoria"));
        return NULL;
    }
    if (!desde || desde != R.ultimo) { /* no en cada tramo */
        apunta("%s: empieza en %llu de %llu", n, (unsigned long long)desde, (unsigned long long)total);
    }
    anota(s, REC_LLEGANDO, "");
    return s;
}

/* ---- v0.20.45: sacar la ISO de un comprimido ---- */

static int abre_quiere(void *u, const char *nombre, uint64_t largo)
{
    char n[REC_NOMBRE], b[REC_NOMBRE], p[512];
    uint64_t t;
    (void)u;
    if (!recibir_nombre(nombre, n) || !extension(n)) {
        return 0;
    }
    snprintf(b, sizeof(b), "%s", n);
    for (int i = 2; entero(n, &t); i++) {
        if (t == largo || i > 9) {
            X.habia = true;
            snprintf(X.iso, sizeof(X.iso), "%s", n);
            return 0;
        }
        const char *e = extension(b); /* hay otro con ese nombre y distinto tamaño: los dos se quedan */
        snprintf(n, sizeof(n), "%.*s (%d)%s", (int)(e - b), b, i, e);
    }
    pthread_mutex_lock(&R.mx);
    bool llega = false;
    for (int i = 0; i < NSUB; i++) {
        llega |= R.sub[i].usada && !strcmp(R.sub[i].nombre, n);
    }
    pthread_mutex_unlock(&R.mx);
    X.guarda = true;
    if (llega) {
        snprintf(X.nota, sizeof(X.nota), TR("Está llegando otro con el mismo nombre que la ISO"));
        return -1;
    }
    borra_medias(n);
    uint64_t lib = libre();
    if (largo + (16u << 20) > lib) {
        snprintf(X.nota, sizeof(X.nota), TR("La ISO no cabe: faltan %.1f GB libres. Haz sitio y vuelve a abrir esta pantalla"),
                 (double)(largo + (16u << 20) - lib) / 1073741824.0 + 0.05);
        return -1;
    }
    ruta_parte(p, sizeof(p), n, 1);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 || !sub_empieza(&X.s, n, 0, largo, false, fd, 1, 0)) {
        snprintf(X.nota, sizeof(X.nota), TR("No se pudo escribir en la tarjeta SD"));
        return -1;
    }
    X.guarda = false;
    apunta("%s: sale %s, %llu", X.nombre, n, (unsigned long long)largo);
    abre_anota(X.nombre, REC_ABRIENDO, "", "", 0, largo);
    return 1;
}

static bool abre_pone(void *u, const uint8_t *b, size_t n)
{
    Sub *s = &X.s;
    bool mal = false;
    (void)u;
    while (n && !mal) {
        if (!hay_sitio(s)) {
            usleep(2000); /* la tarjeta */
        } else {
            size_t q = TROZO - s->lleno;
            q = q > n ? n : q;
            memcpy(s->buf[s->puesto % NTROZOS] + s->lleno, b, q);
            s->lleno += q, b += q, n -= q;
            if (s->lleno == TROZO) {
                entrega(s);
            }
        }
        sub_mira(s, &mal);
        mal = mal || X.para;
    }
    return !mal;
}

static bool abre_acaba(void *u, bool bien)
{
    Sub *s = &X.s;
    (void)u;
    if (!s->usada) { /* no se llegó a empezar */
        return true;
    }
    sub_fin(s, bien);
    pthread_join(s->th, NULL);
    bool listo = s->listo;
    if (listo) {
        X.sacadas++;
        snprintf(X.iso, sizeof(X.iso), "%s", s->nombre);
    } else {
        X.guarda = s->fallo; /* la tarjeta: otra vez será */
        borra_medias(s->nombre);
    }
    if (s->nota[0]) {
        snprintf(X.nota, sizeof(X.nota), "%s", s->nota);
    }
    pthread_mutex_destroy(&s->mx);
    pthread_cond_destroy(&s->cv);
    s->usada = false;
    return listo;
}

static bool abre_sigue(void *u)
{
    (void)u;
    return !X.para;
}

/* ¿Puede salir bien en otro intento? (sin memoria, o con la tarjeta que no se deja leer) */
static bool es_pasajero(const char *nota)
{
    static const char *const t[] = {"No hay memoria", "No hay memoria para descomprimirlo", "No hay memoria para abrir el 7z",
                                    "No hay memoria: abre XboxNX desde un juego (con R apretado), no desde el Álbum",
                                    "No se pudo leer de la tarjeta SD", "No se pudo leer el zip", "No se pudo leer el 7z",
                                    "No se pudo leer lo que llegó"};
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (!strcmp(nota, t[i]) || !strcmp(nota, TR(t[i]))) {
            return true;
        }
    }
    return false;
}

static void *abre_hilo(void *arg)
{
    nucleo(1, 7, PRIO_ABRE);
    Junto j;
    ArcFuente f;
    ArcSalida o = {NULL, abre_quiere, abre_pone, abre_acaba, abre_sigue};
    char mal[120] = "No se pudo leer de la tarjeta SD";
    uint64_t t0 = ahora();
    X.habia = X.guarda = false;
    X.nota[0] = X.iso[0] = 0;
    X.sacadas = 0;
    ArcRes r = ARC_MAL;
    if (junto_abre(&j, &f, X.nombre, ruta_listo)) {
        r = arc_saca(&f, &o, mal, sizeof(mal));
    } else {
        X.guarda = true;
    }
    junto_cierra(&j);
    bool bien = r == ARC_BIEN || (r == ARC_NADA && X.habia);
    const char *nota = X.nota[0] ? X.nota : bien ? r == ARC_NADA ? "Esa ISO ya estaba en la consola" : "" : r == ARC_NADA ? "Adentro no hay ninguna ISO" : mal;
    if (X.para && !bien) {
        apunta("%s: se dejó de descomprimir", X.nombre);
    } else {
        /* sin sitio, sin memoria o con la tarjeta fallando, se guarda para otro intento */
        bool deja = !bien && (X.guarda || es_pasajero(nota));
        if (!deja) {
            borra_listo(X.nombre);
        }
        apunta("%s: %s%s%s en %u s", X.nombre, bien ? "descomprimido" : "no se pudo", nota[0] ? ": " : "", nota, (unsigned)((ahora() - t0) / 1000));
        abre_anota(X.nombre, bien ? REC_LISTO : REC_MAL, X.iso, nota, 1, 1);
    }
    X.acabo = true;
    return arg;
}

/* Un comprimido que espera y todavía no falló desde que se abrió la pantalla. */
static bool abre_busca(char *n, size_t cap)
{
    DIR *d = opendir(R.dir);
    struct dirent *e;
    bool hay = false;
    while (d && !hay && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l <= 6 || l - 6 >= cap || strcmp(e->d_name + l - 6, ".listo")) {
            continue;
        }
        snprintf(n, cap, "%.*s", (int)(l - 6), e->d_name);
        hay = arc_nombre(n);
        for (int i = 0; i < NABRE; i++) {
            hay = hay && !(X.que[i].estado == REC_MAL && !strcmp(X.que[i].nombre, n));
        }
    }
    if (d) {
        closedir(d);
    }
    return hay;
}

static void abre_paso(void)
{
    if (X.on && X.acabo) {
        pthread_join(X.th, NULL);
        X.on = false;
        X.mirar = true;
        R.llegaron += (int)X.sacadas;
    }
    if (X.on || !X.mirar || R.quit) {
        return;
    }
    X.mirar = false;
    if (!abre_busca(X.nombre, sizeof(X.nombre))) {
        return;
    }
    X.acabo = false;
    X.para = false;
    X.antes = 0;
    abre_anota(X.nombre, REC_ABRIENDO, "", "", 0, 0);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    X.on = pthread_create(&X.th, &at, abre_hilo, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!X.on) {
        abre_anota(X.nombre, REC_MAL, "", "No hay memoria para descomprimirlo", 0, 0);
    }
}

/* Lo que haya llegado, hasta tope bytes. >0: cuánto; 0: el otro lado terminó;
 * -1: ahora no hay (o no hay sitio); -2: se cortó. */
static int recibe(int fd, Sub *s, uint64_t tope)
{
    size_t algo = 0;
    int r0 = -1;
    while (tope && algo < TROZO && hay_sitio(s)) {
        size_t q = TROZO - s->lleno;
        q = q > tope ? (size_t)tope : q;
        ssize_t r = recv(fd, s->buf[s->puesto % NTROZOS] + s->lleno, q, 0);
        if (r <= 0) {
            r0 = r == 0 ? 0 : errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
            break;
        }
        s->lleno += (size_t)r;
        s->recibido += (uint64_t)r;
        algo += (size_t)r;
        tope -= (uint64_t)r;
        if (s->lleno == TROZO) {
            entrega(s);
        }
    }
    return algo ? (int)algo : r0;
}

/* ---- conexiones ---- */

static void nb(int fd)
{
    int f = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, (f < 0 ? 0 : f) | O_NONBLOCK);
}

static void cierra(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
    }
    *fd = -1;
}

static void con_libera(Con *c)
{
    cierra(&c->fd);
    cierra(&c->pfd);
    cierra(&c->dfd);
    free(c->out);
    free(c->lista);
    free(c->chico);
    c->out = c->lista = NULL;
    c->chico = NULL;
    c->sub = NULL;
    c->tipo = C_LIBRE;
}

/* Se fue: lo que alcanzó a llegar queda guardado, para seguir después. */
static void con_corta(Con *c)
{
    if (c->sub) {
        if ((c->tipo == C_WEB && c->fase == W_CUERPO) || (c->tipo == C_FTP && c->que == D_SUBE)) {
            sub_fin(c->sub, false);
        }
        c->sub->huerfana = true;
    }
    con_libera(c);
}

static void saca(Con *c, const char *b, size_t n)
{
    if (c->pout == c->nout) {
        c->pout = c->nout = 0;
    }
    char *o = realloc(c->out, c->nout + n + 1);
    if (o) {
        c->out = o;
        memcpy(o + c->nout, b, n);
        c->nout += n;
    }
}

static int abre_puerto(int puerto)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), si = 1, cabe = 0x40000;
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)puerto);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &si, sizeof(si));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cabe, sizeof(cabe)); /* la heredan las conexiones */
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    nb(fd);
    return fd;
}

/* ---- v0.20.38: encontrar a las otras consolas ----
 * "XBOXNX 1 id puerto version\nnombre", cada 2 segundos a todos los de la red
 * (y enseguida a la que acaba de llegar); puerto 0: se va. */

/* Un nombre que se pueda dibujar: sin controles, UTF-8 bien hecho y que quepa. */
static void nombre_limpio(const char *s, char *o, size_t cap)
{
    size_t n = 0;
    while (*s && *s != '\n') {
        const unsigned char *u = (const unsigned char *)s;
        size_t l = u[0] < 0x80 ? 1 : u[0] >= 0xC2 && u[0] < 0xE0 ? 2 : (u[0] & 0xF0) == 0xE0 ? 3 : (u[0] & 0xF8) == 0xF0 ? 4 : 0;
        for (size_t i = 1; i < l; i++) {
            l = (u[i] & 0xC0) == 0x80 ? l : 0;
        }
        if (n + (l ? l : 1) >= cap) {
            break;
        }
        if (!l || u[0] < 32 || u[0] == 127) {
            o[n++] = '?';
            s++;
        } else {
            memcpy(o + n, s, l);
            n += l, s += l;
        }
    }
    o[n] = 0;
}

static void voz_di(uint32_t a, int puerto)
{
    char b[160];
    struct sockaddr_in d = {0};
    int n = snprintf(b, sizeof(b), "XBOXNX 1 %08X %d %s\n%s", (unsigned)V.id, puerto, R.version, V.nombre);
    if (V.fd < 0 || !a) {
        return;
    }
    d.sin_family = AF_INET;
    d.sin_port = htons((uint16_t)V.puerto);
    d.sin_addr.s_addr = a;
    sendto(V.fd, b, (size_t)n, 0, (struct sockaddr *)&d, sizeof(d));
}

static void voz_abre(void)
{
    struct sockaddr_in a = {0};
    int si = 1;
    cierra(&V.fd);
    V.fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (V.fd < 0) {
        return;
    }
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)V.puerto);
    setsockopt(V.fd, SOL_SOCKET, SO_REUSEADDR, &si, sizeof(si));
    setsockopt(V.fd, SOL_SOCKET, SO_BROADCAST, &si, sizeof(si));
    if (bind(V.fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        cierra(&V.fd);
        return;
    }
    nb(V.fd);
    V.dijo = 0;
}

static void voz_muestra(void)
{
    pthread_mutex_lock(&R.mx);
    R.info.notras = V.n;
    for (int i = 0; i < V.n; i++) {
        R.info.otra[i] = V.v[i].o;
    }
    pthread_mutex_unlock(&R.mx);
}

static void voz_quita(int i)
{
    V.n--;
    memmove(&V.v[i], &V.v[i + 1], (size_t)(V.n - i) * sizeof(V.v[0]));
    voz_muestra();
}

static void voz_oye(void)
{
    for (int k = 0; k < 16 && V.fd >= 0; k++) {
        char b[256], ver[16], nom[40], ip[24];
        struct sockaddr_in d;
        socklen_t l = sizeof(d);
        unsigned id;
        int puerto, p = 0, i = 0;
        ssize_t n = recvfrom(V.fd, b, sizeof(b) - 1, 0, (struct sockaddr *)&d, &l);
        if (n < 0) {
            return;
        }
        b[n] = 0;
        if (sscanf(b, "XBOXNX 1 %8X %d %15[0-9.a-z]%n", &id, &puerto, ver, &p) != 3 || b[p] != '\n' || id == V.id ||
            puerto < 0 || puerto > 65535) {
            continue;
        }
        nombre_limpio(b + p + 1, nom, sizeof(nom));
        const uint32_t x = ntohl(d.sin_addr.s_addr);
        snprintf(ip, sizeof(ip), "%u.%u.%u.%u", (unsigned)(x >> 24), (unsigned)(x >> 16 & 255), (unsigned)(x >> 8 & 255), (unsigned)(x & 255));
        while (i < V.n && V.v[i].id != id) {
            i++;
        }
        if (!puerto) {
            if (i < V.n) {
                voz_quita(i);
            }
            continue;
        }
        if (i == REC_OTRAS) {
            continue;
        }
        const bool nueva = i == V.n;
        V.n += nueva;
        V.v[i].id = id;
        V.v[i].visto = ahora();
        snprintf(V.v[i].o.ip, sizeof(V.v[i].o.ip), "%s", ip);
        snprintf(V.v[i].o.nombre, sizeof(V.v[i].o.nombre), "%s", nom[0] ? nom : "Switch");
        snprintf(V.v[i].o.version, sizeof(V.v[i].o.version), "%s", ver);
        V.v[i].o.puerto = puerto;
        if (nueva) {
            voz_di(d.sin_addr.s_addr, P.web); /* que no espere a la próxima vuelta */
            apunta("otra Switch con Pasar juegos abierto (XboxNX %s)", ver);
        }
        voz_muestra();
    }
}

static void voz_paso(uint64_t t)
{
    if (V.fd < 0 && R.web >= 0 && t - V.dijo >= 2000) {
        voz_abre();
        V.dijo = V.fd < 0 ? t : 0;
    }
    if (V.fd >= 0 && (!V.dijo || t - V.dijo >= 2000)) {
        voz_di(V.difusion, P.web);
        V.dijo = t;
    }
    for (int i = V.n - 1; i >= 0; i--) {
        if (t > V.v[i].visto && t - V.v[i].visto > 9000) {
            voz_quita(i);
        }
    }
}

static void abre_puertos(void)
{
    voz_abre();
    cierra(&R.web);
    cierra(&R.ftp);
    R.web = abre_puerto(P.web);
    R.ftp = abre_puerto(P.ftp);
    pthread_mutex_lock(&R.mx);
    snprintf(R.info.error, sizeof(R.info.error), "%s", R.web < 0 ? TR("La consola no dejó abrir la red. Se vuelve a intentar...") : "");
    pthread_mutex_unlock(&R.mx);
}

static void ftp_di(Con *c, const char *f, ...) __attribute__((format(printf, 2, 3)));

/* Alguien se conectó. */
static void acepta(int l, int tipo)
{
    int fd = accept(l, NULL, NULL);
    if (fd < 0) {
        return;
    }
    nb(fd);
    for (int i = 0; i < NCON; i++) {
        Con *c = &R.con[i];
        if (!c->tipo) {
            memset(c, 0, sizeof(*c));
            c->tipo = tipo;
            c->fd = fd;
            c->pfd = c->dfd = -1;
            c->visto = ahora();
            if (tipo == C_FTP) {
                ftp_di(c, "220 XboxNX: solo para pasar juegos (.iso, .xiso, .zip, .7z)");
            }
            return;
        }
    }
    close(fd);
}

/* ---- la carpeta ---- */

typedef struct Texto {
    char *b;
    size_t n, cap;
} Texto;

static void pon(Texto *t, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void pon(Texto *t, const char *f, ...)
{
    char l[1400];
    va_list v;
    va_start(v, f);
    int n = vsnprintf(l, sizeof(l), f, v);
    va_end(v);
    n = n < 0 ? 0 : n >= (int)sizeof(l) ? (int)sizeof(l) - 1 : n;
    if (t->n + (size_t)n + 1 > t->cap) {
        size_t cap = (t->cap ? t->cap * 2 : 4096) + (size_t)n;
        char *b = realloc(t->b, cap);
        if (!b) {
            return;
        }
        t->b = b;
        t->cap = cap;
    }
    memcpy(t->b + t->n, l, (size_t)n + 1);
    t->n += (size_t)n;
}

static void json(const char *s, char *o, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 8 < cap; s++) {
        if (*s == '"' || *s == '\\') {
            o[n++] = '\\';
            o[n++] = *s;
        } else if ((unsigned char)*s < 32) {
            n += (size_t)snprintf(o + n, cap - n, "\\u%04x", *s);
        } else {
            o[n++] = *s;
        }
    }
    o[n] = 0;
}

/* Cada juego de la carpeta; medias: solo los que quedaron a medias (o solo los
 * enteros). fn recibe el nombre, lo que mide y cuándo se guardó. */
static void carpeta(bool medias, void (*fn)(Texto *, const char *, uint64_t, time_t), Texto *o)
{
    DIR *d = opendir(R.dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char n[300], p[512];
        struct stat st;
        size_t l = strlen(e->d_name);
        if (l >= sizeof(n) || e->d_name[0] == '.') {
            continue;
        }
        strcpy(n, e->d_name);
        bool listo = l > 6 && !strcmp(n + l - 6, ".listo"); /* v0.20.45: esperando a que se descomprima */
        bool parte = listo || (l > 6 && !strcmp(n + l - 6, ".parte"));
        if (parte) {
            n[l - 6] = 0;
        }
        if (parte != medias || (!extension(n) && !(parte && arc_nombre(n))) || strlen(n) >= REC_NOMBRE) {
            continue;
        }
        if (listo) {
            uint64_t t = 0;
            entero(n, &t);
            fn(o, n, t, time(NULL));
            continue;
        }
        ruta(p, sizeof(p), e->d_name);
        const Sub *s = NULL; /* v0.20.37: el que está llegando no se puede medir */
        for (int i = 0; parte && i < NSUB; i++) {
            s = R.sub[i].usada && !strcmp(R.sub[i].nombre, n) ? &R.sub[i] : s;
        }
        if (s) {
            fn(o, n, s->escrito, time(NULL));
            continue;
        }
        if (stat(p, &st) != 0 || S_ISDIR(st.st_mode)) {
            continue;
        }
        unsigned k;
        fn(o, n, parte ? a_medias(n, &k) : (uint64_t)st.st_size, st.st_mtime);
    }
    if (d) {
        closedir(d);
    }
}

static void fila_json(Texto *o, const char *n, uint64_t t, time_t m)
{
    char j[REC_NOMBRE * 6];
    (void)m;
    if (xdisc_is_tail_part(n)) {
        return;
    }
    char u[REC_NOMBRE];
    snprintf(u, sizeof(u), "%s", n);
    if (es_trozo(n)) { /* juego.1.iso: el juego entero, con su nombre */
        char *e = strrchr(u, '.');
        memmove(e - 2, e, strlen(e) + 1);
        entero(u, &t);
    }
    json(u, j, sizeof(j));
    uint64_t c;
    pon(o, "%s{\"n\":\"%s\",\"t\":%llu%s}", o->n && o->b[o->n - 1] != '[' ? "," : "", j, (unsigned long long)t,
        arc_nombre(n) && entero(n, &c) ? ",\"c\":1" : ""); /* v0.20.45: c, ya llegó y falta descomprimirlo */
}

/* ---- la página ---- */

static void responde(Con *c, int cod, const char *tipo, const char *b, size_t n)
{
    char h[400];
    const char *t = cod == 200 ? "OK" : cod == 400 ? "Bad Request" : cod == 403 ? "Forbidden" : cod == 404 ? "Not Found" :
                    cod == 409 ? "Conflict" : cod == 411 ? "Length Required" : cod == 503 ? "Service Unavailable" :
                    cod == 507 ? "Insufficient Storage" : "Internal Server Error";
    int l = snprintf(h, sizeof(h),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s; charset=utf-8\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nConnection: close\r\n\r\n",
                     cod, t, tipo, n);
    saca(c, h, (size_t)l);
    saca(c, b, n);
    c->fase = W_MANDA;
    c->visto = ahora();
}

static void responde_err(Con *c, int cod, const char *e)
{
    char j[300], b[360];
    json(e, j, sizeof(j));
    int n = snprintf(b, sizeof(b), "{\"mal\":\"%s\"}", j);
    responde(c, cod, "application/json", b, (size_t)n);
}

static int hexa(char c) { return isdigit((unsigned char)c) ? c - '0' : isxdigit((unsigned char)c) ? tolower((unsigned char)c) - 'a' + 10 : -1; }

/* El valor de k en a=1&b=2, sin los %XX. */
static bool consulta(const char *q, const char *k, char *o, size_t cap)
{
    size_t kl = strlen(k), n = 0;
    while (q && *q) {
        if (!strncmp(q, k, kl) && q[kl] == '=') {
            for (q += kl + 1; *q && *q != '&' && n + 1 < cap; q++) {
                int a, b;
                if (*q == '%' && (a = hexa(q[1])) >= 0 && (b = hexa(q[2])) >= 0) {
                    o[n++] = (char)(a * 16 + b);
                    q += 2;
                } else {
                    o[n++] = *q;
                }
            }
            o[n] = 0;
            return *q == 0 || *q == '&'; /* si no: no cupo */
        }
        q = strchr(q, '&');
        q = q ? q + 1 : NULL;
    }
    o[0] = 0;
    return false;
}

static uint64_t consulta_n(const char *q, const char *k)
{
    char v[32];
    return consulta(q, k, v, sizeof(v)) ? strtoull(v, NULL, 10) : 0;
}

/* Una cabecera de la petición ("" si no está). */
static void cabecera(const char *in, const char *k, char *o, size_t cap)
{
    size_t kl = strlen(k);
    o[0] = 0;
    for (const char *l = strstr(in, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
        const char *p = l + 2;
        if (!strncasecmp(p, k, kl) && p[kl] == ':') {
            p += kl + 1;
            while (*p == ' ') {
                p++;
            }
            size_t n = strcspn(p, "\r\n");
            snprintf(o, cap, "%.*s", (int)(n < cap ? n : cap - 1), p);
            return;
        }
    }
}

/* ---- v0.20.33: los datos de Insignia ---- */

/* Cuánto mide el dato que se llama así; 0: ese nombre no va. */
static size_t dato_mide(const char *n)
{
    if (!strcmp(n, "eeprom_live.bin")) {
        return 256;
    }
    if (!strcmp(n, "cuenta_live.bin")) {
        return 8192;
    }
    return strlen(n) == 19 && !strncmp(n, "claves_", 7) && strspn(n + 7, "0123456789ABCDEF") == 8 && !strcmp(n + 15, ".bin") ? 288 : 0;
}

/* El nuevo en su lugar, y el que había, al lado con .anterior. */
static bool dato_pone(const char *n, const uint8_t *b, size_t t)
{
    char p[300], v[312], x[312];
    snprintf(p, sizeof(p), "%s/%s", R.insignia, n);
    snprintf(v, sizeof(v), "%s.anterior", p);
    snprintf(x, sizeof(x), "%s.tmp", p);
    FILE *f = fopen(x, "wb");
    bool ok = f && fwrite(b, 1, t, f) == t;
    ok = f && fclose(f) == 0 && ok;
    uint64_t m;
    if (ok && mide(p, &m)) {
        remove(v);
        ok = rename(p, v) == 0;
    }
    ok = ok && rename(x, p) == 0;
    if (!ok) {
        remove(x);
    }
    if (ok && t == 8192) { /* el disco de Insignia ya tenía una cuenta: que tome la nueva */
        snprintf(p, sizeof(p), "%s/hdd_live/raw-partition0.bin", R.insignia);
        snprintf(v, sizeof(v), "%s.anterior", p);
        if (mide(p, &m)) {
            remove(v);
            rename(p, v);
        }
    }
    return ok;
}

/* ---- v0.20.81: una imagen para el fondo ----
 * La página ya la recorta y la achica en el teléfono: llega un JPG de menos de 1 MB. */

#define FOTO_MAX (8u << 20)

void recibir_fondos(const char *dir) { snprintf(R.fondos, sizeof(R.fondos), "%s", dir ? dir : ""); }

bool recibir_fondo(char *o, size_t n)
{
    pthread_mutex_lock(&R.mx);
    bool hay = R.fondo[0] != 0;
    if (hay) {
        snprintf(o, n, "%s", R.fondo);
        R.fondo[0] = 0;
    }
    pthread_mutex_unlock(&R.mx);
    return hay;
}

static void foto_llego(Con *c)
{
    const uint8_t *b = c->chico;
    const bool png = c->nchico > 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8), jpg = c->nchico > 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF;
    char n[REC_NOMBRE], p[sizeof(R.fondos) + REC_NOMBRE + 8], x[sizeof(p) + 8];
    uint64_t m;
    const char *pu = strrchr(c->lista, '.');
    const int l = pu && pu != c->lista ? (int)(pu - c->lista) : (int)strlen(c->lista);
    bool ok = png || jpg;
    const bool fue = ok;
    for (int i = 1; ok && i < 100; i++) { /* los teléfonos les ponen a todas el mismo nombre */
        char cual[8] = "";
        if (i > 1) {
            snprintf(cual, sizeof(cual), "-%d", i);
        }
        snprintf(n, sizeof(n), "%.*s%s.%s", l > 150 ? 150 : l, c->lista, cual, png ? "png" : "jpg");
        snprintf(p, sizeof(p), "%s/%s", R.fondos, n);
        if (!mide(p, &m)) {
            break;
        }
    }
    if (ok) {
        mkdir(R.fondos, 0777);
        snprintf(x, sizeof(x), "%s.tmp", p);
        FILE *f = fopen(x, "wb");
        ok = f && fwrite(b, 1, c->nchico, f) == c->nchico;
        ok = f && fclose(f) == 0 && ok;
        if (ok) {
            remove(p); /* solo si ya había cien */
        }
        ok = ok && rename(x, p) == 0;
        if (!ok) {
            remove(x);
        }
    }
    free(c->chico);
    free(c->lista);
    c->chico = NULL, c->lista = NULL, c->foto = false;
    if (ok) {
        pthread_mutex_lock(&R.mx);
        snprintf(R.fondo, sizeof(R.fondo), "%s", n);
        pthread_mutex_unlock(&R.mx);
        responde(c, 200, "application/json", "{}", 2);
    } else if (!fue) {
        responde_err(c, 400, "Eso no es una imagen JPG o PNG");
    } else {
        responde_err(c, 500, "No se pudo guardar en la tarjeta SD");
    }
}

static void web_foto(Con *c, char *q, size_t cab)
{
    char v[64], n[REC_NOMBRE], crudo[REC_NOMBRE * 2];
    cabecera(c->in, "Content-Length", v, sizeof(v));
    const uint64_t t = strtoull(v, NULL, 10);
    if (!R.fondos[0]) {
        responde_err(c, 404, "No existe");
        return;
    }
    if (!consulta(q, "n", crudo, sizeof(crudo)) || !nombre_sano(crudo, n) || t < 64 || t > FOTO_MAX) {
        responde_err(c, 400, "Eso no es una imagen JPG o PNG");
        return;
    }
    c->chico = malloc((size_t)t);
    c->lista = strdup(n);
    if (!c->chico || !c->lista) {
        free(c->chico);
        free(c->lista);
        c->chico = NULL, c->lista = NULL;
        responde_err(c, 500, "No se pudo guardar en la tarjeta SD");
        return;
    }
    size_t ya = c->nin - cab;
    ya = ya > t ? (size_t)t : ya;
    memcpy(c->chico, c->in + cab, ya);
    c->foto = true;
    c->nchico = (size_t)t;
    c->falta = t - ya;
    c->fase = W_CHICO;
    if (!c->falta) {
        foto_llego(c);
    }
}

static void dato_llego(Con *c)
{
    if (c->foto) {
        foto_llego(c);
        return;
    }
    bool ok = dato_pone(c->dato, c->chico, c->nchico);
    memset(c->chico, 0, c->nchico);
    free(c->chico);
    c->chico = NULL;
    if (ok) {
        pthread_mutex_lock(&R.mx);
        R.info.datos++;
        pthread_mutex_unlock(&R.mx);
        responde(c, 200, "application/json", "{}", 2);
    } else {
        responde_err(c, 500, "No se pudo guardar en la tarjeta SD");
    }
}

static void web_insignia(Con *c, const char *u, char *q, bool post, size_t cab)
{
    char v[64], n[64], j[96];
    if (!post && !strcmp(u, "/insignia")) {
        responde(c, 200, "text/html", k_insignia, sizeof(k_insignia) - 1);
        return;
    }
    if (!R.insignia[0]) { /* solo con su pantalla abierta en la consola */
        responde_err(c, 404, "En la consola abre Red, Preparar Insignia");
        return;
    }
    if (!post && !strcmp(u, "/insignia/estado")) { /* solo los nombres: lo que dicen no sale de la consola */
        Texto t = {0};
        json(R.version, j, sizeof(j));
        pon(&t, "{\"version\":\"%s\",\"hay\":[", j);
        DIR *d = opendir(R.insignia);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (dato_mide(e->d_name)) {
                pon(&t, "%s\"%.40s\"", t.b[t.n - 1] != '[' ? "," : "", e->d_name);
            }
        }
        if (d) {
            closedir(d);
        }
        pon(&t, "]}");
        responde(c, 200, "application/json", t.b, t.n);
        free(t.b);
        return;
    }
    size_t t = post && !strcmp(u, "/insignia/pon") && consulta(q, "n", n, sizeof(n)) ? dato_mide(n) : 0;
    cabecera(c->in, "Content-Length", v, sizeof(v));
    if (!t || strtoull(v, NULL, 10) != t || !(c->chico = malloc(t))) {
        responde_err(c, 400, "Eso no es un dato de Insignia");
        return;
    }
    snprintf(c->dato, sizeof(c->dato), "%.31s", n);
    size_t ya = c->nin - cab;
    ya = ya > t ? t : ya;
    memcpy(c->chico, c->in + cab, ya);
    memset(c->in + cab, 0, c->nin - cab);
    c->nchico = t;
    c->falta = t - ya;
    c->fase = W_CHICO;
    if (!c->falta) {
        dato_llego(c);
    }
}

static void web_pide(Con *c, size_t cab)
{
    char v[64], n[REC_NOMBRE], crudo[REC_NOMBRE * 2], err[120], j[REC_NOMBRE * 6];
    c->in[cab - 1] = 0; /* la última línea en blanco */
    bool post = !strncmp(c->in, "POST ", 5);
    if (!post && strncmp(c->in, "GET ", 4)) {
        responde_err(c, 400, "¿?");
        return;
    }
    char *u = c->in + (post ? 5 : 4), *f = u + strcspn(u, " \r\n");
    char u2[2048];
    snprintf(u2, sizeof(u2), "%.*s", (int)(f - u), u);
    char *q = strchr(u2, '?');
    if (q) {
        *q++ = 0;
    }
    if (!post && !strcmp(u2, "/")) {
        responde(c, 200, "text/html", k_pagina, sizeof(k_pagina) - 1);
        return;
    }
    if (post) {
        /* otra página abierta en el navegador no puede poner esta cabecera */
        cabecera(c->in, "X-XboxNX", v, sizeof(v));
        if (!v[0]) {
            responde_err(c, 403, "Eso solo se puede desde la página de XboxNX");
            return;
        }
    }
    if (post && !strcmp(u2, "/fondo")) {
        web_foto(c, q, cab);
        return;
    }
    if (!strncmp(u2, "/insignia", 9)) {
        web_insignia(c, u2, q, post, cab);
        return;
    }
    if (!post && !strcmp(u2, "/estado")) {
        Texto t = {0};
        json(R.version, j, sizeof(j));
        pon(&t, "{\"version\":\"%s\",\"libre\":%llu,\"juegos\":[", j, (unsigned long long)libre());
        carpeta(false, fila_json, &t);
        pon(&t, "],\"medias\":[");
        carpeta(true, fila_json, &t);
        pon(&t, "]}");
        responde(c, 200, "application/json", t.b ? t.b : "", t.n);
        free(t.b);
        return;
    }
    if (strcmp(u2, "/hay") && strcmp(u2, "/sube") && strcmp(u2, "/quita") && strcmp(u2, "/abre")) {
        responde_err(c, 404, "No existe");
        return;
    }
    if (!consulta(q, "n", crudo, sizeof(crudo)) || !recibir_nombre(crudo, n)) {
        responde_err(c, 400, "Solo archivos .iso, .xiso, .zip o .7z, con un nombre no tan largo");
        return;
    }
    if (!post && !strcmp(u2, "/abre")) { /* v0.20.45: cómo va un comprimido que ya llegó */
        Abre a = {0};
        char ji[REC_NOMBRE * 6], jn[720];
        pthread_mutex_lock(&R.mx);
        for (int i = 0; i < NABRE; i++) {
            a = !strcmp(X.que[i].nombre, n) ? X.que[i] : a;
        }
        pthread_mutex_unlock(&R.mx);
        json(a.iso, ji, sizeof(ji));
        json(a.nota, jn, sizeof(jn));
        Texto t = {0};
        pon(&t, "{\"va\":\"%s\",\"h\":%llu,\"t\":%llu,\"iso\":\"%s\",\"nota\":\"%s\"}",
            !a.nombre[0] ? "" : a.estado == REC_ABRIENDO ? "abre" : a.estado == REC_LISTO ? "listo" : "mal",
            (unsigned long long)a.hecho, (unsigned long long)a.total, ji, jn);
        responde(c, 200, "application/json", t.b ? t.b : "", t.n);
        free(t.b);
        return;
    }
    if (!post && !strcmp(u2, "/hay")) {
        uint64_t t = 0, total = consulta_n(q, "t");
        unsigned partes;
        if (sigue_guardando(n)) { /* v0.20.37: a medio guardar no se sabe cuánto hay */
            responde_err(c, 503, "Un momento: terminando de guardar lo anterior");
            return;
        }
        int esta = !entero(n, &t) ? 0 : t == total ? 1 : 2;
        uint64_t tiene = a_medias(n, &partes);
        int l = snprintf(j, sizeof(j), "{\"esta\":%d,\"tiene\":%llu,\"cola\":%u,\"libre\":%llu}", esta, (unsigned long long)tiene,
                         tiene ? (unsigned)cola(n, partes, tiene) : 0u, (unsigned long long)libre());
        responde(c, 200, "application/json", j, (size_t)l);
        return;
    }
    if (post && !strcmp(u2, "/quita")) { /* solo lo que quedó a medias */
        for (int i = 0; i < NSUB; i++) {
            if (R.sub[i].usada && !strcmp(R.sub[i].nombre, n)) {
                responde_err(c, 409, "Está llegando ahora");
                return;
            }
        }
        if (X.on && !strcmp(X.nombre, n)) {
            responde_err(c, 409, "Se está descomprimiendo ahora");
            return;
        }
        borra_medias(n);
        if (arc_nombre(n)) {
            borra_listo(n);
        }
        responde(c, 200, "application/json", "{}", 2);
        return;
    }
    if (!post) {
        responde_err(c, 400, "¿?");
        return;
    }
    cabecera(c->in, "Content-Length", v, sizeof(v));
    if (!v[0]) {
        responde_err(c, 411, "Sin tamaño");
        return;
    }
    uint64_t largo = strtoull(v, NULL, 10), desde = consulta_n(q, "d"), total = consulta_n(q, "t");
    if (!total || desde > total || largo > total - desde || (!largo && desde < total)) {
        responde_err(c, 400, "Los tamaños no cuadran");
        return;
    }
    int cod;
    Sub *s = sub_abre(n, desde, total, consulta_n(q, "r") != 0, &cod, err, sizeof(err));
    if (!s) {
        responde_err(c, cod, err);
        return;
    }
    c->sub = s;
    c->falta = largo;
    c->fase = W_CUERPO;
    cabecera(c->in, "Expect", v, sizeof(v));
    if (!strcasecmp(v, "100-continue")) {
        saca(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    }
    size_t ya = c->nin - cab;
    ya = ya > c->falta ? (size_t)c->falta : ya;
    memcpy(s->buf[0], c->in + cab, ya);
    s->lleno = ya;
    s->recibido += ya;
    c->falta -= ya;
}

/* ---- FTP ---- */

static void ftp_di(Con *c, const char *f, ...)
{
    char l[600];
    va_list v;
    va_start(v, f);
    int n = vsnprintf(l, sizeof(l) - 2, f, v);
    va_end(v);
    n = n < 0 ? 0 : n > (int)sizeof(l) - 3 ? (int)sizeof(l) - 3 : n;
    l[n++] = '\r';
    l[n++] = '\n';
    saca(c, l, (size_t)n);
}

static void fila_ls(Texto *o, const char *n, uint64_t t, time_t m)
{
    static const char *const mes[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    struct tm g = {0};
    gmtime_r(&m, &g);
    pon(o, "-rw-r--r-- 1 xbox xbox %llu %s %02d  %d %s\r\n", (unsigned long long)t, mes[(unsigned)g.tm_mon % 12], g.tm_mday,
        g.tm_year + 1900, n);
}
static void fila_mlsd(Texto *o, const char *n, uint64_t t, time_t m)
{
    struct tm g = {0};
    gmtime_r(&m, &g);
    pon(o, "type=file;size=%llu;modify=%04d%02d%02d%02d%02d%02d; %s\r\n", (unsigned long long)t, g.tm_year + 1900, g.tm_mon + 1,
        g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec, n);
}
static void fila_nlst(Texto *o, const char *n, uint64_t t, time_t m)
{
    (void)t, (void)m;
    pon(o, "%s\r\n", n);
}

static void ftp_fin_datos(Con *c)
{
    cierra(&c->dfd);
    cierra(&c->pfd);
    free(c->lista);
    c->lista = NULL;
    c->nlista = c->plista = 0;
    c->que = D_NADA;
}

static void ftp_linea(Con *c, char *l)
{
    char n[REC_NOMBRE];
    char *a = l + strcspn(l, " ");
    if (*a) {
        *a++ = 0;
    }
#define ES(x) (!strcasecmp(l, x))
    if (ES("USER")) {
        ftp_di(c, "230 Adelante");
    } else if (ES("PASS")) {
        ftp_di(c, "230 Adelante");
    } else if (ES("SYST")) {
        ftp_di(c, "215 UNIX Type: L8");
    } else if (ES("FEAT")) {
        ftp_di(c, "211-Tiene:\r\n UTF8\r\n SIZE\r\n EPSV\r\n REST STREAM\r\n MLST type*;size*;modify*;\r\n211 Fin");
    } else if (ES("OPTS") || ES("TYPE") || ES("MODE") || ES("STRU") || ES("NOOP") || ES("ALLO")) {
        ftp_di(c, "200 Bien");
    } else if (ES("PWD") || ES("XPWD")) {
        ftp_di(c, "257 \"/\" es la carpeta de los juegos");
    } else if (ES("CWD") || ES("XCWD") || ES("CDUP")) {
        size_t k = strlen(a);
        while (k > 1 && a[k - 1] == '/') {
            a[--k] = 0;
        }
        bool si = ES("CDUP") || !strcmp(a, "/") || !strcmp(a, ".") || !strcmp(a, "..") || !strcasecmp(a, "/xbox") || !strcasecmp(a, "xbox");
        ftp_di(c, si ? "250 Bien" : "550 Aquí solo está la carpeta de los juegos");
    } else if (ES("PASV") || ES("EPSV")) {
        struct sockaddr_in yo;
        socklen_t sl = sizeof(yo);
        ftp_fin_datos(c);
        c->pfd = abre_puerto(0);
        unsigned p = 0;
        if (c->pfd >= 0 && getsockname(c->pfd, (struct sockaddr *)&yo, &sl) == 0) {
            p = ntohs(yo.sin_port);
        }
        sl = sizeof(yo);
        if (!p || getsockname(c->fd, (struct sockaddr *)&yo, &sl) != 0) {
            cierra(&c->pfd);
            ftp_di(c, "425 No se pudo abrir un puerto");
        } else if (ES("EPSV")) {
            ftp_di(c, "229 Listo (|||%u|)", p);
        } else {
            const uint8_t *ip = (const uint8_t *)&yo.sin_addr.s_addr;
            ftp_di(c, "227 Listo (%u,%u,%u,%u,%u,%u)", ip[0], ip[1], ip[2], ip[3], p >> 8, p & 255);
        }
    } else if (ES("LIST") || ES("NLST") || ES("MLSD")) {
        if (c->pfd < 0 && c->dfd < 0) {
            ftp_di(c, "425 Primero PASV");
            return;
        }
        Texto t = {0};
        void (*fn)(Texto *, const char *, uint64_t, time_t) = ES("LIST") ? fila_ls : ES("NLST") ? fila_nlst : fila_mlsd;
        carpeta(false, fn, &t);
        carpeta(true, fn, &t); /* con su nombre y lo que llevan: el programa ofrece seguir */
        c->lista = t.b;
        c->nlista = t.n;
        c->plista = 0;
        c->que = D_LISTA;
        ftp_di(c, "150 Ahí va");
    } else if (ES("SIZE") || ES("MDTM")) {
        uint64_t t;
        unsigned k;
        if (!recibir_nombre(a, n) || (!entero(n, &t) && (t = a_medias(n, &k), !k))) {
            ftp_di(c, "550 No está");
        } else if (ES("SIZE")) {
            ftp_di(c, "213 %llu", (unsigned long long)t);
        } else {
            ftp_di(c, "213 20010101000000");
        }
    } else if (ES("REST")) {
        c->rest = strtoull(a, NULL, 10);
        ftp_di(c, "350 Desde %llu", (unsigned long long)c->rest);
    } else if (ES("STOR") || ES("APPE")) {
        unsigned k;
        int cod;
        char err[120];
        if (c->pfd < 0 && c->dfd < 0) {
            ftp_di(c, "425 Primero PASV");
            return;
        }
        if (!recibir_nombre(a, n)) {
            ftp_fin_datos(c);
            ftp_di(c, "553 Solo archivos .iso, .xiso, .zip o .7z");
            return;
        }
        uint64_t desde = ES("APPE") ? a_medias(n, &k) : c->rest;
        c->rest = 0;
        c->sub = sub_abre(n, desde, 0, true, &cod, err, sizeof(err));
        if (!c->sub) {
            ftp_fin_datos(c);
            ftp_di(c, "%s %s", cod == 503 ? "450" : "554", err);
            return;
        }
        c->que = D_SUBE;
        c->visto = ahora();
        ftp_di(c, "150 Mándalo");
    } else if (ES("ABOR")) {
        if (c->que == D_SUBE) {
            sub_fin(c->sub, false);
            c->sub->huerfana = true;
            c->sub = NULL;
            ftp_di(c, "426 Cortado");
        }
        if (c->que != D_ESPERA) {
            ftp_fin_datos(c);
        }
        ftp_di(c, "226 Bien");
    } else if (ES("QUIT")) {
        ftp_di(c, "221 Adiós");
        c->adios = true;
    } else {
        ftp_di(c, "502 Aquí solo se pasan juegos");
    }
#undef ES
}

/* ---- el hilo ---- */

/* Lo que se pueda mandar. false: se cortó. */
static bool manda(int fd, const char *b, size_t n, size_t *p)
{
    while (*p < n) {
        ssize_t r = send(fd, b + *p, n - *p, MSG_NOSIGNAL);
        if (r <= 0) {
            return r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
        }
        *p += (size_t)r;
    }
    return true;
}

static void paso_web(Con *c, bool lee)
{
    bool fallo;
    switch (c->fase) {
    case W_LEE:
        if (lee) {
            ssize_t r = recv(c->fd, c->in + c->nin, sizeof(c->in) - 1 - c->nin, 0);
            if (r <= 0) {
                if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    con_corta(c);
                }
                return;
            }
            c->nin += (size_t)r;
            c->in[c->nin] = 0;
            char *f = memmem(c->in, c->nin, "\r\n\r\n", 4);
            if (f) {
                web_pide(c, (size_t)(f - c->in) + 4);
            } else if (c->nin >= sizeof(c->in) - 1) {
                con_corta(c);
            }
        }
        break;
    case W_CUERPO:
        if (lee && c->falta) {
            int r = recibe(c->fd, c->sub, c->falta);
            if (r == 0 || r == -2) {
                con_corta(c);
                return;
            }
            if (r > 0) {
                c->falta -= (uint64_t)r;
                c->visto = ahora();
            }
        }
        sub_mira(c->sub, &fallo);
        if (!c->falta || fallo) {
            sub_fin(c->sub, !c->falta && c->sub->recibido == c->sub->total);
            c->fase = W_ESPERA;
        }
        break;
    case W_CHICO:
        if (lee) {
            ssize_t r = recv(c->fd, c->chico + c->nchico - c->falta, (size_t)c->falta, 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                con_corta(c);
                return;
            }
            c->falta -= r > 0 ? (uint64_t)r : 0;
            c->visto = r > 0 ? ahora() : c->visto;
            if (!c->falta) {
                dato_llego(c);
            }
        }
        break;
    case W_ESPERA:
        if (sub_mira(c->sub, &fallo)) {
            Sub *s = c->sub;
            char nota[200], b[400];
            json(s->nota, nota, sizeof(nota));
            if (s->fallo) {
                responde_err(c, 500, s->nota[0] ? s->nota : "No se pudo guardar");
            } else {
                int n = snprintf(b, sizeof(b), "{\"tiene\":%llu,\"listo\":%s,\"abre\":%s,\"nota\":\"%s\"}", (unsigned long long)s->escrito,
                                 s->listo ? "true" : "false", s->comprimido ? "true" : "false", nota);
                responde(c, 200, "application/json", b, (size_t)n);
            }
            c->sub = NULL;
            sub_suelta(s, true);
        }
        break;
    case W_MANDA:
        if (c->pout == c->nout) {
            shutdown(c->fd, SHUT_WR);
            c->fase = W_CIERRA;
            c->visto = ahora();
        }
        break;
    case W_CIERRA: /* lo que todavía venga se tira: cerrar de golpe borraría la respuesta */
        if (lee) { /* v0.20.37: mientras siga llegando (antes, 2 segundos: el navegador perdía el porqué) */
            static uint8_t tira[65536];
            for (int i = 0; i < 64; i++) {
                ssize_t r = recv(c->fd, tira, sizeof(tira), 0);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    con_corta(c);
                    return;
                }
                if (r < 0) {
                    break;
                }
                c->visto = ahora();
            }
        }
        break;
    }
}

static void paso_ftp(Con *c, bool lee, bool llama, bool datos)
{
    bool fallo;
    if (lee) {
        ssize_t r = recv(c->fd, c->in + c->nin, sizeof(c->in) - 1 - c->nin, 0);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            con_corta(c);
            return;
        }
        if (r > 0) {
            c->nin += (size_t)r;
            c->visto = ahora();
        }
        char *f;
        while (c->que != D_ESPERA && (f = memchr(c->in, '\n', c->nin))) {
            size_t n = (size_t)(f - c->in) + 1;
            *f = 0;
            if (f > c->in && f[-1] == '\r') {
                f[-1] = 0;
            }
            char l[1024];
            snprintf(l, sizeof(l), "%.1000s", c->in);
            memmove(c->in, c->in + n, c->nin - n);
            c->nin -= n;
            /* mientras va una lista o un juego, solo lo que no toca los datos */
            if (c->que != D_NADA && strncasecmp(l, "ABOR", 4) && strncasecmp(l, "NOOP", 4) && strncasecmp(l, "QUIT", 4)) {
                ftp_di(c, "450 Un momento");
                continue;
            }
            ftp_linea(c, l);
        }
        if (c->nin >= sizeof(c->in) - 1) {
            con_corta(c);
            return;
        }
    }
    if (llama && c->pfd >= 0 && c->dfd < 0) {
        c->dfd = accept(c->pfd, NULL, NULL);
        if (c->dfd >= 0) {
            nb(c->dfd);
            cierra(&c->pfd);
            c->visto = ahora();
        }
    }
    if (c->que == D_LISTA && c->dfd >= 0) {
        bool ok = manda(c->dfd, c->lista, c->nlista, &c->plista);
        if (!ok || c->plista == c->nlista) {
            ftp_fin_datos(c);
            ftp_di(c, ok ? "226 Listo" : "426 Se cortó");
        }
    }
    if (c->que == D_SUBE) {
        int r = datos && c->dfd >= 0 ? recibe(c->dfd, c->sub, UINT64_MAX) : -1;
        sub_mira(c->sub, &fallo);
        if (r > 0) {
            c->visto = ahora();
        }
        if (r == 0 || r == -2 || fallo) {
            sub_fin(c->sub, r == 0 && !fallo);
            c->que = D_ESPERA;
        }
    }
    if (c->que == D_ESPERA && sub_mira(c->sub, &fallo)) {
        Sub *s = c->sub;
        char nota[120];
        snprintf(nota, sizeof(nota), "%s", s->nota);
        bool bien = s->listo;
        c->sub = NULL;
        sub_suelta(s, false);
        ftp_fin_datos(c);
        ftp_di(c, "%s %s", bien ? "226" : "451", nota[0] ? nota : bien ? "Listo" : "Se cortó: vuelve a mandarlo y sigue donde iba");
        c->visto = ahora();
    }
    if (c->adios && c->pout == c->nout && c->que == D_NADA) {
        con_corta(c);
    }
}

static void mira_red(void)
{
    char ip[24] = "";
#ifdef __SWITCH__
    u32 x = 0, mask = 0, gw, d1, d2;
    if (R_SUCCEEDED(nifmGetCurrentIpConfigInfo(&x, &mask, &gw, &d1, &d2)) && x) {
        V.difusion = x | ~mask;
    } else if (R_FAILED(nifmGetCurrentIpAddress(&x))) {
        x = 0;
    }
    if (x) {
        snprintf(ip, sizeof(ip), "%u.%u.%u.%u", x & 255, x >> 8 & 255, x >> 16 & 255, x >> 24);
    }
#else
    strcpy(ip, "127.0.0.1");
#endif
    uint64_t l = libre();
    pthread_mutex_lock(&R.mx);
    snprintf(R.info.ip, sizeof(R.info.ip), "%s", ip);
    R.info.libre = l;
    pthread_mutex_unlock(&R.mx);
    if (ip[0] && strcmp(ip, R.ip_visto)) { /* otra red, o la consola se durmió: los puertos, de nuevo */
        snprintf(R.ip_visto, sizeof(R.ip_visto), "%s", ip);
        abre_puertos();
    } else if (ip[0] && R.web < 0) {
        abre_puertos();
    } else if (!ip[0]) {
        R.ip_visto[0] = 0;
    }
}

static void *trabajo(void *arg)
{
    uint64_t t_red = 0, t_vel = ahora(), t_vio = t_vel;
    nucleo(1, 1u << 1, PRIO_RED);
    while (!R.quit) {
        uint64_t t = ahora();
        if (t - t_vio > 3000) { /* v0.20.46: no fue el otro lado el que se quedó callado */
            apunta("la red estuvo %u s sin atenderse", (unsigned)((t - t_vio) / 1000));
            for (int i = 0; i < NCON; i++) {
                R.con[i].visto += t - t_vio;
            }
        }
        t_vio = t;
        if (!t_red || t - t_red >= 2000) {
            mira_red();
            t_red = ahora();
        }
        voz_paso(t);
        abre_paso();
        struct pollfd pf[3 + NCON * 3];
        int de[3 + NCON * 3], n = 0, espera = 200;
#define MIRA(f, ev, quien) (pf[n].fd = (f), pf[n].events = (short)(ev), pf[n].revents = 0, de[n] = (quien), n++)
        if (R.web >= 0) {
            MIRA(R.web, POLLIN, -1);
        }
        if (R.ftp >= 0) {
            MIRA(R.ftp, POLLIN, -2);
        }
        if (V.fd >= 0) {
            MIRA(V.fd, POLLIN, -3);
        }
        for (int i = 0; i < NCON; i++) {
            Con *c = &R.con[i];
            int ev = 0;
            if (!c->tipo) {
                continue;
            }
            ev |= c->pout < c->nout ? POLLOUT : 0;
            if (c->tipo == C_WEB) {
                bool sitio = c->fase != W_CUERPO || hay_sitio(c->sub);
                ev |= c->fase != W_ESPERA && c->fase != W_MANDA && sitio ? POLLIN : 0;
                espera = !sitio ? 2 : c->fase == W_ESPERA && espera > 10 ? 10 : espera;
                c->visto = sitio ? c->visto : t; /* espera a la tarjeta, no a la red */
            } else {
                ev |= c->que != D_ESPERA ? POLLIN : 0;
                espera = c->que == D_ESPERA && espera > 10 ? 10 : espera;
                if (c->pfd >= 0 && c->dfd < 0) {
                    MIRA(c->pfd, POLLIN, i * 3 + 1);
                }
                if (c->dfd >= 0 && c->que == D_LISTA) {
                    MIRA(c->dfd, POLLOUT, i * 3 + 2);
                } else if (c->dfd >= 0 && c->que == D_SUBE) {
                    if (hay_sitio(c->sub)) {
                        MIRA(c->dfd, POLLIN, i * 3 + 2);
                    } else {
                        espera = 2;
                        c->visto = t;
                    }
                }
            }
            if (ev) {
                MIRA(c->fd, ev, i * 3);
            }
        }
#undef MIRA
        for (int i = 0; i < NSUB; i++) {
            espera = R.sub[i].usada && R.sub[i].huerfana && espera > 10 ? 10 : espera;
        }
        int r = n ? poll(pf, (nfds_t)n, espera) : 0;
        if (!n || r < 0) {
            usleep(100000);
        }
        uint8_t que[NCON] = {0}; /* 1: leer, 2: escribir, 4: se conectó a los datos, 8: hay datos */
        bool reabre = false;
        for (int i = 0; r > 0 && i < n; i++) {
            int ev = pf[i].revents;
            if (!ev) {
                continue;
            }
            if (de[i] == -3) {
                voz_oye();
                if (ev & (POLLERR | POLLNVAL | POLLHUP)) {
                    cierra(&V.fd); /* voz_paso lo vuelve a abrir */
                    V.dijo = ahora();
                }
            } else if (de[i] < 0) {
                if (ev & (POLLERR | POLLNVAL | POLLHUP)) {
                    reabre = true;
                } else {
                    acepta(pf[i].fd, de[i] == -1 ? C_WEB : C_FTP);
                }
            } else {
                int malo = ev & (POLLERR | POLLNVAL | POLLHUP), k = de[i] % 3;
                que[de[i] / 3] |= k == 1 ? 4 : k == 2 ? 8 : (uint8_t)((ev & POLLIN || malo ? 1 : 0) | (ev & POLLOUT ? 2 : 0));
            }
        }
        t = ahora();
        for (int i = 0; i < NCON; i++) {
            Con *c = &R.con[i];
            if (!c->tipo) {
                continue;
            }
            if (c->pout < c->nout) {
                size_t p0 = c->pout;
                if (!manda(c->fd, c->out, c->nout, &c->pout)) {
                    con_corta(c);
                    continue;
                }
                c->visto = c->pout != p0 ? t : c->visto;
            }
            if (c->tipo == C_WEB) {
                paso_web(c, que[i] & 1);
            } else {
                paso_ftp(c, que[i] & 1, que[i] & 4, que[i] & 8);
            }
            uint64_t callado = c->tipo && t > c->visto ? t - c->visto : 0;
            uint64_t plazo = c->tipo == C_WEB ? (c->fase == W_CIERRA ? 2000 : c->fase == W_ESPERA ? UINT64_MAX : 20000) :
                             c->que == D_ESPERA ? UINT64_MAX : c->que != D_NADA ? 20000 : 600000;
            if (c->tipo && callado > plazo) {
                con_corta(c);
            }
        }
        for (int i = 0; i < NSUB; i++) {
            bool f;
            if (R.sub[i].usada && R.sub[i].huerfana && sub_mira(&R.sub[i], &f)) {
                sub_suelta(&R.sub[i], false);
            }
        }
        if (reabre) {
            abre_puertos();
            usleep(200000);
        }
        if (t - t_vel >= 500) {
            double dt = (double)(t - t_vel) / 1000.0;
            t_vel = t;
            pthread_mutex_lock(&R.mx);
            for (int i = 0; i < R.info.n; i++) { /* se fue entre un tramo y otro */
                RecItem *it = &R.info.item[i];
                if (it->estado == REC_LLEGANDO && ++it->quieto > 8) {
                    it->estado = REC_CORTADO;
                    it->mbs = 0;
                }
            }
            if (X.on && !X.acabo) {
                for (int i = 0; i < NABRE; i++) {
                    Abre *q = &X.que[i];
                    if (q->estado == REC_ABRIENDO && q->total && !strcmp(q->nombre, X.nombre)) {
                        uint64_t h = X.s.escrito;
                        RecItem *it = item(q->nombre);
                        double v = h > X.antes ? (double)(h - X.antes) / dt / 1e6 : 0;
                        X.antes = h;
                        q->hecho = it->hecho = h;
                        it->mbs = it->mbs > 0 ? it->mbs * 0.9 + v * 0.1 : v;
                    }
                }
            }
            for (int i = 0; i < NSUB; i++) {
                Sub *s = &R.sub[i];
                if (s->usada && !s->huerfana) {
                    RecItem *it = item(s->nombre);
                    it->quieto = 0;
                    double v = (double)(s->recibido - s->antes) / dt / 1e6;
                    s->antes = s->recibido;
                    it->hecho = s->recibido;
                    it->mbs = it->mbs > 0 ? it->mbs * 0.8 + v * 0.2 : v;
                }
            }
            pthread_mutex_unlock(&R.mx);
        }
    }
    X.para = true; /* lo que falte se descomprime la próxima vez */
    for (int i = 0; i < NCON; i++) {
        if (R.con[i].tipo) {
            con_corta(&R.con[i]);
        }
    }
    if (X.on) {
        pthread_join(X.th, NULL);
        X.on = false;
        R.llegaron += (int)X.sacadas;
    }
    for (unsigned k = 0; k < NTROZOS; k++) {
        free(X.s.buf[k]);
        X.s.buf[k] = NULL;
    }
    for (int i = 0; i < NSUB; i++) {
        if (R.sub[i].usada) {
            sub_suelta(&R.sub[i], false); /* espera a que se guarde lo que ya llegó */
        }
        for (unsigned k = 0; k < NTROZOS; k++) {
            free(R.sub[i].buf[k]);
            R.sub[i].buf[k] = NULL;
        }
    }
    voz_di(V.difusion, 0);
    cierra(&V.fd);
    cierra(&R.web);
    cierra(&R.ftp);
    return arg;
}

bool recibir_abre(const char *dir, const char *version, const char *insignia)
{
    if (R.on) {
        return true;
    }
#ifdef __SWITCH__
    net_sockets();
#endif
    snprintf(R.dir, sizeof(R.dir), "%s", dir);
    snprintf(R.version, sizeof(R.version), "%s", version);
    snprintf(R.insignia, sizeof(R.insignia), "%s", insignia ? insignia : "");
    mkdir(dir, 0777);
    memset(&R.info, 0, sizeof(R.info));
    R.fondo[0] = 0;
    memset(X.que, 0, sizeof(X.que));
    X.on = false;
    X.mirar = true; /* lo que quedó de otro día */
    V.n = 0;
    V.id = (uint32_t)(ahora() * 2654435761u) ^ (uint32_t)time(NULL) ^ (uint32_t)getpid() << 16;
#ifdef __SWITCH__
    V.id = (uint32_t)randomGet64();
    if (!V.nombre[0] && R_SUCCEEDED(setsysInitialize())) { /* el que se le puso en sus ajustes */
        SetSysDeviceNickName nn;
        memset(&nn, 0, sizeof(nn));
        if (R_SUCCEEDED(setsysGetDeviceNickname(&nn))) {
            nn.nickname[sizeof(nn.nickname) - 1] = 0;
            nombre_limpio(nn.nickname, V.nombre, sizeof(V.nombre));
        }
        setsysExit();
    }
#endif
    if (!V.nombre[0]) {
        strcpy(V.nombre, "Switch");
    }
    snprintf(R.info.nombre, sizeof(R.info.nombre), "%s", V.nombre);
    R.ip_visto[0] = 0;
    R.llegaron = 0;
    R.ultimo = 0;
    R.quit = false;
    R.lineas = 0;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    R.on = pthread_create(&R.th, &at, trabajo, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!R.on) {
        snprintf(R.info.error, sizeof(R.info.error), TR("No se pudo empezar"));
    }
    return R.on;
}

bool recibir_abierto(void) { return R.on; }

void recibir_info(RecInfo *o)
{
    pthread_mutex_lock(&R.mx);
    *o = R.info;
    pthread_mutex_unlock(&R.mx);
}

int recibir_cierra(void)
{
    if (!R.on) {
        return 0;
    }
    R.quit = true;
    pthread_join(R.th, NULL);
    R.on = false;
    return R.llegaron;
}
