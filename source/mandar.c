/*
 * XboxNX — pasar un juego de esta Switch a otra (v0.20.38). Ver mandar.h.
 *
 * Dos hilos: uno lee la tarjeta por adelantado (NTROZOS trozos) y otro manda.
 * Ninguna llamada de red espera más de 200 ms: se puede parar siempre.
 */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include "mandar.h"
#include "idioma.h"
#include "disc.h"

#include <ctype.h>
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
#include <time.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch.h>
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define TROZO (1u << 20)
#define NTROZOS 4u
#define NPARTES 8
#define COLA 65536u /* como recibir.c */

static uint64_t s_tramo = 128u << 20;
void mandar_prueba(uint64_t tramo) { s_tramo = tramo; }

static struct {
    bool on;
    _Atomic bool quit;
    pthread_t th;
    char ip[24], nombre[REC_NOMBRE], url[REC_NOMBRE * 3];
    int puerto;
    int fd[NPARTES], n;          /* la ISO, en uno o varios archivos */
    uint64_t tam[NPARTES], total;
    uint8_t *buf[NTROZOS];
    uint64_t hecho, t_vel, antes;
    double mbs;
    pthread_mutex_t mx;          /* lo que ve la pantalla */
    ManInfo info;
} M = {.mx = PTHREAD_MUTEX_INITIALIZER};

/* el que lee por adelantado */
static struct {
    pthread_t th;
    pthread_mutex_t mx;
    pthread_cond_t cv;
    size_t len[NTROZOS];
    unsigned puesto, sacado;
    uint64_t desde;
    bool quit, mal;
} L = {.mx = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static uint64_t ahora(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void nucleo(int c)
{
#ifdef __SWITCH__
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, c, 1u << c);
#else
    (void)c;
#endif
}

static void pon(ManEstado e, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void pon(ManEstado e, const char *f, ...)
{
    va_list v;
    va_start(v, f);
    pthread_mutex_lock(&M.mx);
    M.info.estado = e;
    M.info.hecho = M.hecho;
    M.info.mbs = e == MAN_YENDO ? M.mbs : 0;
    vsnprintf(M.info.nota, sizeof(M.info.nota), TR(f), v);
    pthread_mutex_unlock(&M.mx);
    va_end(v);
}

/* ---- la ISO ---- */

static bool lee(uint64_t off, uint8_t *b, size_t n)
{
    int k = 0;
    while (k < M.n && off >= M.tam[k]) {
        off -= M.tam[k++];
    }
    for (; n && k < M.n; k++, off = 0) {
        size_t q = M.tam[k] - off < n ? (size_t)(M.tam[k] - off) : n;
        if (lseek(M.fd[k], (off_t)off, SEEK_SET) != (off_t)off) {
            return false;
        }
        while (q) {
            ssize_t r = read(M.fd[k], b, q);
            if (r <= 0) {
                return false;
            }
            b += r, q -= (size_t)r, n -= (size_t)r;
        }
    }
    return !n;
}

static bool abre_iso(const char *ruta)
{
    char p[600];
    const char *b = strrchr(ruta, '/');
    b = b ? b + 1 : ruta;
    snprintf(M.nombre, sizeof(M.nombre), "%s", b);
    char *e = strrchr(M.nombre, '.');
    const size_t raiz = strlen(ruta) - (e ? strlen(e) : 0);
    const bool partes = e && e - M.nombre >= 3 && e[-2] == '.' && e[-1] == '1';
    if (partes) { /* juego.1.iso: el juego entero, juego.iso */
        memmove(e - 2, e, strlen(e) + 1);
    }
    M.n = 0;
    M.total = 0;
    for (int k = 0; k < (partes ? NPARTES : 1); k++) {
        struct stat st;
        snprintf(p, sizeof(p), "%s", ruta);
        if (partes) {
            p[raiz - 1] = (char)('1' + k);
        }
        int fd = open(p, O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0) {
            if (fd >= 0) {
                close(fd);
            }
            break;
        }
        M.fd[M.n] = fd;
        M.tam[M.n++] = (uint64_t)st.st_size;
        M.total += (uint64_t)st.st_size;
    }
    return M.n > 0;
}

static void *lector(void *arg)
{
    nucleo(2);
    for (uint64_t off = L.desde; off < M.total;) {
        pthread_mutex_lock(&L.mx);
        while (L.puesto - L.sacado == NTROZOS && !L.quit) {
            pthread_cond_wait(&L.cv, &L.mx);
        }
        bool fin = L.quit;
        unsigned i = L.puesto % NTROZOS;
        pthread_mutex_unlock(&L.mx);
        if (fin) {
            break;
        }
        size_t n = M.total - off < TROZO ? (size_t)(M.total - off) : TROZO;
        bool ok = false;
        for (int v = 0; v < 3 && !(ok = lee(off, M.buf[i], n)); v++) {
            usleep(200000);
        }
        pthread_mutex_lock(&L.mx);
        L.len[i] = n;
        L.puesto += ok;
        L.mal = !ok;
        pthread_cond_broadcast(&L.cv);
        pthread_mutex_unlock(&L.mx);
        if (!ok) {
            break;
        }
        off += n;
    }
    return arg;
}

static bool lector_abre(uint64_t desde)
{
    L.puesto = L.sacado = 0;
    L.quit = L.mal = false;
    L.desde = desde;
    return pthread_create(&L.th, NULL, lector, NULL) == 0;
}

static void lector_cierra(void)
{
    pthread_mutex_lock(&L.mx);
    L.quit = true;
    pthread_cond_broadcast(&L.cv);
    pthread_mutex_unlock(&L.mx);
    pthread_join(L.th, NULL);
}

/* El trozo que sigue, o NULL: no se pudo leer. */
static const uint8_t *lector_toma(size_t *n)
{
    pthread_mutex_lock(&L.mx);
    while (L.puesto == L.sacado && !L.mal) {
        pthread_cond_wait(&L.cv, &L.mx);
    }
    const uint8_t *b = L.puesto != L.sacado ? M.buf[L.sacado % NTROZOS] : NULL;
    *n = b ? L.len[L.sacado % NTROZOS] : 0;
    pthread_mutex_unlock(&L.mx);
    return b;
}

static void lector_suelta(void)
{
    pthread_mutex_lock(&L.mx);
    L.sacado++;
    pthread_cond_broadcast(&L.cv);
    pthread_mutex_unlock(&L.mx);
}

/* ---- la red ---- */

static int conecta(void)
{
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)M.puerto);
    a.sin_addr.s_addr = inet_addr(M.ip);
    int fd = socket(AF_INET, SOCK_STREAM, 0), cabe = 0x40000;
    if (fd < 0) {
        return -1;
    }
    int f = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, (f < 0 ? 0 : f) | O_NONBLOCK);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &cabe, sizeof(cabe));
    bool ok = connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0;
    if (!ok && errno == EINPROGRESS) {
        struct pollfd p = {fd, POLLOUT, 0};
        for (int i = 0; i < 25 && !M.quit; i++) {
            p.revents = 0;
            if (poll(&p, 1, 200) > 0) {
                int e = 0;
                socklen_t l = sizeof(e);
                ok = !(p.revents & (POLLERR | POLLHUP | POLLNVAL)) && getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) == 0 && !e;
                break;
            }
        }
    }
    if (!ok) {
        close(fd);
        return -1;
    }
    return fd;
}

static void velocidad(void)
{
    uint64_t t = ahora();
    if (t - M.t_vel < 500) {
        return;
    }
    double v = (double)(M.hecho - M.antes) / (double)(t - M.t_vel) / 1000.0;
    M.mbs = M.mbs > 0 ? M.mbs * 0.8 + v * 0.2 : v;
    M.t_vel = t;
    M.antes = M.hecho;
    pthread_mutex_lock(&M.mx);
    M.info.hecho = M.hecho;
    M.info.mbs = M.mbs;
    pthread_mutex_unlock(&M.mx);
}

/* 1: todo; 0: la otra ya contestó (no quiere más); -1: se cortó. */
static int manda(int fd, const uint8_t *b, size_t n, bool cuenta)
{
    uint64_t visto = ahora();
    while (n) {
        if (M.quit) {
            return -1;
        }
        struct pollfd p = {fd, POLLOUT | POLLIN, 0};
        int r = poll(&p, 1, 200);
        if (r > 0 && (p.revents & POLLIN)) {
            return 0;
        }
        if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            return -1;
        }
        ssize_t q = r > 0 ? send(fd, b, n, MSG_NOSIGNAL) : 0;
        if (q < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return -1;
        }
        if (q > 0) {
            b += q, n -= (size_t)q;
            visto = ahora();
            if (cuenta) {
                M.hecho += (uint64_t)q;
                velocidad();
            }
        } else if (ahora() - visto > 30000) {
            return -1;
        }
    }
    return 1;
}

/* La respuesta: el código de HTTP (0: se cortó), y lo que dice, en o. */
static int respuesta(int fd, char *o, size_t cap)
{
    char b[4096];
    size_t n = 0, cab = 0, largo = 0;
    uint64_t t0 = ahora();
    while (n + 1 < sizeof(b) && !M.quit && ahora() - t0 < 60000) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) {
            continue;
        }
        ssize_t r = recv(fd, b + n, sizeof(b) - 1 - n, 0);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
        b[n] = 0;
        char *f = cab ? NULL : strstr(b, "\r\n\r\n");
        if (f) {
            cab = (size_t)(f - b) + 4;
            const char *l = strcasestr(b, "\r\nContent-Length:");
            largo = l && l < f ? (size_t)strtoul(l + 17, NULL, 10) : sizeof(b);
        }
        if (cab && n >= cab + largo) {
            break;
        }
    }
    b[n] = 0;
    int cod = 0;
    if (!cab || n < cab + (largo < sizeof(b) ? largo : 0) || sscanf(b, "HTTP/%*d.%*d %d", &cod) != 1) {
        return 0;
    }
    snprintf(o, cap, "%s", b + cab);
    return cod;
}

/* Una petición sin nada más. */
static int pide(const char *metodo, const char *que, char *o, size_t cap)
{
    char q[REC_NOMBRE * 3 + 300];
    int fd = conecta(), n = snprintf(q, sizeof(q), "%s /%s HTTP/1.1\r\nHost: %s\r\nX-XboxNX: 1\r\nContent-Length: 0\r\n\r\n", metodo, que, M.ip);
    if (fd < 0) {
        return 0;
    }
    int c = manda(fd, (const uint8_t *)q, (size_t)n, false) < 0 ? 0 : respuesta(fd, o, cap);
    close(fd);
    return c;
}

/* ---- lo que contesta la otra: {"tiene":123,"listo":true,"nota":"..."} ---- */

static uint64_t numero(const char *j, const char *k)
{
    char b[24];
    snprintf(b, sizeof(b), "\"%s\":", k);
    const char *p = strstr(j, b);
    return p ? strtoull(p + strlen(b), NULL, 10) : 0;
}

static void texto(const char *j, const char *k, char *o, size_t cap)
{
    char b[24];
    size_t n = 0;
    snprintf(b, sizeof(b), "\"%s\":\"", k);
    const char *p = strstr(j, b);
    for (p = p ? p + strlen(b) : ""; *p && *p != '"' && n + 1 < cap; p++) {
        p += *p == '\\' && p[1];
        o[n++] = (unsigned char)*p < 32 ? ' ' : *p;
    }
    o[n] = 0;
}

/* FNV-1a de los últimos COLA bytes antes de hasta: ¿lo que tiene la otra es de esta ISO? */
static bool resumen(uint64_t hasta, uint32_t *h)
{
    size_t n = hasta < COLA ? (size_t)hasta : COLA;
    uint8_t *b = malloc(COLA);
    bool ok = b && lee(hasta - n, b, n);
    *h = 2166136261u;
    for (size_t i = 0; ok && i < n; i++) {
        *h = (*h ^ b[i]) * 16777619u;
    }
    free(b);
    return ok;
}

/* ---- mandar ---- */

/* Un tramo desde el byte d. El código de HTTP, o 0: se cortó; -1: no se pudo leer la ISO. */
static int tramo(uint64_t d, size_t *usado, char *o, size_t cap)
{
    char q[REC_NOMBRE * 3 + 300];
    uint64_t falta = M.total - d < s_tramo ? M.total - d : s_tramo;
    int fd = conecta();
    if (fd < 0) {
        return 0;
    }
    int n = snprintf(q, sizeof(q), "POST /sube?n=%s&d=%llu&t=%llu HTTP/1.1\r\nHost: %s\r\nX-XboxNX: 1\r\nContent-Length: %llu\r\n\r\n",
                     M.url, (unsigned long long)d, (unsigned long long)M.total, M.ip, (unsigned long long)falta);
    int r = manda(fd, (const uint8_t *)q, (size_t)n, false), cod = 0;
    while (r > 0 && falta) {
        size_t hay;
        const uint8_t *b = lector_toma(&hay);
        if (!b) {
            cod = -1;
            break;
        }
        size_t k = hay - *usado;
        k = k > falta ? (size_t)falta : k;
        r = manda(fd, b + *usado, k, true);
        falta -= k;
        *usado += k;
        if (*usado == hay) {
            lector_suelta();
            *usado = 0;
        }
    }
    if (!cod && r >= 0) {
        cod = respuesta(fd, o, cap);
    }
    close(fd);
    return cod;
}

/* true: terminó (bien o mal); false: se cortó, hay que volver a intentar */
static bool intenta(unsigned *fallas)
{
    char q[REC_NOMBRE * 3 + 64], j[1200], nota[120];
    snprintf(q, sizeof(q), "hay?n=%s&t=%llu", M.url, (unsigned long long)M.total);
    int c = pide("GET", q, j, sizeof(j));
    if (c != 200) {
        texto(c ? j : "", "mal", nota, sizeof(nota));
        if (c == 400 || c == 403 || c == 404) {
            pon(MAN_MAL, "%s", nota[0] ? nota : "La otra consola no lo aceptó");
            return true;
        }
        pon(MAN_ESPERA, "%s", nota[0] ? nota : "La otra Switch no contesta: deja abierta ahí \"Pasar juegos por Wi-Fi\"");
        return false;
    }
    uint64_t esta = numero(j, "esta"), d = numero(j, "tiene"), libre = numero(j, "libre");
    if (esta) {
        M.hecho = esta == 1 ? M.total : 0;
        pon(esta == 1 ? MAN_LISTO : MAN_MAL, esta == 1 ? "La otra Switch ya lo tiene" : "La otra Switch tiene otro juego con ese nombre");
        return true;
    }
    uint32_t h = 0;
    if (d && (d > M.total || !resumen(d, &h) || h != (uint32_t)numero(j, "cola"))) { /* a medias, pero de otra ISO */
        snprintf(q, sizeof(q), "quita?n=%s", M.url);
        pide("POST", q, j, sizeof(j));
        libre += d;
        d = 0;
    }
    if (M.total - d > libre) {
        pon(MAN_MAL, "No cabe en la otra: le faltan %.1f GB libres", (double)(M.total - d - libre) / 1073741824.0 + 0.05);
        return true;
    }
    M.hecho = M.antes = d;
    M.t_vel = ahora();
    M.mbs = 0;
    if (d) {
        recibir_apunta("mandar %s: sigue en %llu", M.nombre, (unsigned long long)d);
    }
    pon(MAN_YENDO, "%s", "");
    if (!lector_abre(d)) {
        pon(MAN_MAL, "No hay memoria");
        return true;
    }
    size_t usado = 0;
    bool fin = false;
    while (!M.quit) {
        c = tramo(d, &usado, j, sizeof(j));
        if (c != 200) {
            texto(c > 0 ? j : "", "mal", nota, sizeof(nota));
            recibir_apunta("mandar %s: %d en %llu %s", M.nombre, c, (unsigned long long)M.hecho, nota);
            fin = c < 0 || c == 400 || c == 403 || c == 507 || ((c == 500 || c == 409) && ++*fallas > 5);
            pon(fin ? MAN_MAL : MAN_ESPERA, "%s", c < 0 ? "No se pudo leer la ISO de esta tarjeta SD" : nota[0] ? nota :
                fin ? "La otra Switch no lo pudo guardar" : "Se cortó. Se vuelve a intentar...");
            break;
        }
        if (strstr(j, "\"listo\":true")) {
            texto(j, "nota", nota, sizeof(nota));
            M.hecho = M.total;
            recibir_apunta("mandar %s: entero, %llu %s", M.nombre, (unsigned long long)M.total, nota);
            pon(MAN_LISTO, "%s", nota);
            fin = true;
            break;
        }
        uint64_t t = numero(j, "tiene");
        if (t != d + s_tramo) {
            break; /* no guardó todo: desde donde diga */
        }
        d = t;
        *fallas = 0;
    }
    lector_cierra();
    return fin;
}

static void *trabajo(void *arg)
{
    unsigned fallas = 0;
    nucleo(1);
    while (!M.quit && !intenta(&fallas)) {
        for (int i = 0; i < 8 && !M.quit; i++) {
            usleep(200000);
        }
    }
    if (M.quit) {
        ManInfo f;
        mandar_info(&f);
        if (f.estado == MAN_YENDO || f.estado == MAN_ESPERA) {
            pon(MAN_PARADO, "Detenido. Lo que ya llegó queda guardado: si lo mandas otra vez, sigue donde iba.");
        }
    }
    for (int k = 0; k < M.n; k++) {
        close(M.fd[k]);
    }
    M.n = 0;
    return arg;
}

bool mandar_abre(const char *ruta, const char *ip, int puerto)
{
    mandar_para();
    memset(&M.info, 0, sizeof(M.info));
    M.quit = false;
    M.hecho = 0;
    M.mbs = 0;
    M.puerto = puerto;
    snprintf(M.ip, sizeof(M.ip), "%s", ip);
    bool ok = abre_iso(ruta);
    size_t n = 0;
    for (const char *p = M.nombre; *p && n + 4 < sizeof(M.url); p++) {
        if (isalnum((unsigned char)*p) || strchr("-_.~", *p)) {
            M.url[n++] = *p;
        } else {
            n += (size_t)snprintf(M.url + n, sizeof(M.url) - n, "%%%02X", (unsigned char)*p);
        }
    }
    M.url[n] = 0;
    snprintf(M.info.nombre, sizeof(M.info.nombre), "%s", M.nombre);
    M.info.total = M.total;
    if (!ok) {
        pon(MAN_MAL, "No se pudo abrir la ISO");
        return false;
    }
    bool mem = true;
    for (unsigned i = 0; i < NTROZOS; i++) {
        M.buf[i] = M.buf[i] ? M.buf[i] : malloc(TROZO);
        mem = mem && M.buf[i];
    }
    recibir_apunta("mandar %s: empieza, mide %llu en %d archivos", M.nombre, (unsigned long long)M.total, M.n);
    pon(MAN_YENDO, "%s", "");
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    M.on = mem && pthread_create(&M.th, &at, trabajo, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!M.on) {
        for (int k = 0; k < M.n; k++) {
            close(M.fd[k]);
        }
        M.n = 0;
        pon(MAN_MAL, "No hay memoria");
    }
    return M.on;
}

void mandar_info(ManInfo *o)
{
    pthread_mutex_lock(&M.mx);
    *o = M.info;
    pthread_mutex_unlock(&M.mx);
}

bool mandar_yendo(void)
{
    ManInfo f;
    mandar_info(&f);
    return M.on && (f.estado == MAN_YENDO || f.estado == MAN_ESPERA);
}

void mandar_para(void)
{
    if (!M.on) {
        return;
    }
    M.quit = true;
    pthread_join(M.th, NULL);
    M.on = false;
    for (unsigned i = 0; i < NTROZOS; i++) {
        free(M.buf[i]);
        M.buf[i] = NULL;
    }
}
