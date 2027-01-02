/* v0.20.30: el servidor de "Pasar juegos", para tests/recibir_test.py.
 * Uso: recibir_test carpeta puerto_web puerto_ftp tope_de_trozo fat32 [carpeta_de_insignia]
 * Contesta a cada línea de la entrada con lo que vería la pantalla; "fin" cierra.
 *
 * v0.20.37: con las reglas de la Switch para los archivos, que no son las de
 * Linux: uno abierto para escribir no se puede abrir otra vez (tampoco stat, que
 * en la Switch lo abre para mirar cuánto mide), ni renombrar, ni borrar. Con las
 * de Linux no se veía que seguir un envío a medias fallaba siempre.
 * HAMBRE=a,b: el hilo de la red no corre entre los segundos a y b.
 * LIBRE=n: la tarjeta siempre dice que tiene n bytes libres. LENTA=ms: cada escritura tarda eso. FALLA_SD=n: de cada n escrituras en un .parte, una falla. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include "../source/recibir.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static struct { int fd; bool escribe; dev_t dev; ino_t ino; } g_ab[64];

static bool ocupado(const char *p, bool para_escribir)
{
    struct stat st;
    bool r = false;
    if (syscall(SYS_newfstatat, AT_FDCWD, p, &st, 0) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < 64; i++) {
        r |= g_ab[i].fd > 0 && g_ab[i].dev == st.st_dev && g_ab[i].ino == st.st_ino && (g_ab[i].escribe || para_escribir);
    }
    pthread_mutex_unlock(&g_mx);
    return r;
}

int open(const char *p, int fl, ...) /* recibir.c lo llama open64: ver abajo */
{
    va_list v;
    va_start(v, fl);
    int modo = fl & O_CREAT ? va_arg(v, int) : 0;
    va_end(v);
    bool w = (fl & O_ACCMODE) != O_RDONLY;
    if (ocupado(p, w)) {
        errno = EIO; /* 0xE02 en la Switch */
        return -1;
    }
    int fd = (int)syscall(SYS_openat, AT_FDCWD, p, fl, modo);
    struct stat st;
    if (fd > 0 && syscall(SYS_newfstatat, fd, "", &st, AT_EMPTY_PATH) == 0 && S_ISREG(st.st_mode)) {
        pthread_mutex_lock(&g_mx);
        for (int i = 0; i < 64; i++) {
            if (!g_ab[i].fd) {
                g_ab[i].escribe = w, g_ab[i].dev = st.st_dev, g_ab[i].ino = st.st_ino, g_ab[i].fd = fd;
                break;
            }
        }
        pthread_mutex_unlock(&g_mx);
    }
    return fd;
}
int close(int fd)
{
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < 64; i++) {
        g_ab[i].fd = g_ab[i].fd == fd ? 0 : g_ab[i].fd;
    }
    pthread_mutex_unlock(&g_mx);
    return (int)syscall(SYS_close, fd);
}
int stat(const char *p, struct stat *st)
{
    if (ocupado(p, false)) {
        errno = EIO;
        return -1;
    }
    return (int)syscall(SYS_newfstatat, AT_FDCWD, p, st, 0);
}
int statvfs(const char *p, struct statvfs *v)
{
    (void)p;
    memset(v, 0, sizeof(*v));
    v->f_frsize = 4096;
    v->f_bavail = (getenv("LIBRE") ? strtoull(getenv("LIBRE"), NULL, 10) : 1ull << 40) / 4096;
    return 0;
}
int poll(struct pollfd *f, nfds_t n, int ms)
{
    static time_t t0;
    int a = 0, b = 0;
    t0 = t0 ? t0 : time(NULL);
    if (getenv("HAMBRE") && sscanf(getenv("HAMBRE"), "%d,%d", &a, &b) == 2) {
        while (time(NULL) - t0 >= a && time(NULL) - t0 < b) {
            usleep(100000);
        }
    }
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    return (int)syscall(SYS_ppoll, f, n, ms < 0 ? NULL : &t, NULL, 0);
}
int remove(const char *p)
{
    if (ocupado(p, true)) {
        errno = EIO;
        return -1;
    }
    return unlink(p);
}
int rename(const char *a, const char *b)
{
    struct stat st;
    if (ocupado(a, true) || syscall(SYS_newfstatat, AT_FDCWD, b, &st, 0) == 0) { /* y no pisa al que hay */
        errno = EIO;
        return -1;
    }
    return (int)syscall(SYS_renameat, AT_FDCWD, a, AT_FDCWD, b);
}
ssize_t write(int fd, const void *b, size_t n)
{
    static int cada = -1;
    static unsigned van;
    if (cada < 0) {
        cada = getenv("FALLA_SD") ? atoi(getenv("FALLA_SD")) : 0;
    }
    if (getenv("LENTA") && n > 1000) { /* ms por escritura: una tarjeta lenta */
        usleep((unsigned)atoi(getenv("LENTA")) * 1000u);
    }
    if (cada && n > 1000) {
        pthread_mutex_lock(&g_mx);
        bool es = false;
        for (int i = 0; i < 64; i++) {
            es |= g_ab[i].fd == fd && g_ab[i].escribe;
        }
        es = es && ++van % (unsigned)cada == 0;
        pthread_mutex_unlock(&g_mx);
        if (es) {
            errno = EIO;
            return -1;
        }
    }
    return syscall(SYS_write, fd, b, n);
}

int main(int argc, char **argv)
{
    char l[64];
    if (argc < 6) {
        return 2;
    }
    recibir_prueba(atoi(argv[2]), atoi(argv[3]), strtoull(argv[4], NULL, 0), atoi(argv[5]) != 0);
    if (getenv("VOZ")) { /* v0.20.38: puerto UDP para encontrarse, y el nombre */
        recibir_prueba_voz(atoi(getenv("VOZ")), "127.255.255.255", getenv("NOMBRE") ? getenv("NOMBRE") : "Switch");
    }
    recibir_fondos(getenv("FONDOS"));
    if (!recibir_abre(argv[1], getenv("VOZ") ? "0.20.38" : "prueba", argc > 6 ? argv[6] : NULL)) {
        return 1;
    }
    while (fgets(l, sizeof(l), stdin) && strncmp(l, "fin", 3)) {
        RecInfo f;
        recibir_info(&f);
        printf("ip=%s error=%s libre=%d n=%d", f.ip, f.error, f.libre > 0, f.n);
        for (int i = 0; i < f.n; i++) {
            printf("|%s;%llu;%llu;%d;%s", f.item[i].nombre, (unsigned long long)f.item[i].hecho,
                   (unsigned long long)f.item[i].total, f.item[i].estado, f.item[i].nota);
        }
        for (int i = 0; i < f.notras; i++) {
            printf("|otra=%s;%s;%s;%d", f.otra[i].ip, f.otra[i].nombre, f.otra[i].version, f.otra[i].puerto);
        }
        char fo[REC_NOMBRE];
        if (recibir_fondo(fo, sizeof(fo))) {
            printf("|fondo=%s", fo);
        }
        printf("\n");
        fflush(stdout);
    }
    printf("llegaron=%d\n", recibir_cierra());
    return 0;
}
