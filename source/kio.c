/*
 * XboxNX — kernel de Xbox, etapa 3c: archivos, discos y dispositivos.
 *
 * \Device\CdRom0 es el disco del juego (XDVDFS, solo lectura) leído de la
 * ISO; \Device\Harddisk0\PartitionN son carpetas en la SD
 * (sd:/switch/XboxNX/hdd/PartitionN), con nombres sin distinguir mayúsculas
 * como FATX. Los nombres \??\X: son enlaces simbólicos (IoCreateSymbolicLink);
 * D: empieza en el disco. Los sectores "crudos" de la partición 0 y de las de
 * caché (3-5) que XAPI lee y escribe se guardan en raw-partitionN.bin.
 *
 * Los nombres del Xbox son ANSI: OBJECT_ATTRIBUTES { RootDirectory,
 * ObjectName (ANSI_STRING*), Attributes }. La E/S termina en la llamada: el
 * IoStatusBlock y el evento quedan puestos antes de volver.
 *
 * Semántica y distribución de estructuras según hakuX (native/kernel/io.c,
 * GPL-3.0-or-later); implementación propia sobre stdio para la Switch.
 */
/* recortar nombres largos en el registro es a propósito */
#pragma GCC diagnostic ignored "-Wformat-truncation"

#include <ctype.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "disc.h"
#include "kernel.h"
#include "prof.h"
#ifdef XBOXNX_NO_GL
#include "../tests/switch_fs.h" /* las reglas de la SD de la Switch, en las pruebas */
#endif

/* ---- escrituras en segundo plano ----
 * En la Switch cada NtWriteFile a la SD tardaba ~10 ms (Halo 2 copia el mapa
 * a sus archivos de caché mientras carga): el juego esperaba cada una. Ahora
 * NtWriteFile copia los datos y vuelve; un hilo los escribe en orden. Antes
 * de cualquier otra operación con archivos de la SD se espera a que termine
 * (aio_drain), así nadie ve datos a medias. */
#ifdef __SWITCH__
#include <switch.h>
typedef Mutex AMutex;
typedef CondVar ACond;
#define am_init(m) mutexInit(m)
#define am_lock(m) mutexLock(m)
#define am_unlock(m) mutexUnlock(m)
#define ac_init(c) condvarInit(c)
#define ac_wait(c, m) condvarWait(c, m)
#define ac_all(c) condvarWakeAll(c)
#else
#include <pthread.h>
typedef pthread_mutex_t AMutex;
typedef pthread_cond_t ACond;
#define am_init(m) pthread_mutex_init(m, NULL)
#define am_lock(m) pthread_mutex_lock(m)
#define am_unlock(m) pthread_mutex_unlock(m)
#define ac_init(c) pthread_cond_init(c, NULL)
#define ac_wait(c, m) pthread_cond_wait(c, m)
#define ac_all(c) pthread_cond_broadcast(c)
#endif

/* v0.20.10: la posición de un archivo abierto es una sola; quien lee, escribe o
 * pregunta su tamaño (hilo del juego, el que escribe y el que lee) la toma. */
static AMutex g_fdm;

typedef struct AioReq {
    FILE *fp;         /* v0.20.65: con buf NULL, cerrarlo */
    uint32_t id;      /* el archivo del host (host_id), para esperar solo por él */
    uint64_t off;
    uint8_t *buf;
    uint32_t len;
} AioReq;

#define AIO_MAX 256
#define AIO_BYTES (48u << 20) /* más de esto en cola: esperar */
static struct {
    bool on;
    AMutex m;
    ACond more, done;
    AioReq q[AIO_MAX];
    unsigned head, n;
    uint64_t bytes;
    bool busy;       /* el hilo tiene una entre manos */
    bool quit;       /* al salir de la app */
    unsigned errors;
} g_aio;

static void aio_loop(void)
{
    for (;;) {
        am_lock(&g_aio.m);
        while (!g_aio.n) {
            g_aio.busy = false;
            ac_all(&g_aio.done);
            if (g_aio.quit) {
                am_unlock(&g_aio.m);
                return;
            }
            ac_wait(&g_aio.more, &g_aio.m);
        }
        AioReq r = g_aio.q[g_aio.head];
        g_aio.busy = true;
        am_unlock(&g_aio.m);
        bool ok;
        if (!r.buf) { /* ya nadie más lo tiene */
            ok = fclose(r.fp) == 0;
        } else {
            am_lock(&g_fdm);
            ok = fseeko(r.fp, (off_t)r.off, SEEK_SET) == 0 && fwrite(r.buf, 1, r.len, r.fp) == r.len;
            fflush(r.fp); /* en este hilo no estorba: así otro handle del mismo archivo lo ve */
            am_unlock(&g_fdm);
        }
        am_lock(&g_aio.m);
        g_aio.head = (g_aio.head + 1) % AIO_MAX;
        g_aio.n--;
        g_aio.bytes -= r.len;
        if (!ok) {
            g_aio.errors++;
        }
        ac_all(&g_aio.done);
        am_unlock(&g_aio.m);
        free(r.buf);
    }
}

#ifdef __SWITCH__
static Thread g_aio_thr;
static void aio_entry(void *p) { (void)p; aio_loop(); }
#else
static pthread_t g_aio_thr;
static void *aio_entry(void *p) { (void)p; aio_loop(); return NULL; }
#endif

static void aio_init(void)
{
    static bool fdm;
    if (!fdm) {
        am_init(&g_fdm);
        fdm = true;
    }
    if (g_aio.on) {
        return;
    }
    am_init(&g_aio.m);
    ac_init(&g_aio.more);
    ac_init(&g_aio.done);
#ifdef __SWITCH__
    /* 0x2B: por encima del hilo de la GPU (0x2C, mismo núcleo), que si no
     * lo dejaba esperando mientras dibujaba; casi todo el tiempo espera a la SD */
    g_aio.on = R_SUCCEEDED(threadCreate(&g_aio_thr, aio_entry, NULL, NULL, 0x8000, 0x2B, 2)) &&
               R_SUCCEEDED(threadStart(&g_aio_thr));
#else
    g_aio.on = pthread_create(&g_aio_thr, NULL, aio_entry, NULL) == 0;
    if (g_aio.on) {
        pthread_detach(g_aio_thr);
    }
#endif
}

/* Esperar a que todo lo encolado esté en la SD. */
static void aio_drain(void)
{
    if (!g_aio.on) {
        return;
    }
    am_lock(&g_aio.m);
    while (g_aio.n || g_aio.busy) {
        ac_wait(&g_aio.done, &g_aio.m);
    }
    am_unlock(&g_aio.m);
}

/* El archivo del host, como número (sin distinguir mayúsculas). */
static uint32_t host_id(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h = (h ^ (uint32_t)tolower((unsigned char)*s)) * 16777619u;
    }
    return h | 1u;
}

/* Etapa 5: esperar solo lo que falta escribir de ESE archivo (antes, leer
 * cualquier archivo del disco duro esperaba todas las escrituras: al cargar
 * un nivel, Halo 2 lee cache004.map mientras copia a cache002.map, y cada
 * lectura esperaba la copia entera). */
static void aio_drain_id(uint32_t id)
{
    if (!g_aio.on) {
        return;
    }
    am_lock(&g_aio.m);
    for (;;) {
        bool pend = false;
        for (unsigned i = 0; i < g_aio.n && !pend; i++) {
            pend = g_aio.q[(g_aio.head + i) % AIO_MAX].id == id;
        }
        if (!pend) {
            break;
        }
        ac_wait(&g_aio.done, &g_aio.m);
    }
    am_unlock(&g_aio.m);
}

/* Encolar (buf pasa a ser de la cola). false: sin hilo, hacerla aquí. */
static bool aio_write(FILE *fp, uint32_t id, uint64_t off, uint8_t *buf, uint32_t len)
{
    if (!g_aio.on) {
        return false;
    }
    am_lock(&g_aio.m);
    while (g_aio.n == AIO_MAX || (g_aio.bytes + len > AIO_BYTES && g_aio.n)) {
        ac_wait(&g_aio.done, &g_aio.m);
    }
    g_aio.q[(g_aio.head + g_aio.n) % AIO_MAX] = (AioReq){fp, id, off, buf, len};
    g_aio.n++;
    g_aio.bytes += len;
    g_aio.busy = true;
    ac_all(&g_aio.more);
    am_unlock(&g_aio.m);
    return true;
}

/* v0.20.65: cerrar un archivo es escribir en la SD lo que falta y su entrada en la
 * carpeta, unos 40 ms cada uno: al guardar, el juego se quedaba quieto un cuarto de
 * segundo. Lo cierra el hilo que escribe, después de lo suyo; quien vuelva a usar
 * ese archivo por su nombre lo espera (host_path). */
static bool aio_cierra(FILE *fp, uint32_t id) { return aio_write(fp, id, 0, NULL, 0); }

#define ST_PENDING                   0x00000103u
#define ST_NO_MORE_FILES             0x80000006u
#define ST_INVALID_INFO_CLASS        0xC0000003u
#define ST_NO_SUCH_FILE              0xC000000Fu
#define ST_INVALID_DEVICE_REQUEST    0xC0000010u
#define ST_END_OF_FILE               0xC0000011u
#define ST_NO_MEDIA                  0xC0000013u
#define ST_ACCESS_DENIED             0xC0000022u
#define ST_BUFFER_TOO_SMALL          0xC0000023u
#define ST_OBJECT_NAME_NOT_FOUND     0xC0000034u
#define ST_OBJECT_NAME_COLLISION     0xC0000035u
#define ST_OBJECT_PATH_NOT_FOUND     0xC000003Au
#define ST_DELETE_PENDING            0xC0000056u
#define ST_DISK_FULL                 0xC000007Fu
#define ST_DEVICE_DATA_ERROR         0xC000009Cu
#define ST_MEDIA_WRITE_PROTECTED     0xC00000A2u
#define ST_FILE_IS_A_DIRECTORY       0xC00000BAu
#define ST_DIRECTORY_NOT_EMPTY       0xC0000101u
#define ST_NOT_A_DIRECTORY           0xC0000103u

#define FILE_SUPERSEDE    0
#define FILE_OPEN         1
#define FILE_CREATE       2
#define FILE_OPEN_IF      3
#define FILE_OVERWRITE    4
#define FILE_OVERWRITE_IF 5
#define FILE_DIRECTORY_FILE     0x01u
#define FILE_SYNCHRONOUS_IO     0x30u
#define FILE_NON_DIRECTORY_FILE 0x40u

#define OB_DOS_DEVICES 0xFFFFFFFDu
#define FILE_ATTRIBUTE_READONLY  0x01u
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL    0x80u
#define DISC_TIME 0x01C0739BEB8F8000ull /* 2001-01-01 */
#define ACCESS_WRITES (0x2u | 0x4u | 0x40000000u | 0x10000000u | 0x02000000u)

/* FILE_OBJECT: Type +0, FsContext +8, Lock (KEVENT) +0x28, Event (KEVENT)
 * +0x38; después nuestro índice y el "FCB" al que apunta FsContext. */
#define FILE_OBJECT_SIZE K_FILE_OBJECT
#define FO_FSCONTEXT 0x08u
#define FO_LOCK      0x28u
#define FO_INDEX     0x48u
#define FO_FCB       0x4Cu

#define MAX_FILES 512
#define MAX_LINKS 64
#define MAX_DEVICES 32
#define RAW_KEEP 0x80000u
#define DISC_SECTOR 2048u

/* El disco duro de la consola (8 GB): offset y tamaño de cada partición.
 * v0.20.44: de la 3 en adelante son la caché de los juegos, una para cada uno, y
 * la del que lleva más tiempo sin jugarse es para el que llega. En la consola son
 * 3: con cuatro juegos, cada uno vuelve a copiar lo suyo (Conker, más de 130 MB,
 * y mientras no hace caso a los botones). La XDK pregunta cuántas hay
 * (HalDiskCachePartitionCount; admite 41), así que aquí hay más, después del
 * final del disco de siempre. Hasta la 9: una sola cifra en el nombre. */
#define HDD_BYTES 0x1DD156000ull
#define PARTES (3 + K_CACHES)
#define CACHE_BYTES 0x2EE00000ull
static const uint64_t k_parts[PARTES][2] = {
    {0x00000000ull, 0x00080000ull}, {0xABE80000ull, 0x1312D6000ull}, {0x8CA80000ull, 0x1F400000ull},
    {0x00080000ull, CACHE_BYTES}, {0x2EE80000ull, CACHE_BYTES}, {0x5DC80000ull, CACHE_BYTES},
    {HDD_BYTES, CACHE_BYTES}, {HDD_BYTES + CACHE_BYTES, CACHE_BYTES},
    {HDD_BYTES + 2 * CACHE_BYTES, CACHE_BYTES}, {HDD_BYTES + 3 * CACHE_BYTES, CACHE_BYTES},
};
_Static_assert(PARTES == 10, "una cifra por partición, y k_parts completa");

typedef enum { F_DISC, F_HOST, F_VOLUME, F_LINK } FKind;

typedef struct DirEntry {
    char name[64];
    uint64_t size;
    bool dir;
} DirEntry;

typedef struct KFile {
    bool used;
    FKind kind;
    bool firma;         /* v0.20.53: ya se miró su firma */
    char path[300];     /* ruta canónica del Xbox */
    XDiscFile disc;     /* F_DISC */
    char host[320];     /* F_HOST */
    FILE *fp;
    bool is_dir, async, can_write, del, wrote;
    bool size_ok;       /* size vale (todo lo que lo cambia pasa por aquí) */
    uint64_t size;
    unsigned reading;   /* un hilo del juego espera una lectura de este handle */
    int partition;      /* -1 disco, 0..9 partición */
    uint64_t pos;
    unsigned dir_next;
    char mask[64];
    DirEntry *listing;
    unsigned nlisting;
} KFile;

typedef struct KLink {
    char name[48];
    char target[200];
} KLink;

static KFile g_files[MAX_FILES];
static KLink g_links[MAX_LINKS];
static struct {
    char name[64];
    uint32_t object;
} g_devices[MAX_DEVICES];
static uint32_t g_cluster_sectors[PARTES];
static int g_cache_part;    /* v0.20.44: la de este juego (0: no la usó) */
static bool g_cache_vacia;  /* y si la vació al abrir */
static uint8_t g_buf[1u << 16];

/* ------------------------------------------------------------- utilidades */

static void note(KCall *c, const char *fmt, const char *s)
{
    snprintf(c->note, sizeof(c->note), fmt, s);
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static bool prefix_ci(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        if (toupper((unsigned char)*s) != toupper((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

/* ANSI_STRING { Length, MaximumLength, Buffer } */
static void ansi(Kernel *k, uint32_t str, char *out, size_t cap)
{
    out[0] = 0;
    if (!str || !vm_host(k->vm, str)) {
        return;
    }
    uint16_t len = (uint16_t)(vm_rd32(k->vm, str) & 0xFFFF);
    uint32_t buf = vm_rd32(k->vm, str + 4);
    if (len >= cap) {
        len = (uint16_t)(cap - 1);
    }
    if (!vm_read(k->vm, buf, out, len)) {
        len = 0;
    }
    out[len] = 0;
}

static bool wildcard(const char *pat, const char *s)
{
    if (!*pat) {
        return !*s;
    }
    if (*pat == '*') {
        for (;; s++) {
            if (wildcard(pat + 1, s)) {
                return true;
            }
            if (!*s) {
                return false;
            }
        }
    }
    return *s && (*pat == '?' || toupper((unsigned char)*pat) == toupper((unsigned char)*s)) &&
           wildcard(pat + 1, s + 1);
}

static void io_status(Kernel *k, uint32_t iosb, uint32_t status, uint32_t info)
{
    if (iosb) {
        vm_wr32(k->vm, iosb, status);
        vm_wr32(k->vm, iosb + 4, info);
    }
}

static uint64_t align4k(uint64_t v) { return (v + 4095) & ~4095ull; }

/* ------------------------------------------------------------- nombres */

static int link_find(const char *name)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (g_links[i].name[0] && !strcasecmp(g_links[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static bool link_set(const char *name, const char *target)
{
    int i = link_find(name);
    for (int j = 0; i < 0 && j < MAX_LINKS; j++) {
        if (!g_links[j].name[0]) {
            i = j;
        }
    }
    if (i < 0) {
        return false;
    }
    snprintf(g_links[i].name, sizeof(g_links[i].name), "%s", name);
    snprintf(g_links[i].target, sizeof(g_links[i].target), "%s", target);
    return true;
}

/* Ruta canónica: separadores '\', sin repetidos, '.' y '..' resueltos y los
 * enlaces \??\X: sustituidos. false si la unidad no existe. */
static bool canon(const char *in, char *out, size_t cap)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", in);
    for (char *p = tmp; *p; p++) {
        if (*p == '/') {
            *p = '\\';
        }
    }
    if (prefix_ci(tmp, "\\??\\")) {
        char *colon = strchr(tmp + 4, ':');
        if (colon) {
            char name[48];
            size_t n = (size_t)(colon - tmp) + 1;
            if (n >= sizeof(name)) {
                return false;
            }
            memcpy(name, tmp, n);
            name[n] = 0;
            int l = link_find(name);
            if (l < 0) {
                return false;
            }
            char joined[512];
            snprintf(joined, sizeof(joined), "%s\\%s", g_links[l].target, colon + 1);
            snprintf(tmp, sizeof(tmp), "%s", joined);
        }
    }
    char *parts[64];
    int n = 0;
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        if (!strcmp(tok, ".")) {
            continue;
        }
        if (!strcmp(tok, "..")) {
            if (n) {
                n--;
            }
            continue;
        }
        if (n < 64) {
            parts[n++] = tok;
        }
    }
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < n && len + 2 < cap; i++) {
        len += (size_t)snprintf(out + len, cap - len, "\\%s", parts[i]);
    }
    if (!n) {
        snprintf(out, cap, "\\");
    }
    return true;
}

/* -1 el disco, 0..9 una partición, -2 desconocido; rel: la ruta dentro. */
static int device_of(const char *path, const char **rel)
{
    static const char cd[] = "\\Device\\CdRom0";
    static const char hd[] = "\\Device\\Harddisk0\\Partition";
    if (prefix_ci(path, cd) && (!path[sizeof(cd) - 1] || path[sizeof(cd) - 1] == '\\')) {
        *rel = path + sizeof(cd) - 1;
        return -1;
    }
    if (prefix_ci(path, hd) && isdigit((unsigned char)path[sizeof(hd) - 1])) {
        const char *p = path + sizeof(hd) - 1;
        int part = *p - '0';
        p++;
        if ((*p && *p != '\\') || part >= PARTES) {
            return -2;
        }
        *rel = p;
        return part;
    }
    return -2;
}

static void mkdirs(const char *path)
{
    char tmp[400];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0775);
            *p = '/';
        }
    }
    mkdir(tmp, 0775);
}

/* ---- v0.20.66: los nombres de las carpetas, guardados un rato ----
 *
 * El Xbox no distingue mayúsculas: para abrir un archivo se busca cada parte de su
 * ruta en su carpeta, y en la SD eso era abrir y leer de tres a cinco carpetas cada
 * vez. Max Payne abre unos 250 archivos al guardar o cargar: casi un segundo parado.
 * Ahora una carpeta se lee entera una vez y sus nombres quedan aquí. Todo lo que crea,
 * borra o cambia de nombre un archivo del juego pasa por este archivo y lo apunta
 * (dc_mas, dc_menos); por si acaso, a los 10 segundos se vuelve a leer. */
#define DC_MAX 24
#define DC_VIDA 10
typedef struct {
    char dir[320];
    char *nom;      /* "x" + nombre + 0, uno tras otro; x: 0 no se sabe, 1 archivo, 2 carpeta */
    size_t n, cap;
    time_t cuando;
    uint32_t uso;
} DirC;
static DirC g_dc[DC_MAX];
static uint32_t g_dc_uso;
static uint64_t g_dc_leidas, g_dc_dadas; /* carpetas leídas de la SD, y las veces que no hizo falta */
static uint64_t g_abre_n, g_abre_ns;
static int g_dc_no = -1; /* XNX_SIN_NOMBRES=1 (pruebas) */

static void dc_suelta(DirC *d)
{
    d->dir[0] = 0;
    d->n = 0;
}
static void dc_todo(void)
{
    for (int i = 0; i < DC_MAX; i++) {
        dc_suelta(&g_dc[i]);
    }
}
static bool dc_pon(DirC *d, const char *nom, char tipo)
{
    size_t l = strlen(nom) + 2;
    if (d->n + l > d->cap) {
        size_t cap = d->cap ? d->cap * 2 : 2048;
        while (cap < d->n + l) {
            cap *= 2;
        }
        char *p = realloc(d->nom, cap);
        if (!p) {
            return false;
        }
        d->nom = p;
        d->cap = cap;
    }
    d->nom[d->n] = tipo;
    memcpy(d->nom + d->n + 1, nom, l - 1);
    d->n += l;
    return true;
}
static DirC *dc_de(const char *dir, bool leer)
{
    DirC *v = &g_dc[0];
    time_t ya = time(NULL);
    for (int i = 0; i < DC_MAX; i++) {
        DirC *d = &g_dc[i];
        if (d->dir[0] && !strcmp(d->dir, dir)) {
            if (ya - d->cuando < DC_VIDA && ya >= d->cuando) {
                d->uso = ++g_dc_uso;
                g_dc_dadas += leer;
                return d;
            }
            dc_suelta(d);
        }
        if (!d->dir[0]) {
            d->uso = 0; /* vacía: la primera que se toma */
        }
        if (d->uso < v->uso) {
            v = d; /* la que lleva más sin usarse */
        }
    }
    DIR *h = leer && strlen(dir) < sizeof(v->dir) ? opendir(dir) : NULL;
    if (!h) {
        return NULL;
    }
    dc_suelta(v);
    struct dirent *de;
    bool ok = true;
    while (ok && (de = readdir(h))) {
        ok = dc_pon(v, de->d_name, 0);
    }
    closedir(h);
    g_dc_leidas++;
    if (!ok) {
        dc_suelta(v);
        return NULL;
    }
    snprintf(v->dir, sizeof(v->dir), "%s", dir);
    v->cuando = ya;
    v->uso = ++g_dc_uso;
    return v;
}
static char *dc_nombre(const DirC *d, const char *nom)
{
    for (size_t i = 0; i < d->n; i += strlen(d->nom + i + 1) + 2) {
        if (!strcasecmp(d->nom + i + 1, nom)) {
            return d->nom + i;
        }
    }
    return NULL;
}
/* El nombre de verdad de tok en la carpeta dir (y qué es, si ya se miró). */
static bool dc_busca(const char *dir, const char *tok, char *match, size_t cap)
{
    if (g_dc_no < 0) {
        g_dc_no = getenv("XNX_SIN_NOMBRES") != NULL;
    }
    if (g_dc_no) {
        dc_todo();
    }
    const DirC *d = dc_de(dir, true);
    const char *q = d ? dc_nombre(d, tok) : NULL;
    if (!q) {
        return false;
    }
    snprintf(match, cap, "%s", q + 1);
    return true;
}
static DirC *dc_padre(const char *host, const char **nom)
{
    char dir[640];
    const char *b = strrchr(host, '/');
    if (!b) {
        return NULL;
    }
    snprintf(dir, sizeof(dir), "%.*s", (int)(b - host), host);
    *nom = b + 1;
    return dc_de(dir, false);
}
/* ¿1 archivo, 2 carpeta, 0 no se sabe? */
static int dc_tipo(const char *host)
{
    const char *nom, *q;
    const DirC *d = dc_padre(host, &nom);
    return d && (q = dc_nombre(d, nom)) ? *q : 0;
}
/* host existe (recién hecho, o recién mirado) */
static void dc_mas(const char *host, char tipo)
{
    const char *nom;
    DirC *d = dc_padre(host, &nom);
    char *q = d ? dc_nombre(d, nom) : NULL;
    if (q) {
        *q = tipo;
    } else if (d && !dc_pon(d, nom, tipo)) {
        dc_suelta(d);
    }
}
/* host ya no está (ni lo que tuviera adentro) */
static void dc_menos(const char *host)
{
    const char *nom;
    DirC *d = dc_padre(host, &nom);
    char *q = d ? dc_nombre(d, nom) : NULL;
    if (q) {
        size_t l = strlen(q + 1) + 2, at = (size_t)(q - d->nom);
        memmove(q, q + l, d->n - at - l);
        d->n -= l;
    }
    size_t n = strlen(host);
    for (int i = 0; i < DC_MAX; i++) {
        if (!strncasecmp(g_dc[i].dir, host, n) && (!g_dc[i].dir[n] || g_dc[i].dir[n] == '/')) {
            dc_suelta(&g_dc[i]);
        }
    }
}

static bool g_part_hecha[PARTES];

/* v0.20.53: con Insignia el disco es otro (la cuenta, las actualizaciones y lo
 * descargado de cada juego: TDATA\<título>\$u, $c...), pero las partidas son las
 * de siempre. Antes, al encenderlo, parecía que se habían borrado. */
static const char *raiz_de(const Kernel *k, const char *rel, bool *aparte)
{
    while (*rel == '\\') {
        rel++;
    }
    if (!k->hdd_partidas[0] || (strncasecmp(rel, "UDATA", 5) && strncasecmp(rel, "TDATA", 5)) || (rel[5] && rel[5] != '\\')) {
        return k->hdd_root;
    }
    const char *t = (rel[0] | 0x20) == 't' && rel[5] ? strchr(rel + 6, '\\') : NULL;
    *aparte = t && t[1] == '$';
    return *aparte ? k->hdd_root : k->hdd_partidas;
}

/* Ruta en la SD de algo dentro de una partición, buscando cada nombre sin
 * distinguir mayúsculas. 1 si existe, 0 si solo falta el último, -1 si
 * falta una carpeta. */
static int host_path(Kernel *k, int part, const char *rel, char *out, size_t cap)
{
    bool aparte = false; /* carpetas de Xbox Live: las de antes de la suya, que estén */
    const char *raiz = part == 1 ? raiz_de(k, rel, &aparte) : k->hdd_root;
    size_t len = (size_t)snprintf(out, cap, "%s/Partition%d", raiz, part);
    if (part < 0 || part >= PARTES || !g_part_hecha[part]) { /* v0.20.43: una vez; eran cinco idas a la SD por cada archivo abierto */
        mkdirs(out);
        dc_todo();
        if (part >= 0 && part < PARTES) {
            g_part_hecha[part] = true;
        }
        g_cache_part = part >= 3 ? part : g_cache_part;
    }
    char tmp[300];
    { /* v0.20.65: solo lo que falta escribir (o cerrar) de ese archivo, no de todos */
        char todo[640];
        size_t n = (size_t)snprintf(todo, sizeof(todo), "%s", out);
        for (const char *p = rel; *p && n + 2 < sizeof(todo);) {
            p += strspn(p, "\\");
            size_t t = strcspn(p, "\\");
            if (t) {
                n += (size_t)snprintf(todo + n, sizeof(todo) - n, "/%.*s", (int)t, p);
            }
            p += t;
        }
        aio_drain_id(host_id(todo));
    }
    snprintf(tmp, sizeof(tmp), "%s", rel);
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        bool last = !save || !*save;
        char match[256] = "";
        dc_busca(out, tok, match, sizeof(match));
        len += (size_t)snprintf(out + len, cap > len ? cap - len : 0, "/%s", match[0] ? match : tok);
        if (!match[0]) {
            if (aparte && !last && tok[0] != '$') {
                mkdir(out, 0775); /* TDATA y la del juego están en el disco de siempre */
                dc_todo();
                continue;
            }
            return last ? 0 : -1;
        }
    }
    return 1;
}

/* ---- v0.20.5: las letras del menú del Xbox ----
 * El update.xbe de Halo 2 (y otros programas de Xbox Live) dibuja su texto con
 * los .xtf que el menú del Xbox deja en su disco duro (C:, la partición 2).
 * XboxNX no trae ese menú, y sin la letra el programa se caía. Si el jugador
 * no tiene la suya, se le deja una hecha de una fuente libre (tools/mkxtf.py).
 * Formato (xboxdevwiki.net/Xtf): "XTF0", largo y nombre, GLYPHSET, por letra
 * sus medidas y dónde está su dibujo, y los dibujos (triángulos).
 * La documentación no dice desde dónde se cuenta ese "dónde": del principio
 * del archivo o de los dibujos. Los dibujos van en tramos repetidos, para que
 * las dos cuentas den en la misma letra. */
#include "xtf_font.inc"
#define XTF_NAME "XboxNX Sans"

static bool is_xtf(const char *p)
{
    size_t l = strlen(p);
    return l > 4 && !strcasecmp(p + l - 4, ".xtf");
}

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static uint8_t *xtf_build(size_t *len)
{
    const uint32_t nl = 32, n = sizeof(k_xtf_met) / 28, G = 8 + nl + sizeof(k_xtf_gset) + sizeof(k_xtf_met);
    uint8_t *f = calloc(1, G + 4 * sizeof(k_xtf_dat) + 4 * G);
    if (!f) {
        return NULL;
    }
    memcpy(f, "XTF0", 4);
    f[4] = (uint8_t)nl;
    strcpy((char *)f + 8, XTF_NAME);
    memcpy(f + 8 + nl, k_xtf_gset, sizeof(k_xtf_gset));
    uint8_t *m = f + 8 + nl + sizeof(k_xtf_gset);
    memcpy(m, k_xtf_met, sizeof(k_xtf_met));
    uint32_t block = G, at = 0; /* cada tramo: G bytes, y detrás su copia */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t o = le32(m + i * 28 + 24), e = i + 1 < n ? le32(k_xtf_met + (i + 1) * 28 + 24) : (uint32_t)sizeof(k_xtf_dat);
        if (at + (e - o) > G) {
            block += 2 * G;
            at = 0;
        }
        uint32_t v = block + at;
        memcpy(f + v, k_xtf_dat + o, e - o);
        memcpy(f + v + G, k_xtf_dat + o, e - o);
        for (int j = 0; j < 4; j++) {
            m[i * 28 + 24 + (uint32_t)j] = (uint8_t)(v >> (8 * j));
        }
        at += e - o;
    }
    *len = block + 2 * G;
    return f;
}

static bool xtf_write(const char *host)
{
    size_t n;
    uint8_t *f = xtf_build(&n);
    FILE *o = f ? fopen(host, "wb") : NULL;
    bool ok = o && fwrite(f, 1, n, o) == n;
    if (o) {
        ok &= fclose(o) == 0;
        if (!ok) {
            remove(host);
        }
    }
    dc_todo();
    free(f);
    return ok;
}

/* Las originales, si el disco del jugador las trae: los juegos de Xbox Live
 * llevan instaladores del menú (dashupdate.xbe...) con sus archivos como
 * secciones. Una sección que empieza por "XTF" es una letra; su nombre va en
 * la cabecera. Cuántas se copiaron. */
typedef struct FontScan { Kernel *k; int n; } FontScan;

static void font_scan(void *ctx, const char *name, uint32_t size, bool dir)
{
    FontScan *s = ctx;
    size_t l = strlen(name);
    XDiscFile f;
    uint8_t h[0x180], *hdr;
    if (dir || l < 5 || strcasecmp(name + l - 4, ".xbe") || size < 0x1000 || !xdisc_find(s->k->disc, name, &f) ||
        !xdisc_read(s->k->disc, &f, 0, h, sizeof(h)) || memcmp(h, "XBEH", 4)) {
        return;
    }
    uint32_t base = le32(h + 0x104), hs = le32(h + 0x108), ns = le32(h + 0x11C), sh = le32(h + 0x120) - base;
    if (hs > size || hs > (4u << 20) || ns > 4096 || sh > hs || ns * 56 > hs - sh || !(hdr = malloc(hs))) {
        return;
    }
    if (xdisc_read(s->k->disc, &f, 0, hdr, hs)) {
        for (uint32_t i = 0; i < ns; i++) {
            uint32_t off = le32(hdr + sh + i * 56 + 0xC), n = le32(hdr + sh + i * 56 + 0x10);
            uint8_t t[40];
            if (n < 64 || n > (32u << 20) || !xdisc_read(s->k->disc, &f, off, t, sizeof(t)) || memcmp(t, "XTF", 3) || le32(t + 4) != 32) {
                continue;
            }
            char nm[80], p[400];
            t[39] = 0;
            snprintf(nm, sizeof(nm), "fonts\\%s.xtf", (const char *)t + 8);
            for (char *q = nm + 6; *q; q++) {
                *q = isalnum((unsigned char)*q) || *q == '.' || *q == '_' || *q == '-' ? *q : ' ';
            }
            uint8_t *b = malloc(n);
            bool ours = false;
            if (b && xdisc_read(s->k->disc, &f, off, b, n) && host_path(s->k, 2, nm, p, sizeof(p)) >= 0) {
                FILE *o = fopen(p, "rb"); /* la de XboxNX se cambia; otra, no */
                uint8_t was[24] = {0};
                ours = !o || (fread(was, 1, 24, o) == 24 && !strcmp((char *)was + 8, XTF_NAME));
                if (o) {
                    fclose(o);
                }
                o = ours ? fopen(p, "wb") : NULL;
                if (o) {
                    s->n += fwrite(b, 1, n, o) == n;
                    fclose(o);
                    dc_todo();
                }
            }
            free(b);
        }
    }
    free(hdr);
}

int kio_dash_fonts(Kernel *k)
{
    static const char *const names[] = {"HGGothicM.xtf", "XBox Book.xtf", "Xbox.xtf",
                                        "fonts\\HGGothicM.xtf", "fonts\\XBox Book.xtf", "fonts\\Xbox.xtf"};
    char p[400];
    snprintf(p, sizeof(p), "%s/Partition2/fonts", k->hdd_root);
    mkdirs(p);
    FontScan s = {k, 0};
    if (k->disc) {
        XDiscFile root = xdisc_root(k->disc);
        xdisc_list(k->disc, &root, font_scan, &s);
    }
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (host_path(k, 2, names[i], p, sizeof(p)) == 0) {
            xtf_write(p);
        }
    }
    return s.n;
}

/* Sectores crudos que deben durar: los de configuración (partición 0) y la
 * cabeza de cada partición de caché, en raw-partitionN.bin. */
static void raw_io(Kernel *k, int part, uint64_t off, uint8_t *buf, uint32_t len, bool write)
{
    uint32_t n = off < RAW_KEEP ? (uint32_t)(RAW_KEEP - off < len ? RAW_KEEP - off : len) : 0;
    if (!write) {
        memset(buf, 0, len);
    }
    if (!n) {
        return;
    }
    char p[260];
    snprintf(p, sizeof(p), "%s/raw-partition%d.bin", k->hdd_root, part);
    FILE *f = fopen(p, write ? "r+b" : "rb");
    if (!f && write) {
        f = fopen(p, "w+b");
    }
    if (!f) {
        return;
    }
    if (fseeko(f, (off_t)off, SEEK_SET) == 0) {
        if (write) {
            fwrite(buf, 1, n, f);
        } else {
            size_t got = fread(buf, 1, n, f);
            (void)got;
        }
    }
    fclose(f);
}

static void remove_tree(const char *dir, bool self)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        char p[600];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tree(p, true);
        } else {
            remove(p);
        }
    }
    if (d) {
        closedir(d);
    }
    if (self) {
        rmdir(dir);
    }
    dc_todo();
}

/* ------------------------------------------------------------- archivos */

static KFile *file_new(void)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (!g_files[i].used) {
            memset(&g_files[i], 0, sizeof(g_files[i]));
            g_files[i].used = true;
            return &g_files[i];
        }
    }
    return NULL;
}

static void rc_drop_path(const char *host);

/* v0.20.9: en la Switch, un archivo abierto para escribir no se puede abrir
 * otra vez (ni para leer), y en el Xbox sí. Por eso los que abren el mismo
 * archivo comparten el FILE del primero (se cierra con el último), y nadie
 * más lo abre por su nombre mientras tanto (el lector en segundo plano daba
 * "error de disco" y la actualización de Halo 2 se cortaba). */

static KFile *host_opened(const char *host)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_files[i].used && g_files[i].fp && !strcasecmp(g_files[i].host, host)) {
            return &g_files[i];
        }
    }
    return NULL;
}

/* v0.20.43: lo ocupado de cada partición. Preguntar cuánto queda libre (lo
 * hacen antes de guardar) recorría la partición entera, un stat por archivo: con
 * los guardados de varios juegos, cientos de ms en la SD cada vez. Ahora se
 * recorre una vez, y después se suma y se resta lo que va cambiando. */
static struct {
    bool ok;
    uint64_t usado;
} g_ocupa[PARTES];

static uint64_t en_clusters(int part, uint64_t n)
{
    uint64_t cl = (uint64_t)(g_cluster_sectors[part] ? g_cluster_sectors[part] : 32) * 512u;
    return (n + cl - 1) / cl * cl;
}

static void ocupa_cambio(int part, uint64_t antes, uint64_t ahora)
{
    if (part >= 1 && part < PARTES && g_ocupa[part].ok) {
        uint64_t mas = g_ocupa[part].usado + en_clusters(part, ahora), menos = en_clusters(part, antes);
        g_ocupa[part].usado = mas > menos ? mas - menos : 0;
    }
}

static void ocupa_olvidar(int part)
{
    if (part >= 1 && part < PARTES) {
        g_ocupa[part].ok = false;
    }
}

/* El tamaño, para todos los que comparten el FILE (grow: solo si crece). */
static void size_set(const FILE *fp, uint64_t size, bool grow)
{
    for (int i = 0; i < MAX_FILES; i++) { /* lo ocupado, una vez por archivo */
        const KFile *f = &g_files[i];
        if (f->used && f->fp == fp && (!grow || !f->size_ok || size > f->size)) {
            if (f->size_ok) {
                ocupa_cambio(f->partition, f->size, size);
            } else {
                ocupa_olvidar(f->partition);
            }
            break;
        }
    }
    for (int i = 0; i < MAX_FILES; i++) {
        KFile *f = &g_files[i];
        if (f->used && f->fp == fp && (!grow || (f->size_ok && size > f->size))) {
            f->size = size;
            f->size_ok = true;
        }
    }
}

static void ard_settle(void);

static void fp_release(KFile *f, bool luego)
{
    bool other = false;
    for (int i = 0; i < MAX_FILES; i++) {
        other |= &g_files[i] != f && g_files[i].used && g_files[i].fp == f->fp;
    }
    if (!other) {
        ard_settle(); /* nadie lo está leyendo */
        if (!luego || !aio_cierra(f->fp, host_id(f->host))) {
            fclose(f->fp);
        }
    }
    f->fp = NULL;
    f->size_ok = false;
}

/* v0.20.9: la Switch no renombra un archivo abierto (ni la carpeta que lo
 * tiene), y el Xbox renombra justo el que tiene abierto: cerrarlos, renombrar
 * y abrirlos otra vez con el nombre que tengan. */
static uint32_t rename_open(KFile *f, int dev, const char *host, const char *path, bool exists)
{
    char from[320], fpath[300];
    snprintf(from, sizeof(from), "%s", f->host);
    snprintf(fpath, sizeof(fpath), "%s", f->path);
    if (!strcmp(from, host)) {
        return ST_SUCCESS;
    }
    if (exists && strcasecmp(from, host) && host_opened(host)) {
        return ST_ACCESS_DENIED; /* el que se iba a reemplazar está abierto */
    }
    aio_drain();
    rc_drop_path(from);
    rc_drop_path(host);
    size_t n = strlen(from), pn = strlen(fpath);
    bool shut[MAX_FILES] = {false}, sabido[MAX_FILES] = {false};
    for (int i = 0; i < MAX_FILES; i++) {
        KFile *g = &g_files[i];
        if (g->used && g->fp && !strncasecmp(g->host, from, n) && (!g->host[n] || g->host[n] == '/')) {
            shut[i] = true;
            sabido[i] = g->size_ok;
            rc_drop_path(g->host);
        }
    }
    for (int i = 0; i < MAX_FILES; i++) {
        if (shut[i] && g_files[i].fp) {
            fp_release(&g_files[i], false);
        }
    }
    if (exists && strcasecmp(from, host)) {
        struct stat st;
        if (stat(host, &st) == 0 && !S_ISDIR(st.st_mode) && dev == f->partition) {
            ocupa_cambio(dev, (uint64_t)st.st_size, 0);
        } else {
            ocupa_olvidar(dev);
        }
        remove(host);
        dc_menos(host);
    }
    if (dev != f->partition) { /* a otra partición */
        ocupa_olvidar(dev);
        ocupa_olvidar(f->partition);
    }
    bool ok = rename(from, host) == 0;
    if (ok) {
        dc_menos(from);
        dc_mas(host, f->is_dir ? 2 : 1);
    } else {
        dc_todo();
    }
    for (int i = 0; i < MAX_FILES; i++) {
        KFile *g = &g_files[i];
        if (ok && g->used && g->kind == F_HOST && !strncasecmp(g->host, from, n) && (!g->host[n] || g->host[n] == '/')) {
            char t[640];
            snprintf(t, sizeof(t), "%s%s", host, g->host + n);
            snprintf(g->host, sizeof(g->host), "%.319s", t);
            if (!strncasecmp(g->path, fpath, pn)) {
                snprintf(t, sizeof(t), "%s%s", path, g->path + pn);
                snprintf(g->path, sizeof(g->path), "%.299s", t);
            }
        }
        if (shut[i]) {
            KFile *o = host_opened(g->host);
            g->fp = o ? o->fp : fopen(g->host, "r+b");
            g->size_ok = sabido[i] && g->fp;
            if (ok && !strncasecmp(g->host, host, strlen(host))) {
                g->partition = dev;
            }
        }
    }
    return ok ? ST_SUCCESS : ST_ACCESS_DENIED;
}

static void file_drop(Kernel *k, KFile *f)
{
    const bool sabido = f->size_ok;
    const uint64_t tam = f->size;
    if (f->fp) {
        if (f->del) {
            aio_drain();
        }
        fp_release(f, !f->del);
    }
    if (f->del && f->kind == F_HOST) {
        rc_drop_path(f->host);
    }
    if (f->del && f->kind == F_HOST) {
        bool other = false;
        for (int i = 0; i < MAX_FILES; i++) {
            other |= &g_files[i] != f && g_files[i].used && !strcmp(g_files[i].host, f->host);
        }
        if (!other) {
            if (f->is_dir) {
                rmdir(f->host);
                dc_todo(); /* pudo no estar vacía */
            } else {
                if (sabido) {
                    ocupa_cambio(f->partition, tam, 0);
                } else {
                    ocupa_olvidar(f->partition);
                }
                remove(f->host);
                dc_menos(f->host);
            }
        }
    }
    free(f->listing);
    memset(f, 0, sizeof(*f));
    if (k->files_open) {
        k->files_open--;
    }
}

static void event_init(Kernel *k, uint32_t ev, uint8_t type, bool signaled)
{
    uint8_t *p = vm_host(k->vm, ev);
    p[0] = type;
    p[1] = 0;
    p[2] = 4;
    p[3] = 0;
    vm_wr32(k->vm, ev + 4, signaled);
    vm_wr32(k->vm, ev + 8, ev + 8);
    vm_wr32(k->vm, ev + 12, ev + 8);
}

static uint32_t file_handle(Kernel *k, KFile *f)
{
    ObType type = f->kind == F_LINK ? OB_SYMLINK : OB_FILE;
    uint32_t obj = kob_create(k, type, FILE_OBJECT_SIZE);
    if (!obj) {
        return 0;
    }
    for (uint32_t i = 0; i < FILE_OBJECT_SIZE; i += 4) {
        vm_wr32(k->vm, obj + i, 0);
    }
    vm_wr32(k->vm, obj, 5); /* IO_TYPE_FILE */
    event_init(k, obj + FO_LOCK, 1, false);
    event_init(k, obj + K_FO_EVENT, 0, false);
    vm_wr32(k->vm, obj + FO_INDEX, (uint32_t)(f - g_files));
    vm_wr32(k->vm, obj + FO_FSCONTEXT, obj + FO_FCB);
    if (f->kind == F_DISC) {
        vm_wr32(k->vm, obj + FO_FCB, f->disc.sector); /* GDFX: el sector de inicio */
    } else {
        vm_wr32(k->vm, obj + FO_FCB, 1);              /* FATX: sin clave */
    }
    k->files_open++;
    return kob_handle(k, obj, type);
}

static KFile *file_of(Kernel *k, uint32_t handle)
{
    ObType type;
    uint32_t obj = kob_lookup(k, handle, &type);
    if (!obj || (type != OB_FILE && type != OB_SYMLINK)) {
        return NULL;
    }
    uint32_t i = vm_rd32(k->vm, obj + FO_INDEX);
    return i < MAX_FILES && g_files[i].used ? &g_files[i] : NULL;
}

void kio_close(Kernel *k, uint32_t object)
{
    uint32_t i = vm_rd32(k->vm, object + FO_INDEX);
    if (i < MAX_FILES && g_files[i].used) {
        file_drop(k, &g_files[i]);
    }
}

static uint64_t file_size(const KFile *f)
{
    if (f->kind == F_DISC) {
        return f->disc.size;
    }
    if (f->kind != F_HOST || f->is_dir) {
        return 0;
    }
    if (f->fp) {
        /* del archivo abierto: en la Switch, stat() de un archivo abierto
         * para escribir falla (el sistema no lo deja abrir otra vez) y daba
         * tamaño 0: las lecturas de la caché de Halo 2 eran fin de archivo */
        if (f->size_ok) {
            return f->size; /* v0.20.10: sin esperar a lo que se escribe ni a lo que se lee */
        }
        FILE *fp = f->fp;
        aio_drain_id(host_id(f->host));
        am_lock(&g_fdm);
        off_t cur = ftello(fp), end = -1;
        if (fseeko(fp, 0, SEEK_END) == 0) {
            end = ftello(fp);
            fseeko(fp, cur, SEEK_SET);
        }
        am_unlock(&g_fdm);
        if (end >= 0) {
            size_set(fp, (uint64_t)end, false);
            return (uint64_t)end;
        }
    }
    struct stat st;
    return stat(f->host, &st) == 0 ? (uint64_t)st.st_size : 0;
}

/* Nombre relativo a RootDirectory: \?? para las rutas DOS de XAPI ("D:\x"),
 * o la carpeta de un handle abierto. */
static bool resolve_name(Kernel *k, uint32_t root, char *name, size_t cap)
{
    char joined[600];
    if (root == OB_DOS_DEVICES) {
        snprintf(joined, sizeof(joined), "\\??\\%s", name);
    } else if (root) {
        const KFile *rf = file_of(k, root);
        if (!rf) {
            return false;
        }
        snprintf(joined, sizeof(joined), "%s\\%s", rf->path, name);
    } else {
        return true;
    }
    snprintf(name, cap, "%s", joined);
    return true;
}

/* Abre (y crea) para NtCreateFile/NtOpenFile. *info: lo que va al IoStatusBlock. */
static uint32_t do_open_(KCall *c, uint32_t access, uint32_t attrs, uint32_t disposition, uint32_t options,
                         uint32_t *handle, uint32_t *info);

/* Abre y, si falla, lo apunta para la pantalla (un juego que reintenta
 * abrir un archivo que no encuentra se queda en negro sin decir nada). */
static uint32_t do_open(KCall *c, uint32_t access, uint32_t attrs, uint32_t disposition, uint32_t options,
                        uint32_t *handle, uint32_t *info)
{
    uint32_t st = do_open_(c, access, attrs, disposition, options, handle, info);
    if (st != ST_SUCCESS) {
        Kernel *k = c->k;
        char name[300];
        ansi(k, vm_rd32(k->vm, attrs + 4), name, sizeof(name));
        size_t n = strlen(name), cap = sizeof(k->last_fail) - 12;
        snprintf(k->last_fail, sizeof(k->last_fail), "%08X %s", (unsigned)st, n > cap ? name + n - cap : name);
        k->open_fails++;
    }
    return st;
}

static uint32_t do_open_(KCall *c, uint32_t access, uint32_t attrs, uint32_t disposition, uint32_t options,
                         uint32_t *handle, uint32_t *info)
{
    Kernel *k = c->k;
    char name[300], path[300];
    ansi(k, vm_rd32(k->vm, attrs + 4), name, sizeof(name));
    note(c, "%s", name);
    if (!resolve_name(k, vm_rd32(k->vm, attrs), name, sizeof(name))) {
        return ST_INVALID_HANDLE;
    }
    if (!canon(name, path, sizeof(path))) {
        return ST_OBJECT_PATH_NOT_FOUND;
    }
    note(c, "%s", path);
    const char *rel;
    int dev = device_of(path, &rel);
    *info = 5; /* FILE_DOES_NOT_EXIST */
    KFile *f = NULL;
    if (dev == -2) {
        const char *last = strrchr(path, '\\');
        size_t at = last ? (size_t)(last - path) : 0;
        bool in_dir = at == 0 || (at == 3 && !strncmp(path, "\\??", 3)) || (at == 7 && prefix_ci(path, "\\Device"));
        return in_dir ? ST_OBJECT_NAME_NOT_FOUND : ST_OBJECT_PATH_NOT_FOUND;
    }
    if (dev == -1) {
        if (!k->disc) {
            return ST_NO_MEDIA;
        }
        if (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) {
            return ST_MEDIA_WRITE_PROTECTED;
        }
        XDiscFile df;
        if (!xdisc_find(k->disc, rel, &df)) {
            return ST_OBJECT_NAME_NOT_FOUND;
        }
        bool dir = df.attr & 0x10;
        if ((options & FILE_DIRECTORY_FILE) && !dir) {
            return ST_NOT_A_DIRECTORY;
        }
        if ((options & FILE_NON_DIRECTORY_FILE) && dir) {
            return ST_FILE_IS_A_DIRECTORY;
        }
        f = file_new();
        if (!f) {
            return ST_INSUFFICIENT_RESOURCES;
        }
        f->kind = *rel ? F_DISC : F_VOLUME;
        f->partition = -1;
        f->disc = df;
        f->is_dir = dir;
        *info = 1; /* FILE_OPENED */
    } else if (dev == 0) {
        /* la partición 0 es el disco entero, abierto crudo */
        if (*rel) {
            return ST_OBJECT_NAME_NOT_FOUND;
        }
        f = file_new();
        if (!f) {
            return ST_INSUFFICIENT_RESOURCES;
        }
        f->kind = F_VOLUME;
        f->partition = 0;
        *info = 1;
    } else {
        char host[320];
        int exists = host_path(k, dev, rel, host, sizeof(host));
        if (exists < 0) {
            return ST_OBJECT_PATH_NOT_FOUND;
        }
        struct stat st;
        /* v0.20.66: si ya se sabe que es un archivo, su tamaño sale de abrirlo; hace
         * falta mirarlo antes solo si se va a vaciar (cuánto deja de ocupar) */
        const bool sabido = exists && *rel && dc_tipo(host) == 1 &&
                            (disposition == FILE_OPEN || disposition == FILE_OPEN_IF || disposition == FILE_CREATE);
        const bool hay_st = exists && !sabido && stat(host, &st) == 0;
        bool is_dir = hay_st && S_ISDIR(st.st_mode);
        if (hay_st && *rel) {
            dc_mas(host, is_dir ? 2 : 1);
        }
        const KFile *otro = host_opened(host);
        if (!*rel) {
            is_dir = true;
        }
        if (exists && !is_dir) {
            for (int i = 0; i < MAX_FILES; i++) {
                if (g_files[i].used && g_files[i].del && !strcmp(g_files[i].host, host)) {
                    return ST_DELETE_PENDING;
                }
            }
        }
        if (exists && disposition == FILE_CREATE) {
            return ST_OBJECT_NAME_COLLISION;
        }
        if (!exists && dev == 2 && disposition == FILE_OPEN && is_xtf(host)) {
            exists = xtf_write(host); /* v0.20.5: una letra del menú del Xbox */
        }
        if (!exists && (disposition == FILE_OPEN || disposition == FILE_OVERWRITE)) {
            return ST_OBJECT_NAME_NOT_FOUND;
        }
        if (exists && is_dir && (options & FILE_NON_DIRECTORY_FILE)) {
            return ST_FILE_IS_A_DIRECTORY;
        }
        if (exists && !is_dir && (options & FILE_DIRECTORY_FILE)) {
            return ST_NOT_A_DIRECTORY;
        }
        FILE *fp = NULL;
        if (!exists && (options & FILE_DIRECTORY_FILE)) {
            if (mkdir(host, 0775) != 0) {
                dc_todo();
                return ST_ACCESS_DENIED;
            }
            dc_mas(host, 2);
            is_dir = true;
            *info = 2; /* FILE_CREATED */
        } else if (!is_dir) {
            const char *mode = "r+b";
            if (!exists) {
                mode = "w+b";
                *info = 2;
            } else if (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ||
                       disposition == FILE_SUPERSEDE) {
                mode = "w+b";
                *info = disposition == FILE_SUPERSEDE ? 0 : 3;
            } else {
                *info = 1;
            }
            KFile *o = host_opened(host);
            if (o) {
                aio_drain_id(host_id(host));
                fp = o->fp;
                if (mode[0] == 'w') { /* empezar de cero, sin cerrarlo */
                    fflush(fp);
                    ard_settle();
                    if (ftruncate(fileno(fp), 0) != 0) {
                        return ST_ACCESS_DENIED;
                    }
                    size_set(fp, 0, false);
                    rc_drop_path(host);
                }
            } else {
                const uint64_t t0 = prof_now_ns();
                fp = fopen(host, mode);
                g_abre_ns += prof_now_ns() - t0;
                g_abre_n++;
                if (!fp) {
                    dc_todo();
                } else if (!exists) {
                    dc_mas(host, 1);
                }
                if (fp && exists && mode[0] == 'w') {
                    if (hay_st) {
                        ocupa_cambio(dev, (uint64_t)st.st_size, 0);
                    } else {
                        ocupa_olvidar(dev);
                    }
                }
            }
            if (!fp) {
                return ST_ACCESS_DENIED;
            }
        } else {
            *info = 1;
        }
        f = file_new();
        if (!f) {
            if (fp && !host_opened(host)) {
                fclose(fp);
            }
            return ST_INSUFFICIENT_RESOURCES;
        }
        f->kind = F_HOST;
        f->partition = dev;
        f->fp = fp;
        f->is_dir = is_dir;
        snprintf(f->host, sizeof(f->host), "%s", host);
        if (fp && !is_dir) { /* v0.20.43: el tamaño, desde que se abre */
            if (otro) {
                f->size = otro->size, f->size_ok = otro->size_ok;
            } else {
                f->size = *info == 1 && hay_st ? (uint64_t)st.st_size : 0;
                f->size_ok = *info != 1 || hay_st;
                if (!f->size_ok && fseeko(fp, 0, SEEK_END) == 0) { /* v0.20.66: recién abierto, nadie más lo usa */
                    const off_t fin = ftello(fp);
                    f->size_ok = fin >= 0 && fseeko(fp, 0, SEEK_SET) == 0;
                    f->size = f->size_ok ? (uint64_t)fin : 0;
                }
            }
        }
    }
    snprintf(f->path, sizeof(f->path), "%s", path);
    f->async = !(options & FILE_SYNCHRONOUS_IO);
    f->can_write = (access & ACCESS_WRITES) != 0;
    *handle = file_handle(k, f);
    if (!*handle) {
        file_drop(k, f);
        return ST_INSUFFICIENT_RESOURCES;
    }
    return ST_SUCCESS;
}

/* NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize,
 *   FileAttributes, ShareAccess, CreateDisposition, CreateOptions) */
static uint64_t NtCreateFile(KCall *c)
{
    uint32_t h = 0, info = 0;
    uint32_t st = do_open(c, c->a[1], c->a[2], c->a[7], c->a[8], &h, &info);
    io_status(c->k, c->a[3], st, info);
    if (st == ST_SUCCESS) {
        vm_wr32(c->vm, c->a[0], h);
    }
    return st;
}

/* NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions) */
static uint64_t NtOpenFile(KCall *c)
{
    uint32_t h = 0, info = 0;
    uint32_t st = do_open(c, c->a[1], c->a[2], FILE_OPEN, c->a[5], &h, &info);
    io_status(c->k, c->a[3], st, info);
    if (st == ST_SUCCESS) {
        vm_wr32(c->vm, c->a[0], h);
    }
    return st;
}

/* ------------------------------------------------------------- leer, escribir */

static void set_event(KCall *c, uint32_t ev)
{
    vm_wr32(c->vm, ev + 4, 1);
    kps_signaled(c);
}

/* Terminó una E/S con a[] = (FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, ...):
 * su evento (o el del objeto archivo) queda señalado. */
static void complete(KCall *c)
{
    if (c->a[2]) { /* ApcRoutine: un APC al hilo (ReadFileEx: corre en su próxima espera alertable) */
        kps_queue_apc(c->k, c->k->cur, c->a[2], c->a[3], c->a[4], 0);
    }
    if (c->a[1]) {
        uint32_t ev = kob_lookup(c->k, c->a[1], NULL);
        if (ev) {
            set_event(c, ev);
        }
    } else {
        ObType t;
        uint32_t fo = kob_lookup(c->k, c->a[0], &t);
        if (fo && t == OB_FILE) {
            set_event(c, fo + K_FO_EVENT);
        }
    }
}

/* Una petición asíncrona que terminó informa STATUS_PENDING (como el DMA del
 * Xbox); una que falla de entrada devuelve el error y deja todo como estaba. */
/* Para la pantalla: "L ...ruta" o "E ...ruta" (el final de la ruta). */
static void set_last_io(Kernel *k, char kind, const char *path)
{
    size_t n = strlen(path), cap = sizeof(k->last_io) - 3;
    snprintf(k->last_io, sizeof(k->last_io), "%c %s", kind, n > cap ? path + n - cap : path);
}

static uint32_t io_finish(KCall *c, const KFile *f, uint32_t st, uint32_t n, bool pend)
{
    if (f->async && st >= 0xC0000000u) {
        return st;
    }
    io_status(c->k, c->a[4], st, n);
    complete(c);
    return pend && f->async && (c->a[1] || c->a[2] || f->kind == F_DISC) ? ST_PENDING : st;
}

static uint64_t io_offset(Kernel *k, const KFile *f, uint32_t byte_offset, bool *named)
{
    *named = false;
    if (byte_offset) {
        uint64_t o = (uint64_t)vm_rd32(k->vm, byte_offset) | ((uint64_t)vm_rd32(k->vm, byte_offset + 4) << 32);
        if (o != 0xFFFFFFFFFFFFFFFEull) { /* FILE_USE_FILE_POINTER_POSITION */
            *named = true;
            return o;
        }
    }
    return f->pos;
}

static void io_moved(KFile *f, bool named, uint64_t end)
{
    if (!f->async || !named) {
        f->pos = end;
    }
}

/* Partición de una carpeta raíz abierta (para leerla cruda), o -1. */
static int partition_root(const KFile *f)
{
    if (f->kind != F_HOST || !f->is_dir) {
        return -1;
    }
    const char *rel;
    int d = device_of(f->path, &rel);
    return d >= 0 && !*rel ? d : -1;
}

/* n bytes en off del descriptor, sin mover su posición (la que stdio tiene
 * guardada sigue valiendo). */
static bool fd_pread(int fd, void *buf, size_t n, uint64_t off)
{
    am_lock(&g_fdm);
    off_t cur = lseek(fd, 0, SEEK_CUR);
    if (cur == (off_t)-1 || lseek(fd, (off_t)off, SEEK_SET) == (off_t)-1) {
        am_unlock(&g_fdm);
        return false;
    }
    uint8_t *p = buf;
    bool ok = true;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            ok = false;
            break;
        }
        p += r;
        n -= (size_t)r;
    }
    lseek(fd, cur, SEEK_SET);
    am_unlock(&g_fdm);
    return ok;
}

/* ---- v0.18.69: caché de lecturas en la RAM de la Switch ----
 * Halo 2 lee sin parar sus archivos de caché del disco duro (texturas,
 * sonido y geometría entran y salen de sus 64 MB): en la Switch cada lectura
 * de la SD tardaba 2-5 ms con todo el emulador esperando (hasta un cuarto
 * del tiempo). Los bloques de 64 KB leídos, y los escritos enteros (la copia
 * del mapa que luego se lee), quedan en la RAM hasta RC_BUDGET, los más
 * viejos salen primero. Escribir tira o reemplaza los bloques que toca;
 * truncar, renombrar, borrar o formatear tiran los del archivo (o todos). */
#define RC_BS (64u << 10)
#define RC_HASH 16384u
#define RC_FILES 64
#ifdef __SWITCH__
#define RC_BUDGET (768ull << 20)
#else
#define RC_BUDGET (8ull << 20) /* en la PC, chica: así las pruebas también echan bloques */
#endif

typedef struct RcBlock {
    struct RcBlock *hnext, *newer, *older;
    uint32_t file; /* 0: la imagen del disco (offset absoluto); 1..: g_rc.path[] */
    uint32_t len;  /* bytes válidos desde el principio del bloque */
    uint64_t blk;
    uint8_t data[];
} RcBlock;

static struct {
    RcBlock *hash[RC_HASH];
    RcBlock *newest, *oldest;
    uint64_t bytes;
    char *path[RC_FILES];
    unsigned next_slot;
    const XDisc *disc;
    uint64_t disc_size;
    uint64_t hit, miss; /* bytes servidos de la RAM y de la SD */
    uint64_t ahead;      /* bytes leídos de más por ir en orden */
    uint32_t wgen[RC_FILES]; /* v0.18.71: sube cada vez que se escribe o se tira un archivo */
    uint64_t last_end[RC_FILES];
    uint8_t *tmp;
    size_t tmp_cap;
} g_rc;

static unsigned rc_hash(uint32_t file, uint64_t blk)
{
    return (unsigned)(((blk * 0x9E3779B97F4A7C15ull) >> 37) ^ (file * 0x85EBCA6Bu)) & (RC_HASH - 1);
}

static RcBlock *rc_find(uint32_t file, uint64_t blk)
{
    for (RcBlock *b = g_rc.hash[rc_hash(file, blk)]; b; b = b->hnext) {
        if (b->blk == blk && b->file == file) {
            return b;
        }
    }
    return NULL;
}

static void rc_unlink(RcBlock *b)
{
    RcBlock **pp = &g_rc.hash[rc_hash(b->file, b->blk)];
    while (*pp && *pp != b) {
        pp = &(*pp)->hnext;
    }
    if (*pp) {
        *pp = b->hnext;
    }
    if (b->newer) {
        b->newer->older = b->older;
    } else {
        g_rc.newest = b->older;
    }
    if (b->older) {
        b->older->newer = b->newer;
    } else {
        g_rc.oldest = b->newer;
    }
    g_rc.bytes -= RC_BS;
    free(b);
}

static void rc_front(RcBlock *b)
{
    if (g_rc.newest == b) {
        return;
    }
    /* sacarlo */
    b->newer->older = b->older; /* no es el más nuevo: tiene uno más nuevo */
    if (b->older) {
        b->older->newer = b->newer;
    } else {
        g_rc.oldest = b->newer;
    }
    /* al frente */
    b->newer = NULL;
    b->older = g_rc.newest;
    g_rc.newest->newer = b;
    g_rc.newest = b;
}

static RcBlock *rc_new(uint32_t file, uint64_t blk)
{
    while (g_rc.bytes + RC_BS > RC_BUDGET && g_rc.oldest) {
        rc_unlink(g_rc.oldest);
    }
    RcBlock *b = malloc(sizeof(RcBlock) + RC_BS);
    if (!b) {
        /* sin memoria (la GPU también usa el montón): soltar un cuarto */
        for (uint64_t drop = g_rc.bytes / 4; drop >= RC_BS && g_rc.oldest; drop -= RC_BS) {
            rc_unlink(g_rc.oldest);
        }
        return NULL;
    }
    b->file = file;
    b->blk = blk;
    b->len = 0;
    unsigned h = rc_hash(file, blk);
    b->hnext = g_rc.hash[h];
    g_rc.hash[h] = b;
    b->newer = NULL;
    b->older = g_rc.newest;
    if (g_rc.newest) {
        g_rc.newest->newer = b;
    } else {
        g_rc.oldest = b;
    }
    g_rc.newest = b;
    g_rc.bytes += RC_BS;
    return b;
}

/* Tira los bloques de un archivo (file < RC_FILES) o de todos los del disco duro (RC_FILES). */
static void rc_drop(uint32_t file)
{
    for (unsigned j = 0; j < RC_FILES; j++) {
        if (file == RC_FILES ? j != 0 : j == file) {
            g_rc.wgen[j]++;
        }
    }
    for (RcBlock *b = g_rc.oldest; b;) {
        RcBlock *n = b->newer;
        if (file == RC_FILES ? b->file != 0 : b->file == file) {
            rc_unlink(b);
        }
        b = n;
    }
}

static void rc_drop_host(void) { rc_drop(RC_FILES); }

static void rc_clear(void)
{
    while (g_rc.oldest) {
        rc_unlink(g_rc.oldest);
    }
    for (unsigned i = 0; i < RC_FILES; i++) {
        free(g_rc.path[i]);
        g_rc.path[i] = NULL;
    }
    free(g_rc.tmp);
    g_rc.tmp = NULL;
    g_rc.tmp_cap = 0;
    g_rc.disc = NULL;
}

/* El número de un archivo del disco duro (0: ninguno). */
static uint32_t rc_slot(const char *host, bool create)
{
    for (unsigned i = 1; i < RC_FILES; i++) {
        if (g_rc.path[i] && !strcasecmp(g_rc.path[i], host)) {
            return i;
        }
    }
    if (!create) {
        return 0;
    }
    unsigned s = 1 + g_rc.next_slot++ % (RC_FILES - 1);
    if (g_rc.path[s]) {
        rc_drop(s);
        free(g_rc.path[s]);
    }
    g_rc.last_end[s] = 0;
    g_rc.path[s] = strdup(host);
    return g_rc.path[s] ? s : 0;
}

static void rc_drop_path(const char *host)
{
    uint32_t s = rc_slot(host, false);
    if (s) {
        rc_drop(s);
    }
}

/* Se escribieron len bytes en off del archivo: los bloques enteros pasan a
 * la caché con lo escrito; los que se tocan a medias se tiran. */
static void rc_wrote(const char *host, uint64_t off, const uint8_t *data, uint32_t len)
{
    uint32_t s = rc_slot(host, true);
    if (!s || !len) {
        if (!s) {
            rc_drop_host();
        }
        return;
    }
    g_rc.wgen[s]++;
    uint64_t end = off + len;
    for (uint64_t b = off / RC_BS; b * RC_BS < end; b++) {
        uint64_t bs = b * RC_BS;
        RcBlock *x = rc_find(s, b);
        if (bs >= off && bs + RC_BS <= end) {
            if (!x) {
                x = rc_new(s, b);
            } else {
                rc_front(x);
            }
            if (x) {
                memcpy(x->data, data + (bs - off), RC_BS);
                x->len = RC_BS;
            }
        } else if (x) {
            rc_unlink(x);
        }
    }
}

typedef bool (*RcSrc)(const void *ctx, uint64_t off, void *buf, size_t len);

static bool rc_src_disc(const void *ctx, uint64_t off, void *buf, size_t len) { return xdisc_read_abs(ctx, off, buf, len); }

static bool rc_src_host(const void *ctx, uint64_t off, void *buf, size_t len)
{
    return fd_pread(*(const int *)ctx, buf, len, off);
}

/* [off, off + n) de la fuente (que mide size) a la RAM del Xbox en va, por la caché. */
static bool rc_read(Kernel *k, uint32_t file, uint64_t size, RcSrc src, const void *ctx, uint64_t off, uint32_t va,
                    uint32_t n)
{
    uint64_t end = off + n;
    if (end > size) {
        return false;
    }
    /* leyendo en orden (donde terminó la anterior): se trae algo más adelante */
    bool seq = file < RC_FILES && g_rc.last_end[file] == off && off;
    g_rc.last_end[file < RC_FILES ? file : 0] = end;
    while (off < end) {
        uint64_t b = off / RC_BS, bs = b * RC_BS;
        uint32_t lo = (uint32_t)(off - bs);
        uint32_t hi = (uint32_t)((end < bs + RC_BS ? end : bs + RC_BS) - bs);
        RcBlock *x = rc_find(file, b);
        if (x && x->len >= hi) {
            if (!vm_write(k->vm, va, x->data + lo, hi - lo)) {
                return false;
            }
            rc_front(x);
            g_rc.hit += hi - lo;
            va += hi - lo;
            off = bs + hi;
            continue;
        }
        if (x) {
            rc_unlink(x); /* corto: el archivo creció */
        }
        /* los que faltan seguidos, de una lectura (hasta 4 MB) */
        uint64_t e = b + 1;
        while (e * RC_BS < end && e - b < 64 && !rc_find(file, e)) {
            e++;
        }
        if (seq && e * RC_BS >= end) { /* hasta 256 KB más, si no están */
            uint64_t want = (end + (256u << 10) + RC_BS - 1) / RC_BS;
            while (e < want && e * RC_BS < size && e - b < 64 && !rc_find(file, e)) {
                e++;
            }
        }
        uint64_t re = e * RC_BS < size ? e * RC_BS : size;
        if (re > end) {
            g_rc.ahead += re - (end > bs ? end : bs);
        }
        size_t rl = (size_t)(re - bs);
        if (g_rc.tmp_cap < rl) {
            free(g_rc.tmp);
            g_rc.tmp = malloc(rl);
            g_rc.tmp_cap = g_rc.tmp ? rl : 0;
            if (!g_rc.tmp) {
                return false;
            }
        }
        if (!src(ctx, bs, g_rc.tmp, rl)) {
            return false;
        }
        for (uint64_t y = b; y < e; y++) {
            uint64_t ys = y * RC_BS;
            if (ys >= re) {
                break;
            }
            RcBlock *nb = rc_new(file, y);
            if (!nb) {
                break;
            }
            nb->len = (uint32_t)(re - ys < RC_BS ? re - ys : RC_BS);
            memcpy(nb->data, g_rc.tmp + (ys - bs), nb->len);
        }
        uint64_t ce = end < re ? end : re;
        if (!vm_write(k->vm, va, g_rc.tmp + (off - bs), (size_t)(ce - off))) {
            return false;
        }
        g_rc.miss += ce - off;
        va += (uint32_t)(ce - off);
        off = ce;
    }
    return true;
}

/* ---- v0.18.71: lecturas asíncronas ----
 * Una lectura de un archivo abierto sin E/S síncrona y con algo que avisar
 * (evento, APC o el disco) que no está toda en la caché: la hace un hilo
 * aparte y NtReadFile devuelve STATUS_PENDING al momento (como el DVD del
 * Xbox). Antes todo el emulador esperaba a la SD (2-5 ms por lectura, hasta
 * 6 s de cada 30 al cargar zonas: los tirones). Al terminar, el hilo
 * principal (kio_async_poll) copia los datos al juego, llena la caché si
 * nadie escribió ese archivo mientras, y señala el evento o encola el APC. */
#define ARD_MAX 32
typedef struct ARd {
    int ti;           /* el hilo que la pidió (su APC) */
    uint32_t a[5];    /* FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock */
    uint32_t va, n;   /* el búfer del juego */
    uint64_t bs, re;  /* lo que se lee de la fuente: [bs, re), en bloques de la caché */
    uint64_t abs;     /* donde empieza lo pedido */
    uint64_t size;
    uint32_t slot, wgen;
    int fd;           /* el archivo del host, ya abierto (-1: el disco) */
    uint32_t id;      /* y su número, para esperar lo que falta escribir de él */
    KFile *wait;      /* v0.20.10: un hilo del juego espera esta lectura (E/S síncrona) */
    const XDisc *disc;
    uint8_t *buf;
    bool ok;
} ARd;

static struct {
    bool on, quit;
    AMutex m;
    ACond more, fin;
    ARd q[ARD_MAX];
    unsigned head, rd, tail; /* head..rd: leídas; rd..tail: por leer */
    uint64_t count;          /* las que se hicieron así */
    int frenada;             /* pruebas: una SD que no contesta */
} g_ard;

void kio_async_frenar(bool si) { __atomic_store_n(&g_ard.frenada, si, __ATOMIC_RELEASE); }

static void ard_loop(void)
{
    for (;;) {
        am_lock(&g_ard.m);
        while (g_ard.rd == g_ard.tail && !g_ard.quit) {
            ac_wait(&g_ard.more, &g_ard.m);
        }
        if (g_ard.quit) {
            am_unlock(&g_ard.m);
            return;
        }
        ARd *r = &g_ard.q[g_ard.rd % ARD_MAX];
        am_unlock(&g_ard.m);
        while (__atomic_load_n(&g_ard.frenada, __ATOMIC_ACQUIRE)) {
            struct timespec ms = {0, 1000000};
            nanosleep(&ms, NULL);
        }
        size_t len = (size_t)(r->re - r->bs);
        r->buf = malloc(len ? len : 1);
        if (r->fd >= 0) {
            aio_drain_id(r->id);
            r->ok = r->buf && fd_pread(r->fd, r->buf, len, r->bs);
        } else {
            r->ok = r->buf && xdisc_read_abs(r->disc, r->bs, r->buf, len);
        }
        am_lock(&g_ard.m);
        __atomic_store_n(&g_ard.rd, g_ard.rd + 1, __ATOMIC_RELEASE);
        ac_all(&g_ard.fin);
        am_unlock(&g_ard.m);
    }
}

#ifdef __SWITCH__
static Thread g_ard_thr;
static void ard_entry(void *p) { (void)p; ard_loop(); }
#else
static pthread_t g_ard_thr;
static void *ard_entry(void *p) { (void)p; ard_loop(); return NULL; }
#endif

static bool ard_init(void)
{
    if (g_ard.on) {
        return true;
    }
    if (getenv("XBOXNX_LECTURA_SINCRONA")) {
        return false;
    }
    am_init(&g_ard.m);
    ac_init(&g_ard.more);
    ac_init(&g_ard.fin);
#ifdef __SWITCH__
    /* 0x2B y en el núcleo 2, como el hilo de las escrituras: casi siempre espera a la SD */
    g_ard.on = R_SUCCEEDED(threadCreate(&g_ard_thr, ard_entry, NULL, NULL, 0x10000, 0x2B, 2)) &&
               R_SUCCEEDED(threadStart(&g_ard_thr));
#else
    g_ard.on = pthread_create(&g_ard_thr, NULL, ard_entry, NULL) == 0;
#endif
    return g_ard.on;
}

static void set_event(KCall *c, uint32_t ev);

/* Las que terminaron, en orden (en el hilo principal). */
static void ard_complete(Kernel *k)
{
    for (;;) {
        am_lock(&g_ard.m);
        bool any = g_ard.head != g_ard.rd;
        am_unlock(&g_ard.m);
        if (!any) {
            return;
        }
        ARd *r = &g_ard.q[g_ard.head % ARD_MAX];
        uint32_t st = ST_SUCCESS, n = r->n;
        if (r->ok && vm_write(k->vm, r->va, r->buf + (r->abs - r->bs), r->n)) {
            if (g_rc.wgen[r->slot] == r->wgen && (r->slot == 0 ? g_rc.disc == r->disc : g_rc.path[r->slot] != NULL)) {
                for (uint64_t y = r->bs / RC_BS; y * RC_BS < r->re; y++) {
                    uint64_t ys = y * RC_BS;
                    if (rc_find(r->slot, y)) {
                        continue;
                    }
                    RcBlock *nb = rc_new(r->slot, y);
                    if (!nb) {
                        break;
                    }
                    nb->len = (uint32_t)(r->re - ys < RC_BS ? r->re - ys : RC_BS);
                    memcpy(nb->data, r->buf + (ys - r->bs), nb->len);
                }
            }
            g_rc.miss += r->n;
            if (r->slot && kernel_firma_on() && g_rc.path[r->slot] && strstr(g_rc.path[r->slot], "/Partition1/")) {
                const uint8_t *b = r->buf + (r->abs - r->bs); /* v0.20.53: como en read_into */
                uint32_t a = r->n < 65536 ? r->n : 65536, z = r->n - a < 65536 ? r->n - a : 65536;
                kernel_firma_leyo(b, a);
                kernel_firma_leyo(b + r->n - z, z);
            }
        } else {
            st = ST_DEVICE_DATA_ERROR;
            n = 0;
        }
        free(r->buf);
        r->buf = NULL;
        if (r->wait && r->wait->reading) {
            r->wait->reading--;
        }
        KCall kc;
        memset(&kc, 0, sizeof(kc));
        kc.k = k;
        kc.vm = k->vm;
        memcpy(kc.a, r->a, sizeof(r->a));
        if (r->a[4]) {
            vm_wr32(k->vm, r->a[4], st);
            vm_wr32(k->vm, r->a[4] + 4, n);
        }
        if (r->a[2]) {
            kps_queue_apc(k, r->ti, r->a[2], r->a[3], r->a[4], 0);
        }
        if (r->a[1]) {
            uint32_t ev = kob_lookup(k, r->a[1], NULL);
            if (ev) {
                set_event(&kc, ev);
            }
        } else {
            ObType t;
            uint32_t fo = kob_lookup(k, r->a[0], &t);
            if (fo && t == OB_FILE) {
                set_event(&kc, fo + K_FO_EVENT);
            }
        }
        if (r->wait || (r->a[2] && !r->a[1])) {
            kps_signaled(&kc); /* el APC: que despierte una espera alertable */
        }
        am_lock(&g_ard.m);
        g_ard.head++;
        am_unlock(&g_ard.m);
    }
}

/* Pruebas: olvidar los bloques del disco (que la próxima lectura vaya a la imagen). */
void rc_test_forget_disc(void) { rc_drop(0); }

bool kio_async_pending(void) { return g_ard.on && g_ard.head != __atomic_load_n(&g_ard.tail, __ATOMIC_RELAXED); }

bool kio_async_de(int ti)
{
    for (unsigned i = g_ard.head; kio_async_pending() && i != __atomic_load_n(&g_ard.tail, __ATOMIC_RELAXED); i++) {
        if (g_ard.q[i % ARD_MAX].ti == ti) {
            return true;
        }
    }
    return false;
}

void kio_async_poll(Kernel *k)
{
    if (g_ard.on && g_ard.head != __atomic_load_n(&g_ard.rd, __ATOMIC_ACQUIRE)) {
        ard_complete(k);
    }
}

/* Nadie puede correr y hay lecturas en curso: esperar a la SD hasta max_ns
 * (de verdad). Devuelve cuánto se esperó. */
static uint64_t g_ard_ns; /* v0.20.49: lo que se esperó en total (para los tirones) */
uint64_t kio_async_waited(void) { return g_ard_ns; }

uint64_t kio_async_wait(Kernel *k, uint64_t max_ns)
{
    if (!kio_async_pending()) {
        return 0;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    am_lock(&g_ard.m);
    if (g_ard.head == g_ard.rd) {
#ifdef __SWITCH__
        condvarWaitTimeout(&g_ard.fin, &g_ard.m, max_ns);
#else
        struct timespec dl = t0;
        dl.tv_sec += (time_t)(max_ns / 1000000000u);
        dl.tv_nsec += (long)(max_ns % 1000000000u);
        if (dl.tv_nsec >= 1000000000L) {
            dl.tv_sec++, dl.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_ard.fin, &g_ard.m, &dl);
#endif
    }
    am_unlock(&g_ard.m);
    ard_complete(k);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint64_t ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)(t1.tv_nsec - t0.tv_nsec);
    g_ard_ns += ns;
    return ns;
}

uint64_t kio_async_count(void) { return g_ard.count; }

#ifdef XBOXNX_NO_GL
void kio_cierre_lento(unsigned us) { sfs_tarda_us = us; } /* pruebas */
#endif

/* ¿Hace falta la SD para [abs, abs + n) de la fuente? (algún bloque falta) */
static bool rc_missing(uint32_t file, uint64_t abs, uint32_t n)
{
    for (uint64_t b = abs / RC_BS; b * RC_BS < abs + n; b++) {
        RcBlock *x = rc_find(file, b);
        uint64_t hi = abs + n < (b + 1) * RC_BS ? abs + n - b * RC_BS : RC_BS;
        if (!x || x->len < hi) {
            return true;
        }
    }
    return false;
}

/* Encola la lectura; false si no se puede (se hace al momento). */
static bool ard_submit(Kernel *k, const uint32_t a[5], uint32_t slot, KFile *f, const XDisc *disc, bool wait,
                       uint64_t abs, uint32_t va, uint32_t n, uint64_t size)
{
    if (!ard_init() || n > (32u << 20)) {
        return false;
    }
    am_lock(&g_ard.m);
    bool full = g_ard.tail - g_ard.head >= ARD_MAX;
    am_unlock(&g_ard.m);
    if (full) {
        return false;
    }
    ARd *r = &g_ard.q[g_ard.tail % ARD_MAX];
    memset(r, 0, sizeof(*r));
    r->ti = k->cur;
    memcpy(r->a, a, sizeof(r->a));
    r->va = va;
    r->n = n;
    r->abs = abs;
    r->size = size;
    r->bs = abs / RC_BS * RC_BS;
    uint64_t re = (abs + n + RC_BS - 1) / RC_BS * RC_BS;
    r->re = re < size ? re : size;
    r->slot = slot;
    r->wgen = g_rc.wgen[slot];
    r->fd = disc ? -1 : fileno(f->fp);
    r->id = disc ? 0 : host_id(f->host);
    r->wait = wait ? f : NULL;
    r->disc = disc;
    g_ard.count++;
    am_lock(&g_ard.m);
    __atomic_store_n(&g_ard.tail, g_ard.tail + 1, __ATOMIC_RELEASE);
    ac_all(&g_ard.more);
    am_unlock(&g_ard.m);
    return true;
}

/* Que el hilo lector no tenga nada por leer (lo leído se entrega después). */
static void ard_settle(void)
{
    if (!g_ard.on) {
        return;
    }
    am_lock(&g_ard.m);
    while (g_ard.rd != g_ard.tail) {
        const struct timespec t = {0, 200000};
        am_unlock(&g_ard.m);
        xdisc_atiende(); /* v0.20.79: puede estar esperando a que vuelva la memoria USB */
        nanosleep(&t, NULL);
        am_lock(&g_ard.m);
    }
    am_unlock(&g_ard.m);
}

/* Otro juego (u otro ejecutable): lo que se leía para el de antes no se entrega. */
static void ard_discard(void)
{
    ard_settle();
    for (; g_ard.on && g_ard.head != g_ard.tail; g_ard.head++) {
        free(g_ard.q[g_ard.head % ARD_MAX].buf);
        g_ard.q[g_ard.head % ARD_MAX].buf = NULL;
    }
}

static void ard_exit(void)
{
    if (!g_ard.on) {
        return;
    }
    am_lock(&g_ard.m);
    g_ard.quit = true;
    ac_all(&g_ard.more);
    am_unlock(&g_ard.m);
#ifdef __SWITCH__
    threadWaitForExit(&g_ard_thr);
    threadClose(&g_ard_thr);
#else
    pthread_join(g_ard_thr, NULL);
#endif
    for (unsigned i = g_ard.head; i != g_ard.tail; i++) { /* lo que quedó */
        ARd *r = &g_ard.q[i % ARD_MAX];
        free(r->buf);
    }
    memset(&g_ard, 0, sizeof(g_ard));
}

void kio_cache_stats(uint64_t *ram, uint64_t *hit, uint64_t *miss)
{
    *ram = g_rc.bytes;
    *hit = g_rc.hit;
    *miss = g_rc.miss + g_rc.ahead; /* lo que se leyó de la SD */
}

/* Lee n bytes del archivo en off hacia la memoria del Xbox en va.
 * Etapa 5: directo a la RAM del Xbox, en una lectura por tramo de páginas
 * seguidas (antes: trozos de 64 KB por stdio y una copia más; en la Switch
 * NtReadFile tardaba 20-37 ms por lectura al cargar un nivel).
 * v0.18.69: por la caché de lecturas (rc_read), si se puede. */
static bool read_into_(Kernel *k, KFile *f, uint64_t off, uint32_t va, uint32_t n, uint64_t size)
{
    if (f->kind != F_DISC) {
        if (!f->fp) {
            return false;
        }
        fflush(f->fp); /* lo escrito y aún en el búfer de stdio, al archivo */
    }
    if (n && f->kind == F_DISC && k->disc) {
        if (g_rc.disc != k->disc) {
            rc_drop(0);
            g_rc.disc = k->disc;
            g_rc.disc_size = xdisc_image_size(k->disc);
        }
        uint64_t abs = xdisc_abs(k->disc, &f->disc);
        if (g_rc.disc_size && off + n <= f->disc.size && abs + off + n <= g_rc.disc_size) {
            return rc_read(k, 0, g_rc.disc_size, rc_src_disc, k->disc, abs + off, va, n);
        }
    } else if (n && f->kind == F_HOST && f->host[0] && size >= off + n) {
        uint32_t s = rc_slot(f->host, true);
        int fd = fileno(f->fp);
        if (s && fd >= 0) {
            return rc_read(k, s, size, rc_src_host, &fd, off, va, n);
        }
    }
    while (n) {
        uint8_t *h = vm_host(k->vm, va);
        if (!h) {
            return false;
        }
        uint32_t run = VM_PAGE - (va % VM_PAGE);
        if (run > n) {
            run = n;
        }
        while (run < n && run < (4u << 20) && vm_host(k->vm, va + run) == h + run) {
            run += n - run < VM_PAGE ? n - run : VM_PAGE;
        }
        bool ok = f->kind == F_DISC ? xdisc_read(k->disc, &f->disc, off, h, run)
                                    : fd_pread(fileno(f->fp), h, run, off);
        vm_wrote(k->vm, va, run);
        if (!ok) {
            return false;
        }
        off += run;
        va += run;
        n -= run;
    }
    return true;
}

/* v0.20.53: el principio y el final de una partida, al empezar a leerla: hay
 * juegos que calculan la firma antes de leer la que está escrita. */
static void firma_mira(KFile *f, uint64_t size)
{
    const uint32_t P = (uint32_t)sizeof(g_buf);
    if (f->firma || f->kind != F_HOST || f->partition != 1 || !f->fp || !kernel_firma_on()) {
        return;
    }
    f->firma = true;
    aio_drain_id(host_id(f->host));
    fflush(f->fp);
    uint32_t a = size < P ? (uint32_t)size : P, z = size - a < P ? (uint32_t)(size - a) : P;
    if (a && fd_pread(fileno(f->fp), g_buf, a, 0)) {
        kernel_firma_leyo(g_buf, a);
    }
    if (z && fd_pread(fileno(f->fp), g_buf, z, size - z)) {
        kernel_firma_leyo(g_buf, z);
    }
}

/* v0.20.53: lo que se lee de una partida, para reconocer su firma (ksys.c) */
static bool read_into(Kernel *k, KFile *f, uint64_t off, uint32_t va, uint32_t n, uint64_t size)
{
    firma_mira(f, size);
    bool ok = read_into_(k, f, off, va, n, size);
    if (ok && f->kind == F_HOST && f->partition == 1 && kernel_firma_on()) {
        const uint32_t P = (uint32_t)sizeof(g_buf);
        uint32_t a = n < P ? n : P; /* el principio y el final */
        if (vm_read(k->vm, va, g_buf, a)) {
            kernel_firma_leyo(g_buf, a);
        }
        a = n - a < P ? n - a : P;
        if (a && vm_read(k->vm, va + n - a, g_buf, a)) {
            kernel_firma_leyo(g_buf, a);
        }
    }
    return ok;
}

/* NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
static uint64_t NtReadFile(KCall *c)
{
    {
        KFile *f0 = file_of(c->k, c->a[0]);
        if (!f0 || (f0->kind != F_DISC && !(f0->kind == F_HOST && f0->host[0]))) {
            aio_drain(); /* leer lo que se escribió en segundo plano */
        }
        while (f0 && f0->reading) { /* otro hilo espera una lectura del mismo handle: primero esa */
            kio_async_wait(c->k, 5000000u);
        }
    }
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    set_last_io(k, 'L', f->path);
    uint32_t len = c->a[6];
    bool named;
    uint64_t off = io_offset(k, f, c->a[7], &named);
    int raw = f->kind == F_VOLUME && f->partition == 0 ? 0 : partition_root(f);
    if (raw == 0 || raw >= 3) {
        for (uint32_t done = 0; done < len;) {
            uint32_t chunk = len - done < sizeof(g_buf) ? len - done : (uint32_t)sizeof(g_buf);
            raw_io(k, raw, off + done, g_buf, chunk, false);
            vm_write(k->vm, c->a[5] + done, g_buf, chunk);
            done += chunk;
        }
        io_moved(f, named, off + len);
        return io_finish(c, f, ST_SUCCESS, len, true);
    }
    if (f->is_dir || f->kind == F_VOLUME) {
        io_status(k, c->a[4], ST_INVALID_DEVICE_REQUEST, 0);
        return ST_INVALID_DEVICE_REQUEST;
    }
    uint64_t size = file_size(f);
    firma_mira(f, size);
    bool async = f->async && !(f->kind == F_DISC && ((off | len) & (DISC_SECTOR - 1)));
    uint32_t st = ST_SUCCESS, n = 0;
    if (!len) {
        /* 0 bytes: éxito, también pasado el final (Halo pide lo que queda) */
    } else if (off >= size) {
        st = ST_END_OF_FILE;
    } else {
        n = (uint32_t)(size - off < len ? size - off : len);
        /* v0.18.71: si hace falta la SD y el juego espera un aviso, en segundo plano.
         * v0.20.10: y si la E/S es síncrona, espera solo el hilo del juego que la
         * pidió, como en un Xbox. Halo 2 carga texturas, mallas y sonidos con un
         * hilo aparte mientras se juega: antes se paraba todo en cada lectura. */
        bool wait = !f->async && !c->a[1] && !c->a[2] && kps_can_block(k) &&
                    !(f->kind == F_DISC && ((off | len) & (DISC_SECTOR - 1)));
        if (wait || (async && f->kind == F_DISC)) {
            uint32_t slot = 0, s_va = c->a[5];
            uint64_t abs = 0, fsz = 0;
            bool can = false;
            if (f->kind == F_DISC && k->disc) {
                if (g_rc.disc != k->disc) {
                    rc_drop(0);
                    g_rc.disc = k->disc;
                    g_rc.disc_size = xdisc_image_size(k->disc);
                }
                abs = xdisc_abs(k->disc, &f->disc) + off;
                fsz = g_rc.disc_size;
                can = fsz && off + n <= f->disc.size && abs + n <= fsz;
            } else if (wait && f->kind == F_HOST && f->fp && f->host[0]) {
                slot = rc_slot(f->host, true);
                abs = off;
                fsz = size;
                can = slot != 0;
            }
            if (can && rc_missing(slot, abs, n) &&
                ard_submit(k, c->a, slot, f, f->kind == F_DISC ? k->disc : NULL, wait, abs, s_va, n, fsz)) {
                k->reads++;
                k->bytes_read += n;
                io_moved(f, named, off + n);
                io_status(k, c->a[4], ST_PENDING, 0);
                /* v0.18.73: como NtReadFile del Xbox, el evento (o el del
                 * archivo) queda sin señalar hasta que termine. Si venía
                 * señalado de la lectura anterior, la espera del juego volvía
                 * al momento y leía el búfer todavía vacío (punteros rotos:
                 * "acceso a memoria sin mapear" en la v0.18.71 y la .72). */
                uint32_t evo = 0;
                if (c->a[1]) {
                    evo = kob_lookup(k, c->a[1], NULL);
                } else {
                    ObType t;
                    uint32_t fo = kob_lookup(k, c->a[0], &t);
                    evo = fo && t == OB_FILE ? fo + K_FO_EVENT : 0;
                }
                if (evo) {
                    vm_wr32(k->vm, evo + 4, 0);
                }
                if (wait) {
                    f->reading++;
                    k->reads_wait++;
                    return kps_wait_one(c, evo, "NtReadFile (SD)");
                }
                return ST_PENDING;
            }
        }
        if (f->kind == F_HOST) {
            aio_drain_id(host_id(f->host)); /* lo que falta escribir de este archivo */
        }
        if (!read_into(k, f, off, c->a[5], n, size)) {
            st = ST_DEVICE_DATA_ERROR;
            n = 0;
        }
    }
    k->reads++;
    k->bytes_read += n;
    io_moved(f, named, off + n);
    return io_finish(c, f, st, n, async);
}

/* NtReadFileScatter(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 *   SegmentArray, Length, ByteOffset): una dirección de página por cada página */
static uint64_t NtReadFileScatter(KCall *c)
{
    {
        KFile *f0 = file_of(c->k, c->a[0]);
        if (f0 && f0->kind == F_HOST && f0->host[0]) {
            aio_drain_id(host_id(f0->host)); /* lo que falta escribir de este archivo */
        } else if (!f0 || f0->kind != F_DISC) {
            aio_drain(); /* leer lo que se escribió en segundo plano */
        }
    }
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    set_last_io(k, 'L', f->path);
    if (f->is_dir || f->kind == F_VOLUME) {
        return ST_INVALID_DEVICE_REQUEST;
    }
    bool named;
    uint64_t off = io_offset(k, f, c->a[7], &named), size = file_size(f);
    uint32_t len = c->a[6], st = ST_SUCCESS, n = 0;
    if (len && off >= size) {
        st = ST_END_OF_FILE;
    } else {
        n = (uint32_t)(size - off < len ? size - off : len);
        for (uint32_t done = 0, i = 0; done < n; i++) {
            uint32_t page = vm_rd32(k->vm, c->a[5] + 4 * i) & ~(VM_PAGE - 1);
            uint32_t chunk = n - done < VM_PAGE ? n - done : VM_PAGE;
            if (!read_into(k, f, off + done, page, chunk, size)) {
                st = ST_DEVICE_DATA_ERROR;
                n = done;
                break;
            }
            done += chunk;
        }
    }
    k->reads++;
    k->bytes_read += n;
    io_moved(f, named, off + n);
    return io_finish(c, f, st, n, true);
}

/* NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
static uint64_t NtWriteFile(KCall *c)
{
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    set_last_io(k, 'E', f->path);
    uint32_t len = c->a[6];
    bool named;
    uint64_t off = io_offset(k, f, c->a[7], &named);
    if (f->kind == F_VOLUME) {
        rc_drop_host();
        if (f->partition == 0) {
            for (uint32_t done = 0; done < len;) {
                uint32_t chunk = len - done < sizeof(g_buf) ? len - done : (uint32_t)sizeof(g_buf);
                vm_read(k->vm, c->a[5] + done, g_buf, chunk);
                raw_io(k, 0, off + done, g_buf, chunk, true);
                done += chunk;
            }
            io_moved(f, named, off + len);
        }
        return io_finish(c, f, ST_SUCCESS, len, true);
    }
    int raw = partition_root(f);
    if (raw >= 3) {
        rc_drop_host();
        /* una partición de caché formateada en crudo (XMountUtilityDrive):
         * escribir el superbloque FATX la vacía */
        uint32_t first = len < sizeof(g_buf) ? len : (uint32_t)sizeof(g_buf);
        vm_read(k->vm, c->a[5], g_buf, first);
        raw_io(k, raw, off, g_buf, first, true);
        if (off == 0 && len >= 12 && !memcmp(g_buf, "FATX", 4)) {
            g_cluster_sectors[raw] = get32(g_buf + 8);
            remove_tree(f->host, false);
            ocupa_olvidar(raw);
            g_cache_vacia = true;
        }
        io_moved(f, named, off + len);
        return io_finish(c, f, ST_SUCCESS, len, true);
    }
    if (f->kind != F_HOST || f->is_dir || !f->can_write || !f->fp) {
        io_status(k, c->a[4], ST_ACCESS_DENIED, 0);
        return ST_ACCESS_DENIED;
    }
    if (c->a[7]) {
        uint64_t o = (uint64_t)vm_rd32(k->vm, c->a[7]) | ((uint64_t)vm_rd32(k->vm, c->a[7] + 4) << 32);
        if (o == 0xFFFFFFFFFFFFFFFFull) { /* FILE_WRITE_TO_END_OF_FILE */
            off = file_size(f);
        }
    }
    uint32_t st = ST_SUCCESS, done = 0;
    uint8_t *copy = len ? malloc(len) : NULL;
    if (copy && vm_read(k->vm, c->a[5], copy, len)) {
        rc_wrote(f->host, off, copy, len); /* la caché de lecturas ya ve lo escrito */
        if (aio_write(f->fp, host_id(f->host), off, copy, len)) { /* la escribe el hilo; el juego sigue */
            f->wrote = true;
            size_set(f->fp, off + len, true);
            k->writes++;
            io_moved(f, named, off + len);
            return io_finish(c, f, ST_SUCCESS, len, false);
        }
    }
    free(copy);
    aio_drain();
    ard_settle();
    f->size_ok = false;
    for (int i = 0; i < MAX_FILES; i++) {
        g_files[i].size_ok &= g_files[i].fp != f->fp;
    }
    rc_drop_path(f->host);
    if (fseeko(f->fp, (off_t)off, SEEK_SET) != 0) {
        st = ST_DISK_FULL;
    }
    while (st == ST_SUCCESS && done < len) {
        uint32_t chunk = len - done < sizeof(g_buf) ? len - done : (uint32_t)sizeof(g_buf);
        if (!vm_read(k->vm, c->a[5] + done, g_buf, chunk) || fwrite(g_buf, 1, chunk, f->fp) != chunk) {
            st = ST_DISK_FULL;
            break;
        }
        done += chunk;
    }
    fflush(f->fp);
    f->wrote |= done > 0;
    k->writes++;
    io_moved(f, named, off + done);
    return io_finish(c, f, st, done, false);
}

/* ------------------------------------------------------------- información */

static uint64_t host_time(time_t t) { return (uint64_t)(t + 11644473600ll) * 10000000ull; }

static void file_facts(const KFile *f, uint64_t t[4], uint64_t *size, uint32_t *attrs)
{
    struct stat st;
    if (f->kind == F_HOST && stat(f->host, &st) == 0) {
        t[0] = host_time(st.st_ctime);
        t[1] = host_time(st.st_atime);
        t[2] = t[3] = host_time(st.st_mtime);
        *size = S_ISDIR(st.st_mode) ? 0 : (f->fp ? file_size(f) : (uint64_t)st.st_size);
        *attrs = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        return;
    }
    if (f->kind == F_HOST && !f->is_dir && f->fp) { /* abierto para escribir (Switch): sin stat */
        t[0] = t[1] = t[2] = t[3] = host_time(time(NULL));
        *size = file_size(f);
        *attrs = FILE_ATTRIBUTE_NORMAL;
        return;
    }
    t[0] = t[1] = t[2] = t[3] = DISC_TIME;
    *size = f->is_dir ? 0 : file_size(f);
    *attrs = (f->is_dir ? FILE_ATTRIBUTE_DIRECTORY : 0) | (f->kind == F_HOST ? 0 : FILE_ATTRIBUTE_READONLY);
    if (!*attrs) {
        *attrs = FILE_ATTRIBUTE_NORMAL;
    }
}

/* FILE_NETWORK_OPEN_INFORMATION: 4 tiempos, AllocationSize, EndOfFile, FileAttributes */
static void network_open_info(const KFile *f, uint8_t *o)
{
    uint64_t t[4], size;
    uint32_t attrs;
    file_facts(f, t, &size, &attrs);
    memset(o, 0, 0x38);
    for (int i = 0; i < 4; i++) {
        put64(o + 8 * i, t[i]);
    }
    put64(o + 0x20, align4k(size));
    put64(o + 0x28, size);
    put32(o + 0x30, attrs);
}

/* NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass) */
static uint64_t NtQueryInformationFile(KCall *c)
{
    KFile *f = file_of(c->k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    uint8_t o[0x38];
    uint64_t t[4], size;
    uint32_t attrs, len;
    file_facts(f, t, &size, &attrs);
    switch (c->a[4]) {
    case 4: /* FileBasicInformation */
        len = 0x28;
        memset(o, 0, len);
        for (int i = 0; i < 4; i++) {
            put64(o + 8 * i, t[i]);
        }
        put32(o + 0x20, attrs);
        break;
    case 5: /* FileStandardInformation */
        len = 0x18;
        memset(o, 0, len);
        put64(o, align4k(size));
        put64(o + 8, size);
        put32(o + 0x10, 1);
        o[0x15] = f->is_dir;
        break;
    case 6: /* FileInternalInformation */
        len = 8;
        put64(o, f->kind == F_DISC ? f->disc.sector : (uint64_t)(f - g_files) + 1);
        break;
    case 14: /* FilePositionInformation */
        len = 8;
        put64(o, f->pos);
        break;
    case 17: /* FileAlignmentInformation */
        len = 4;
        put32(o, 0);
        break;
    case 34: /* FileNetworkOpenInformation */
        len = 0x38;
        network_open_info(f, o);
        break;
    default:
        io_status(c->k, c->a[1], ST_INVALID_INFO_CLASS, 0);
        return ST_INVALID_INFO_CLASS;
    }
    if (c->a[3] < len) {
        return ST_BUFFER_TOO_SMALL;
    }
    vm_write(c->vm, c->a[2], o, len);
    io_status(c->k, c->a[1], ST_SUCCESS, len);
    return ST_SUCCESS;
}

/* NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass) */
static uint64_t NtSetInformationFile(KCall *c)
{
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    uint8_t in[16] = {0};
    vm_read(k->vm, c->a[2], in, c->a[3] < 16 ? c->a[3] : 16);
    uint64_t v;
    memcpy(&v, in, 8);
    uint32_t st = ST_SUCCESS;
    switch (c->a[4]) {
    case 14: /* FilePositionInformation */
        f->pos = v;
        break;
    case 19: /* FileAllocationInformation */
    case 4:  /* FileBasicInformation (tiempos: no se guardan) */
        break;
    case 20: /* FileEndOfFileInformation */
        if (f->kind == F_HOST && f->fp && f->can_write && f->size_ok && f->size == v) {
            f->wrote = true; /* v0.20.66: ya mide eso (con lo que falta escribir): nada que esperar */
            break;
        }
        if (f->kind == F_HOST && f->fp) { /* v0.20.9: después de lo que falta escribir, y sin bloques viejos */
            aio_drain_id(host_id(f->host));
            ard_settle();
            fflush(f->fp);
            rc_drop_path(f->host);
        }
        if (f->kind != F_HOST || !f->fp || !f->can_write || ftruncate(fileno(f->fp), (off_t)v) != 0) {
            st = ST_ACCESS_DENIED;
        } else {
            f->wrote = true;
            size_set(f->fp, v, false);
        }
        break;
    case 13: /* FileDispositionInformation: borrar al cerrar */
        if (f->kind != F_HOST) {
            st = ST_ACCESS_DENIED;
        } else {
            f->del = in[0] != 0;
            if (f->del && f->is_dir) {
                DIR *d = opendir(f->host);
                struct dirent *de;
                bool empty = true;
                while (d && (de = readdir(d))) {
                    empty &= !strcmp(de->d_name, ".") || !strcmp(de->d_name, "..");
                }
                if (d) {
                    closedir(d);
                }
                if (!empty) {
                    f->del = false;
                    st = ST_DIRECTORY_NOT_EMPTY;
                }
            }
        }
        break;
    case 10: { /* FileRenameInformation: ReplaceIfExists, RootDirectory, FileName */
        char name[300], path[300], host[320];
        ansi(k, c->a[2] + 8, name, sizeof(name));
        const char *rel;
        int dev, exists = -1;
        if (f->kind != F_HOST || !resolve_name(k, get32(in + 4), name, sizeof(name)) ||
            !canon(name, path, sizeof(path)) || (dev = device_of(path, &rel)) < 1 ||
            (exists = host_path(k, dev, rel, host, sizeof(host))) < 0) {
            st = exists < 0 && f->kind == F_HOST ? ST_OBJECT_PATH_NOT_FOUND : ST_ACCESS_DENIED;
        } else if (exists && !in[0]) {
            st = ST_OBJECT_NAME_COLLISION;
        } else {
            st = rename_open(f, dev, host, path, exists);
        }
        break;
    }
    default:
        st = ST_INVALID_INFO_CLASS;
        break;
    }
    io_status(k, c->a[1], st, 0);
    return st;
}

static uint32_t cluster_sectors(Kernel *k, int part)
{
    if (!g_cluster_sectors[part] && part >= 3) {
        uint8_t sb[12];
        raw_io(k, part, 0, sb, sizeof(sb), false);
        if (!memcmp(sb, "FATX", 4)) {
            g_cluster_sectors[part] = get32(sb + 8);
        }
    }
    return g_cluster_sectors[part] ? g_cluster_sectors[part] : 32;
}

static uint64_t dir_used(const char *dir, uint64_t cluster, unsigned depth)
{
    uint64_t used = 0;
    DIR *d = depth < 16 ? opendir(dir) : NULL;
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        char p[600];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (stat(p, &st) != 0) {
            continue;
        }
        used += S_ISDIR(st.st_mode) ? dir_used(p, cluster, depth + 1)
                                    : ((uint64_t)st.st_size + cluster - 1) / cluster * cluster;
    }
    if (d) {
        closedir(d);
    }
    return used;
}

/* Recorrer la partición. En la Switch, stat() de un archivo abierto para escribir
 * falla: esos se suman aparte, con el tamaño que ya se sabe. */
static uint64_t ocupa_recorrer(const Kernel *k, int part, uint64_t cluster)
{
    char dir[260];
    struct stat st;
    snprintf(dir, sizeof(dir), "%s/Partition%d", k->hdd_root, part);
    uint64_t used = dir_used(dir, cluster, 0);
    if (part == 1 && k->hdd_partidas[0]) { /* v0.20.53: las partidas están en el de siempre */
        snprintf(dir, sizeof(dir), "%s/Partition1", k->hdd_partidas);
        used += dir_used(dir, cluster, 0);
    }
    for (int i = 0; i < MAX_FILES; i++) {
        const KFile *f = &g_files[i];
        if (f->used && f->kind == F_HOST && f->fp && f->partition == part && !f->is_dir &&
            host_opened(f->host) == f && stat(f->host, &st) != 0) {
            used += (file_size(f) + cluster - 1) / cluster * cluster;
        }
    }
    return used;
}

/* Pruebas: lo que se lleva contado de una partición menos lo que hay de verdad (0: bien, o nadie preguntó todavía). */
int64_t kio_ocupa_error(Kernel *k, int part)
{
    aio_drain();
    uint64_t real = ocupa_recorrer(k, part, (uint64_t)cluster_sectors(k, part) * 512u);
    return g_ocupa[part].ok ? (int64_t)(g_ocupa[part].usado - real) : 0;
}

static uint32_t volume_info(Kernel *k, const KFile *f, uint32_t cls, uint32_t buf, uint32_t cap, uint32_t *len_out)
{
    bool disc = f->partition < 0;
    uint8_t o[0x20];
    uint32_t len;
    memset(o, 0, sizeof(o));
    switch (cls) {
    case 1: /* FileFsVolumeInformation: CreationTime, SerialNumber, LabelLength, SupportsObjects */
        len = 0x12;
        put64(o, DISC_TIME);
        put32(o + 8, disc ? 0x12345678u : 0x5678ABCDu);
        break;
    case 3:   /* FileFsSizeInformation */
    case 7: { /* FileFsFullSizeInformation */
        uint64_t total, avail;
        uint32_t spu, bps;
        if (disc) {
            total = 7ull * 1024 * 1024 * 1024 / 2048;
            avail = 0;
            spu = 1;
            bps = 2048;
        } else {
            int part = f->partition >= 1 && f->partition < PARTES ? f->partition : 1;
            spu = cluster_sectors(k, part);
            bps = 512;
            uint64_t cluster = (uint64_t)spu * 512u, size = k_parts[part][1];
            if (!g_ocupa[part].ok) {
                g_ocupa[part].usado = ocupa_recorrer(k, part, cluster);
                g_ocupa[part].ok = true;
            }
            uint64_t used = g_ocupa[part].usado;
            total = size / cluster;
            avail = (used < size ? size - used : 0) / cluster;
        }
        if (cls == 3) {
            len = 0x18;
            put64(o, total);
            put64(o + 8, avail);
            put32(o + 0x10, spu);
            put32(o + 0x14, bps);
        } else {
            len = 0x20;
            put64(o, total);
            put64(o + 8, avail);
            put64(o + 0x10, avail);
            put32(o + 0x18, spu);
            put32(o + 0x1C, bps);
        }
        break;
    }
    case 4: /* FileFsDeviceInformation: DeviceType, Characteristics */
        len = 8;
        put32(o, disc ? 0x02u : 0x07u);
        put32(o + 4, disc ? 0x01u : 0u);
        break;
    case 5: /* FileFsAttributeInformation: Attributes, MaxComponentNameLength, NameLength, Name */
        len = 16;
        put32(o + 4, 42);
        put32(o + 8, 4);
        memcpy(o + 12, disc ? "GDFX" : "FATX", 4);
        break;
    default:
        *len_out = 0;
        return ST_INVALID_INFO_CLASS;
    }
    if (cap < len) {
        len = cap; /* lo que cabe; el resto se pierde (como el nombre de la etiqueta) */
    }
    vm_write(k->vm, buf, o, len);
    *len_out = len;
    return ST_SUCCESS;
}

/* NtQueryVolumeInformationFile(FileHandle, IoStatusBlock, FsInformation, Length, FsInformationClass) */
static uint64_t NtQueryVolumeInformationFile(KCall *c)
{
    KFile *f = file_of(c->k, c->a[0]);
    if (!f) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    uint32_t len;
    uint32_t st = volume_info(c->k, f, c->a[4], c->a[2], c->a[3], &len);
    io_status(c->k, c->a[1], st, len);
    return st;
}

/* IoQueryVolumeInformation(FileObject, FsInformationClass, Length, FsInformation, ReturnedLength) */
static uint64_t IoQueryVolumeInformation(KCall *c)
{
    if (!c->a[0] || (vm_rd32(c->vm, c->a[0]) & 0xFFFF) != 5) {
        return ST_INVALID_HANDLE;
    }
    uint32_t i = vm_rd32(c->vm, c->a[0] + FO_INDEX);
    if (i >= MAX_FILES || !g_files[i].used) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", g_files[i].path);
    uint32_t len;
    uint32_t st = volume_info(c->k, &g_files[i], c->a[1], c->a[3], c->a[2], &len);
    if (c->a[4]) {
        vm_wr32(c->vm, c->a[4], len);
    }
    return st;
}

/* ------------------------------------------------------------- carpetas */

typedef struct ListCtx {
    DirEntry *out;
    unsigned n, cap;
} ListCtx;

static void list_add(void *ctx, const char *name, uint32_t size, bool is_dir)
{
    ListCtx *l = ctx;
    if (l->n < l->cap && strlen(name) < sizeof(l->out->name)) {
        DirEntry *e = &l->out[l->n++];
        snprintf(e->name, sizeof(e->name), "%s", name);
        e->size = size;
        e->dir = is_dir;
    }
}

static unsigned list_dir(Kernel *k, const KFile *f, DirEntry *out, unsigned cap)
{
    ListCtx l = {out, 0, cap};
    if (f->kind != F_HOST) {
        if (k->disc && f->disc.size) {
            xdisc_list(k->disc, &f->disc, list_add, &l);
        }
        return l.n;
    }
    DIR *d = opendir(f->host);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        char p[600];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", f->host, de->d_name);
        bool dir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
        list_add(&l, de->d_name, dir ? 0 : (uint32_t)st.st_size, dir);
    }
    if (d) {
        closedir(d);
    }
    return l.n;
}

/* NtQueryDirectoryFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, FileInformation,
 *   Length, FileInformationClass, FileMask, RestartScan): una entrada por llamada.
 * FILE_DIRECTORY_INFORMATION: NextEntryOffset, FileIndex, 4 tiempos, EndOfFile,
 * AllocationSize, FileAttributes 0x38, FileNameLength 0x3C, FileName 0x40. */
static uint64_t NtQueryDirectoryFile(KCall *c)
{
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    if (!f || !f->is_dir) {
        return f ? ST_INVALID_DEVICE_REQUEST : ST_INVALID_HANDLE;
    }
    if (c->a[7] != 1) {
        return ST_INVALID_INFO_CLASS;
    }
    char mask[64] = "*";
    if (c->a[8]) {
        ansi(k, c->a[8], mask, sizeof(mask));
        if (!mask[0]) {
            snprintf(mask, sizeof(mask), "*");
        }
    } else if (f->listing) {
        snprintf(mask, sizeof(mask), "%s", f->mask);
    }
    char nt[128];
    snprintf(nt, sizeof(nt), "%s\\%s", f->path, mask);
    note(c, "%s", nt);
    if ((c->a[9] & 0xFF) || strcmp(mask, f->mask) != 0 || !f->listing) {
        static DirEntry scratch[1024];
        f->dir_next = 0;
        snprintf(f->mask, sizeof(f->mask), "%s", mask);
        unsigned n = list_dir(k, f, scratch, 1024);
        free(f->listing);
        f->listing = malloc((n ? n : 1) * sizeof(DirEntry));
        f->nlisting = f->listing ? n : 0;
        if (f->listing && n) {
            memcpy(f->listing, scratch, n * sizeof(DirEntry));
        }
    }
    unsigned i = f->dir_next;
    while (i < f->nlisting && !wildcard(f->mask, f->listing[i].name)) {
        i++;
    }
    if (i >= f->nlisting) {
        uint32_t st = f->dir_next == 0 ? ST_NO_SUCH_FILE : ST_NO_MORE_FILES;
        io_status(k, c->a[4], st, 0);
        complete(c);
        return st;
    }
    f->dir_next = i + 1;
    const DirEntry *e = &f->listing[i];
    uint32_t nlen = (uint32_t)strlen(e->name);
    if (c->a[6] < 0x40 + nlen) {
        return ST_BUFFER_TOO_SMALL;
    }
    uint8_t o[0x40 + 64];
    memset(o, 0, 0x40);
    put32(o + 4, i);
    for (int t = 0; t < 4; t++) {
        put64(o + 8 + 8 * t, DISC_TIME);
    }
    put64(o + 0x28, e->size);
    put64(o + 0x30, align4k(e->size));
    put32(o + 0x38, e->dir ? FILE_ATTRIBUTE_DIRECTORY : (f->kind == F_HOST ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY));
    put32(o + 0x3C, nlen);
    memcpy(o + 0x40, e->name, nlen);
    vm_write(k->vm, c->a[5], o, 0x40 + nlen);
    io_status(k, c->a[4], ST_SUCCESS, 0x40 + nlen);
    complete(c);
    return ST_SUCCESS;
}

/* ------------------------------------------------------------- por ruta */

/* NtQueryFullAttributesFile(ObjectAttributes, FileInformation) */
static uint64_t NtQueryFullAttributesFile(KCall *c)
{
    uint32_t h = 0, info = 0;
    uint32_t st = do_open(c, 0, c->a[0], FILE_OPEN, 0, &h, &info);
    if (st != ST_SUCCESS) {
        return st;
    }
    uint8_t o[0x38];
    network_open_info(file_of(c->k, h), o);
    vm_write(c->vm, c->a[1], o, sizeof(o));
    kob_close(c->k, h);
    return ST_SUCCESS;
}

/* NtDeleteFile(ObjectAttributes) */
static uint64_t NtDeleteFile(KCall *c)
{
    Kernel *k = c->k;
    char name[300], path[300], host[320];
    ansi(k, vm_rd32(k->vm, c->a[0] + 4), name, sizeof(name));
    note(c, "%s", name);
    if (!resolve_name(k, vm_rd32(k->vm, c->a[0]), name, sizeof(name))) {
        return ST_INVALID_HANDLE;
    }
    const char *rel;
    int dev;
    if (!canon(name, path, sizeof(path)) || (dev = device_of(path, &rel)) < 1) {
        return ST_ACCESS_DENIED;
    }
    note(c, "%s", path);
    if (host_path(k, dev, rel, host, sizeof(host)) != 1) {
        return ST_OBJECT_NAME_NOT_FOUND;
    }
    struct stat st;
    bool dir = stat(host, &st) == 0 && S_ISDIR(st.st_mode);
    for (int i = 0; !dir && i < MAX_FILES; i++) {
        if (g_files[i].used && !strcmp(g_files[i].host, host)) {
            g_files[i].del = true; /* se va con el último handle */
            return ST_SUCCESS;
        }
    }
    if (!dir) { /* no está abierto: su tamaño es el de stat */
        ocupa_cambio(dev, (uint64_t)st.st_size, 0);
    }
    if ((dir ? rmdir(host) : remove(host)) != 0) {
        dc_todo();
        return ST_ACCESS_DENIED;
    }
    dc_menos(host);
    return ST_SUCCESS;
}

/* NtFlushBuffersFile(FileHandle, IoStatusBlock) */
static uint64_t NtFlushBuffersFile(KCall *c)
{
    KFile *f = file_of(c->k, c->a[0]);
    if (f && f->fp) {
        fflush(f->fp);
    }
    io_status(c->k, c->a[1], ST_SUCCESS, 0);
    return ST_SUCCESS;
}

/* ------------------------------------------------------------- control */

#define IOCTL_DISK_GET_DRIVE_GEOMETRY  0x00070000u
#define IOCTL_DISK_GET_PARTITION_INFO  0x00074004u
#define IOCTL_SCSI_PASS_THROUGH_DIRECT 0x0004D014u
#define FSCTL_LOCK_VOLUME     0x00090018u
#define FSCTL_UNLOCK_VOLUME   0x0009001Cu
#define FSCTL_DISMOUNT_VOLUME 0x00090020u

static uint32_t disk_ioctl(Kernel *k, const KFile *f, uint32_t code, uint32_t out, uint32_t out_len, uint32_t *status)
{
    int part = f->partition;
    uint8_t o[32];
    memset(o, 0, sizeof(o));
    if (part < 0 || part >= PARTES) {
        *status = ST_INVALID_DEVICE_REQUEST;
        return 0;
    }
    switch (code) {
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
        if (out_len < 24) {
            break;
        }
        put64(o, HDD_BYTES / 512);
        put32(o + 8, 12); /* FixedMedia */
        put32(o + 12, 1);
        put32(o + 16, 1);
        put32(o + 20, 512);
        vm_write(k->vm, out, o, 24);
        return 24;
    case IOCTL_DISK_GET_PARTITION_INFO:
        if (out_len < 32) {
            break;
        }
        put64(o, k_parts[part][0]);
        put64(o + 8, part ? k_parts[part][1] : HDD_BYTES);
        put32(o + 16, (uint32_t)(k_parts[part][0] / 512));
        put32(o + 20, (uint32_t)part);
        o[26] = 1;
        vm_write(k->vm, out, o, 32);
        return 32;
    default:
        *status = ST_INVALID_DEVICE_REQUEST;
        return 0;
    }
    *status = ST_BUFFER_TOO_SMALL;
    return 0;
}

/* SCSI al lector: XAPI pide la página de seguridad del Xbox (MODE SENSE 0x3E)
 * y vuelve al menú si el disco no sale autenticado. */
static void scsi_pass_through(Kernel *k, uint32_t sptd, uint32_t len)
{
    if (!sptd || len < 0x2C) {
        return;
    }
    uint8_t cdb[16];
    vm_read(k->vm, sptd + 0x1C, cdb, sizeof(cdb));
    uint32_t n = vm_rd32(k->vm, sptd + 0x0C), buf = vm_rd32(k->vm, sptd + 0x14);
    *vm_host(k->vm, sptd + 2) = 0;
    if (!buf || !n) {
        return;
    }
    for (uint32_t i = 0; i < n; i += 4) {
        vm_wr32(k->vm, buf + i, 0);
    }
    if (cdb[0] == 0x5A && (cdb[2] & 0x3F) == 0x3E && n >= 13) {
        uint8_t d[13] = {0};
        d[1] = (uint8_t)(n < 28 ? n - 2 : 26);
        d[8] = 0x3E;
        d[9] = 0x12;
        d[10] = 1; /* CDFValid */
        d[11] = 1; /* la partición del Xbox */
        d[12] = 1; /* autenticado */
        vm_write(k->vm, buf, d, sizeof(d));
    }
}

/* NtFsControlFile / NtDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext,
 *   IoStatusBlock, ControlCode, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength) */
static uint64_t NtControlFile(KCall *c)
{
    Kernel *k = c->k;
    KFile *f = file_of(k, c->a[0]);
    char b[64];
    snprintf(b, sizeof(b), "%08X %s", (unsigned)c->a[5], f ? f->path : "?");
    note(c, "%s", b);
    uint32_t status = ST_SUCCESS, info = 0;
    if (f && f->partition >= 0 && (c->a[5] >> 16) == 7) { /* FILE_DEVICE_DISK */
        info = disk_ioctl(k, f, c->a[5], c->a[8], c->a[8] ? c->a[9] : 0, &status);
    } else if (c->a[5] == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        scsi_pass_through(k, c->a[6], c->a[7]);
    } else if (c->a[5] != FSCTL_LOCK_VOLUME && c->a[5] != FSCTL_UNLOCK_VOLUME && c->a[5] != FSCTL_DISMOUNT_VOLUME) {
        status = ST_INVALID_DEVICE_REQUEST;
    }
    io_status(k, c->a[4], status, info);
    complete(c);
    return status;
}

/* IoSynchronousDeviceIoControlRequest(IoControlCode, DeviceObject, InputBuffer, InputBufferLength,
 *   OutputBuffer, OutputBufferLength, ReturnedOutputBufferLength, InternalDeviceIoControl) */
static uint64_t IoSynchronousDeviceIoControlRequest(KCall *c)
{
    for (uint32_t i = 0; c->a[4] && i < c->a[5]; i++) {
        *vm_host(c->vm, c->a[4] + i) = 0;
    }
    if (c->a[6]) {
        vm_wr32(c->vm, c->a[6], 0);
    }
    return ST_SUCCESS;
}

/* ------------------------------------------------------------- enlaces */

/* IoCreateSymbolicLink(SymbolicLinkName, DeviceName) */
static uint64_t IoCreateSymbolicLink(KCall *c)
{
    char name[48], target[200], ct[200], b[64];
    ansi(c->k, c->a[0], name, sizeof(name));
    ansi(c->k, c->a[1], target, sizeof(target));
    snprintf(b, sizeof(b), "%s -> %s", name, target);
    note(c, "%s", b);
    if (!canon(target, ct, sizeof(ct))) {
        return ST_OBJECT_PATH_NOT_FOUND;
    }
    return link_set(name, ct) ? ST_SUCCESS : ST_INSUFFICIENT_RESOURCES;
}

/* IoDeleteSymbolicLink(SymbolicLinkName) */
static uint64_t IoDeleteSymbolicLink(KCall *c)
{
    char name[48];
    ansi(c->k, c->a[0], name, sizeof(name));
    note(c, "%s", name);
    int i = link_find(name);
    if (i < 0) {
        return ST_OBJECT_NAME_NOT_FOUND;
    }
    g_links[i].name[0] = 0;
    return ST_SUCCESS;
}

/* NtOpenSymbolicLinkObject(LinkHandle, ObjectAttributes) */
static uint64_t NtOpenSymbolicLinkObject(KCall *c)
{
    char name[48];
    ansi(c->k, vm_rd32(c->vm, c->a[1] + 4), name, sizeof(name));
    note(c, "%s", name);
    int i = link_find(name);
    if (i < 0) {
        return ST_OBJECT_NAME_NOT_FOUND;
    }
    KFile *f = file_new();
    if (!f) {
        return ST_INSUFFICIENT_RESOURCES;
    }
    f->kind = F_LINK;
    f->partition = -2;
    snprintf(f->path, sizeof(f->path), "%s", g_links[i].target);
    uint32_t h = file_handle(c->k, f);
    if (!h) {
        file_drop(c->k, f);
        return ST_INSUFFICIENT_RESOURCES;
    }
    vm_wr32(c->vm, c->a[0], h);
    return ST_SUCCESS;
}

/* NtQuerySymbolicLinkObject(LinkHandle, LinkTarget (ANSI_STRING), ReturnedLength) */
static uint64_t NtQuerySymbolicLinkObject(KCall *c)
{
    KFile *f = file_of(c->k, c->a[0]);
    if (!f || f->kind != F_LINK) {
        return ST_INVALID_HANDLE;
    }
    note(c, "%s", f->path);
    uint16_t len = (uint16_t)strlen(f->path);
    uint16_t max = (uint16_t)(vm_rd32(c->vm, c->a[1]) >> 16);
    if (c->a[2]) {
        vm_wr32(c->vm, c->a[2], len);
    }
    if (max < len) {
        return ST_BUFFER_TOO_SMALL;
    }
    vm_write(c->vm, vm_rd32(c->vm, c->a[1] + 4), f->path, len);
    vm_wr32(c->vm, c->a[1], ((uint32_t)max << 16) | len);
    return ST_SUCCESS;
}

/* ------------------------------------------------------------- dispositivos */

/* DEVICE_OBJECT: Type 0, Size 2, DriverObject 8, Flags 0x14, DeviceExtension
 * 0x18, DeviceType 0x1C, StackSize 0x1E, DeletePending 0x1F, DeviceQueue
 * 0x28, DeviceLock 0x34 (KEVENT); 0x48 bytes y la extensión detrás. */
#define DEVOBJ_SIZE 0x48u

static uint32_t device_named(const char *path)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i].object && !strcasecmp(g_devices[i].name, path)) {
            return g_devices[i].object;
        }
    }
    return 0;
}

static void device_add(const char *path, uint32_t object)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!g_devices[i].object) {
            snprintf(g_devices[i].name, sizeof(g_devices[i].name), "%s", path);
            g_devices[i].object = object;
            return;
        }
    }
}

static uint32_t device_new(Kernel *k, uint32_t driver, uint32_t ext_size, uint32_t type)
{
    uint32_t ext = (ext_size + 15) & ~15u;
    uint32_t d = kob_create(k, OB_DEVICE, DEVOBJ_SIZE + ext);
    if (!d) {
        return 0;
    }
    for (uint32_t i = 0; i < DEVOBJ_SIZE + ext; i += 4) {
        vm_wr32(k->vm, d + i, 0);
    }
    vm_wr32(k->vm, d, 3 | ((DEVOBJ_SIZE + ext) << 16)); /* IO_TYPE_DEVICE, Size */
    vm_wr32(k->vm, d + 0x08, driver);
    vm_wr32(k->vm, d + 0x14, 0x80);                      /* DO_DEVICE_INITIALIZING */
    vm_wr32(k->vm, d + 0x18, ext_size ? d + DEVOBJ_SIZE : 0);
    vm_wr32(k->vm, d + 0x1C, (type & 0xFF) | (1u << 16)); /* DeviceType, StackSize 1 */
    vm_wr32(k->vm, d + 0x28, 0x14 | (3u << 16));          /* DeviceQueueObject */
    vm_wr32(k->vm, d + 0x2C, d + 0x2C);
    vm_wr32(k->vm, d + 0x30, d + 0x2C);
    event_init(k, d + 0x34, 1, true);
    return d;
}

/* IoCreateDevice(DriverObject, DeviceExtensionSize, DeviceName, DeviceType, Exclusive, DeviceObject) */
static uint64_t IoCreateDevice(KCall *c)
{
    char name[128] = "", path[200] = "";
    if (c->a[2]) {
        ansi(c->k, c->a[2], name, sizeof(name));
        note(c, "%s", name);
        if (!canon(name, path, sizeof(path))) {
            return ST_OBJECT_PATH_NOT_FOUND;
        }
        if (device_named(path)) {
            return ST_OBJECT_NAME_COLLISION;
        }
    }
    uint32_t d = device_new(c->k, c->a[0], c->a[1], c->a[3]);
    if (!d) {
        return ST_INSUFFICIENT_RESOURCES;
    }
    if (path[0]) {
        device_add(path, d);
    }
    vm_wr32(c->vm, c->a[5], d);
    return ST_SUCCESS;
}

/* IoDeleteDevice(DeviceObject) */
static uint64_t IoDeleteDevice(KCall *c)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (g_devices[i].object == c->a[0]) {
            g_devices[i].object = 0;
        }
    }
    *vm_host(c->vm, c->a[0] + 0x1F) = 1;
    return 0;
}

/* ObReferenceObjectByName(ObjectName, Attributes, ObjectType, ParseContext, Object) */
static uint64_t ObReferenceObjectByName(KCall *c)
{
    char name[200], path[200];
    ansi(c->k, c->a[0], name, sizeof(name));
    note(c, "%s", name);
    const char *rel;
    if (!canon(name, path, sizeof(path))) {
        return ST_OBJECT_NAME_NOT_FOUND;
    }
    uint32_t d = device_named(path);
    if (!d) {
        int dev = device_of(path, &rel);
        if (dev == -2 || *rel) {
            return ST_OBJECT_NAME_NOT_FOUND;
        }
        d = device_new(c->k, 0, 0, dev == -1 ? 0x02 : 0x07);
        if (!d) {
            return ST_INSUFFICIENT_RESOURCES;
        }
        device_add(path, d);
    }
    vm_wr32(c->vm, c->a[4], d);
    return ST_SUCCESS;
}

/* IoDismountVolumeByName(DeviceName): carpetas, nada que vaciar */
static uint64_t IoDismountVolumeByName(KCall *c)
{
    char name[128];
    ansi(c->k, c->a[0], name, sizeof(name));
    note(c, "%s", name);
    return ST_SUCCESS;
}

/* ExReadWriteRefurbInfo(RefurbInfo, ValueLength, DoWrite): sector 3 de la configuración */
static uint64_t ExReadWriteRefurbInfo(KCall *c)
{
    if (c->a[1] != 16) {
        return ST_INVALID_PARAMETER;
    }
    uint8_t sector[512];
    raw_io(c->k, 0, 3 * 512, sector, sizeof(sector), false);
    if (c->a[2] & 0xFF) {
        vm_read(c->vm, c->a[0], sector, 16);
        put32(sector, 0x52465242u); /* 'RFRB' */
        raw_io(c->k, 0, 3 * 512, sector, sizeof(sector), true);
    } else if (get32(sector) == 0x52465242u) {
        vm_write(c->vm, c->a[0], sector, 16);
    } else {
        uint8_t z[16] = {0};
        vm_write(c->vm, c->a[0], z, 16);
    }
    return ST_SUCCESS;
}

/* ---- el modelo de controladores (IRP): ningún juego lo usa en serio ---- */

static uint64_t IoInvalidDeviceRequest(KCall *c)
{
    (void)c;
    return ST_INVALID_DEVICE_REQUEST;
}

/* IoBuildSynchronousFsdRequest(...): sin IRP */
static uint64_t IoBuildSynchronousFsdRequest(KCall *c)
{
    (void)c;
    return 0;
}

static uint64_t IoNothing(KCall *c)
{
    (void)c;
    return 0;
}

/* Las operaciones con archivos (salvo escribir y leer del disco) esperan a
 * que las escrituras en segundo plano estén en la SD. */
#define AIO_SYNC(fn) static uint64_t fn##_aio(KCall *c) { aio_drain(); return fn(c); }
/* v0.18.69: lo que cambia archivos del disco duro sin escribirlos (crear
 * truncando, borrar, formatear) tira sus bloques de la caché de lecturas */
#define AIO_SYNC_RC(fn) static uint64_t fn##_aio(KCall *c) { aio_drain(); rc_drop_host(); return fn(c); }
/* v0.20.65: abrir y preguntar por un archivo esperan solo por ese (host_path) */
static uint64_t NtCreateFile_aio(KCall *c)
{
    if (c->a[7] != FILE_OPEN && c->a[7] != FILE_OPEN_IF) { /* crear, reemplazar o truncar */
        rc_drop_host();
    }
    return NtCreateFile(c);
}
/* Mover la posición (clase 14, antes de cada escritura de Halo 2) no
 * necesita esperar a las escrituras pendientes; las demás sí. */
static uint64_t NtSetInformationFile_aio(KCall *c)
{
    if (c->a[4] == 10) { /* renombrar: el nombre nuevo también */
        aio_drain(); /* v0.20.65: los demás, solo lo de su archivo */
        rc_drop_host();
    } else if (c->a[4] == 13 || c->a[4] == 19 || c->a[4] == 20) { /* borrar, reserva, fin de archivo */
        KFile *f = file_of(c->k, c->a[0]);
        if (f && f->kind == F_HOST) {
            rc_drop_path(f->host);
        } else {
            rc_drop_host();
        }
    }
    return NtSetInformationFile(c);
}
AIO_SYNC(NtQueryVolumeInformationFile)
AIO_SYNC(IoQueryVolumeInformation)
AIO_SYNC(NtQueryDirectoryFile)
AIO_SYNC_RC(NtDeleteFile)
AIO_SYNC(NtFlushBuffersFile)
AIO_SYNC_RC(NtControlFile)
AIO_SYNC_RC(IoSynchronousDeviceIoControlRequest)
AIO_SYNC_RC(IoDismountVolumeByName)
AIO_SYNC(ExReadWriteRefurbInfo)

void kio_sync(void) { aio_drain(); }

/* Al salir de la app: escribir lo pendiente y terminar el hilo (vivo, el
 * cargador no puede soltar la memoria: error al volver al hbmenu). */
void kio_exit(void)
{
    ard_exit();
    rc_clear();
    if (!g_aio.on) {
        return;
    }
    aio_drain();
    am_lock(&g_aio.m);
    g_aio.quit = true;
    ac_all(&g_aio.more);
    am_unlock(&g_aio.m);
#ifdef __SWITCH__
    threadWaitForExit(&g_aio_thr);
    threadClose(&g_aio_thr);
#endif
    g_aio.on = false;
    g_aio.quit = false;
}

/* La partición de caché de este juego (0: no la usa), y si la vació al abrir. */
int kio_cache(bool *vacia)
{
    *vacia = g_cache_vacia;
    return g_cache_part;
}

void kio_set_media(Kernel *k, const XDisc *disc, const char *hdd_root)
{
    ard_exit(); /* lecturas en curso de la sesión anterior */
    rc_clear(); /* otro disco u otro disco duro */
    k->disc = disc;
    snprintf(k->hdd_root, sizeof(k->hdd_root), "%s", hdd_root);
    memset(g_part_hecha, 0, sizeof(g_part_hecha));
    dc_todo();
    memset(g_ocupa, 0, sizeof(g_ocupa));
    g_cache_part = 0;
    g_cache_vacia = false;
    mkdirs(k->hdd_root);
    k->hdd_partidas[0] = 0;
}

void kio_set_partidas(Kernel *k, const char *root)
{
    char p[260];
    if (!strcmp(root, k->hdd_root)) {
        return;
    }
    snprintf(k->hdd_partidas, sizeof(k->hdd_partidas), "%s", root);
    dc_todo();
    snprintf(p, sizeof(p), "%s/Partition1", root);
    mkdirs(p);
    snprintf(p, sizeof(p), "%s/Partition1", k->hdd_root);
    mkdirs(p);
}

bool kio_launch_path(Kernel *k, const char *path, char *dir, size_t dcap, bool *disc, char *out, size_t cap)
{
    char p[200];
    snprintf(p, sizeof(p), "%s", path);
    /* "carpeta;archivo": D: es lo de antes del ';'. Sin ';', la carpeta. */
    char *semi = strchr(p, ';'), *cut = semi ? semi : strrchr(p, '\\');
    if (!cut) {
        return false;
    }
    snprintf(dir, dcap, "%.*s", (int)(cut - p), p);
    *cut = '\\';
    const char *rel;
    int dev = device_of(p, &rel);
    if (dev == -1) {
        while (*rel == '\\') {
            rel++;
        }
        *disc = true;
        snprintf(out, cap, "%s", rel);
        return *rel != 0;
    }
    *disc = false;
    aio_drain(); /* lo que falte escribir de lo que se va a leer */
    return dev >= 1 && *rel && host_path(k, dev, rel, out, cap) == 1;
}

void kio_olvida(void) { dc_todo(); }
void kio_abrir_stats(uint64_t *n, uint64_t *ns) { *n = g_abre_n, *ns = g_abre_ns; }
int kio_nombres_error(void)
{
    int mal = 0;
    for (int i = 0; i < DC_MAX; i++) {
        const DirC *d = &g_dc[i];
        unsigned hay = 0, n = 0;
        DIR *h = d->dir[0] ? opendir(d->dir) : NULL;
        struct dirent *de;
        while (h && (de = readdir(h))) {
            const char *q = dc_nombre(d, de->d_name);
            hay++;
            mal += !q || strcmp(q + 1, de->d_name) != 0;
        }
        if (h) {
            closedir(h);
        }
        for (size_t j = 0; j < d->n; j += strlen(d->nom + j + 1) + 2) {
            n++;
        }
        mal += d->dir[0] && (!h || hay != n);
    }
    return mal;
}
void kio_nombres(uint64_t *leidas, uint64_t *dadas) { *leidas = g_dc_leidas, *dadas = g_dc_dadas; }

void kio_set_d(const char *dir) { link_set("\\??\\D:", dir); }

/* Los archivos que dejó abiertos el juego anterior (v0.20.53: también antes de
 * mover partidas; en la Switch, una carpeta con algo abierto no se mueve). */
void kio_cierra(void)
{
    ard_discard();
    dc_todo();
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_files[i].used) {
            if (g_files[i].fp) {
                aio_drain();
                fp_release(&g_files[i], false); /* v0.20.10: el FILE compartido se cierra una vez */
            }
            free(g_files[i].listing);
        }
    }
    memset(g_files, 0, sizeof(g_files));
}

void kio_register(Kernel *k)
{
    aio_init();
    kio_cierra();
    memset(g_links, 0, sizeof(g_links));
    memset(g_devices, 0, sizeof(g_devices));
    memset(g_cluster_sectors, 0, sizeof(g_cluster_sectors));
    link_set("\\??\\D:", "\\Device\\CdRom0");
    link_set("\\??\\CdRom0:", "\\Device\\CdRom0");
    if (!k->hdd_root[0]) {
        snprintf(k->hdd_root, sizeof(k->hdd_root), "hdd");
    }
    kernel_impl(k, "NtCreateFile", NtCreateFile_aio);
    kernel_impl(k, "NtOpenFile", NtOpenFile);
    kernel_impl(k, "NtReadFile", NtReadFile);
    kernel_impl(k, "NtReadFileScatter", NtReadFileScatter);
    kernel_impl(k, "NtWriteFile", NtWriteFile);
    kernel_impl(k, "NtQueryInformationFile", NtQueryInformationFile);
    kernel_impl(k, "NtSetInformationFile", NtSetInformationFile_aio);
    kernel_impl(k, "NtQueryVolumeInformationFile", NtQueryVolumeInformationFile_aio);
    kernel_impl(k, "IoQueryVolumeInformation", IoQueryVolumeInformation_aio);
    kernel_impl(k, "NtQueryDirectoryFile", NtQueryDirectoryFile_aio);
    kernel_impl(k, "NtQueryFullAttributesFile", NtQueryFullAttributesFile);
    kernel_impl(k, "NtDeleteFile", NtDeleteFile_aio);
    kernel_impl(k, "NtFlushBuffersFile", NtFlushBuffersFile_aio);
    kernel_impl(k, "NtFsControlFile", NtControlFile_aio);
    kernel_impl(k, "NtDeviceIoControlFile", NtControlFile_aio);
    kernel_impl(k, "IoSynchronousDeviceIoControlRequest", IoSynchronousDeviceIoControlRequest_aio);
    kernel_impl(k, "IoCreateSymbolicLink", IoCreateSymbolicLink);
    kernel_impl(k, "IoDeleteSymbolicLink", IoDeleteSymbolicLink);
    kernel_impl(k, "NtOpenSymbolicLinkObject", NtOpenSymbolicLinkObject);
    kernel_impl(k, "NtQuerySymbolicLinkObject", NtQuerySymbolicLinkObject);
    kernel_impl(k, "ObReferenceObjectByName", ObReferenceObjectByName);
    kernel_impl(k, "IoCreateDevice", IoCreateDevice);
    kernel_impl(k, "IoDeleteDevice", IoDeleteDevice);
    kernel_impl(k, "IoDismountVolumeByName", IoDismountVolumeByName_aio);
    kernel_impl(k, "ExReadWriteRefurbInfo", ExReadWriteRefurbInfo_aio);
    kernel_impl(k, "IoInvalidDeviceRequest", IoInvalidDeviceRequest);
    kernel_impl(k, "IoBuildSynchronousFsdRequest", IoBuildSynchronousFsdRequest);
    kernel_impl(k, "IoSynchronousFsdRequest", IoInvalidDeviceRequest);
    kernel_impl(k, "IofCallDriver", IoInvalidDeviceRequest);
    kernel_impl(k, "IofCompleteRequest", IoNothing);
    kernel_impl(k, "IoStartPacket", IoNothing);
    kernel_impl(k, "IoStartNextPacket", IoNothing);
    kernel_impl(k, "IoMarkIrpMustComplete", IoNothing);
}

/* Para el volcado: los archivos abiertos. */
void kio_dump(struct Kernel *k, void *fp)
{
    FILE *f = fp;
    for (int i = 0; i < MAX_FILES; i++) {
        KFile *x = &g_files[i];
        if (!x->used) {
            continue;
        }
        fprintf(f, "  [%d] %s%s%s%s pos %llu tam %llu %s\n", i, x->path, x->is_dir ? " (carpeta)" : "",
                x->async ? " async" : "", x->can_write ? " escribe" : "", (unsigned long long)x->pos,
                (unsigned long long)(x->is_dir ? 0 : file_size(x)), x->kind == F_HOST ? x->host : "");
    }
    (void)k;
}
