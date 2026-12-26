/* v0.20.19: los registros a un repositorio privado de GitHub (enviar.h).
 *
 * Lo que se junta va primero a por_enviar.txt: si no hay red o se cierra la app,
 * sale la próxima vez. enviados.txt guarda la firma de cada archivo, para mandar
 * solo los que cambiaron. */
#include "enviar.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include "actualizar.h"

/* lo único que se manda */
static const char *const k_files[] = {
    "cierre.txt",      "cierre.txt.ant",  "caja_negra_anterior.txt", "caja_negra.txt", "vulkan.txt", "vulkan_anterior.txt",
    "diagnostico.txt", "parada.txt",      "resumen.txt",             "perfil.txt",     "salida.txt", "gpu.txt",
    "gpu_fallo.txt",   "pantalla.txt",    "reinicios.txt",           "red.txt",        "ajustes.txt",
};
#define NFILES (sizeof(k_files) / sizeof(k_files[0]))
#define HEAD_MAX (96u << 10)   /* de un archivo grande, el principio... */
#define TAIL_MAX (416u << 10)  /* ... y lo último */
#define PEND_MAX (4u << 20)

static struct {
    char dir[200], version[24], token[260], repo[120];
    char texto[200];
    atomic_int estado, stop, otra;
    atomic_uint cambios;
    pthread_t th;
    bool running, hay, juntar;
    char por[80], por2[80];
    pthread_mutex_t lock;
    const char *api;
} E = {.lock = PTHREAD_MUTEX_INITIALIZER, .api = "https://api.github.com"};

#ifdef ENV_PRUEBA
void env_prueba(const char *api) { E.api = api; }
#endif

static void __attribute__((format(printf, 2, 3))) cambia(EnvEstado e, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&E.lock);
    va_start(ap, fmt);
    vsnprintf(E.texto, sizeof(E.texto), fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&E.lock);
    atomic_store(&E.estado, e);
    atomic_fetch_add(&E.cambios, 1);
}

/* ------------------------------------------------------------ piezas */

/* Solo los limitados (github_pat_): uno clásico (ghp_) abre toda la cuenta, y
 * eso no debe andar en una tarjeta SD. */
bool env_token_ok(const char *t)
{
    size_t n = strlen(t);
    if (strncmp(t, "github_pat_", 11) != 0 || n < 40 || n > 255) {
        return false;
    }
    for (; *t; t++) {
        if (!((*t >= '0' && *t <= '9') || (*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z') || *t == '_')) {
            return false;
        }
    }
    return true;
}

/* red.txt trae las direcciones de los servidores y de los otros jugadores: de
 * cada una quedan los dos primeros números. Devuelve el largo nuevo. */
size_t env_sin_ip(char *p, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        size_t j = i, at[4];
        int g = 0;
        if (p[i] >= '0' && p[i] <= '9' && (i == 0 || (p[i - 1] != '.' && !(p[i - 1] >= '0' && p[i - 1] <= '9')))) {
            for (; g < 4; g++) {
                size_t k = j;
                at[g] = j;
                while (k < n && k - j < 3 && p[k] >= '0' && p[k] <= '9') {
                    k++;
                }
                if (k == j) {
                    break;
                }
                j = k;
                if (g < 3) {
                    if (j >= n || p[j] != '.') {
                        break;
                    }
                    j++;
                }
            }
        }
        if (g == 4) {
            size_t k = at[2] - i;
            memmove(p + o, p + i, k);
            o += k;
            memcpy(p + o, "x.x", 3); /* nunca es más largo que lo que había */
            o += 3;
            i = j;
        } else {
            p[o++] = p[i++];
        }
    }
    return o;
}

size_t env_base64(const void *data, size_t n, char *o)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char *p = data;
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16 | (i + 1 < n ? (unsigned)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o[k++] = t[v >> 18];
        o[k++] = t[v >> 12 & 63];
        o[k++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        o[k++] = i + 2 < n ? t[v & 63] : '=';
    }
    o[k] = 0;
    return k;
}

/* el valor de la primera "clave": en un JSON (después de los espacios), o NULL */
static const char *js_val(const char *j, const char *key)
{
    char k[40];
    size_t n = (size_t)snprintf(k, sizeof(k), "\"%s\"", key);
    for (const char *p = j; (p = strstr(p, k)) != NULL; p += n) {
        const char *q = p + n;
        q += strspn(q, " \t\r\n");
        if (*q == ':') {
            q++;
            return q + strspn(q, " \t\r\n");
        }
    }
    return NULL;
}

static void path_of(char *o, size_t n, const char *name) { snprintf(o, n, "%s%s", E.dir, name); }

/* ------------------------------------------------------------ juntar */

typedef struct {
    char *p;
    size_t n, cap;
} Buf;

static bool add(Buf *b, const void *p, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t c = (b->n + n + 1) * 3 / 2 + 4096;
        char *m = realloc(b->p, c);
        if (!m) {
            return false;
        }
        b->p = m, b->cap = c;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
    return true;
}

static bool __attribute__((format(printf, 2, 3))) addf(Buf *b, const char *fmt, ...)
{
    char t[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    return n > 0 && add(b, t, (size_t)n < sizeof(t) ? (size_t)n : sizeof(t) - 1);
}

/* el archivo, o su principio y su final si es grande */
static bool leer(const char *path, Buf *b)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    bool ok = fseek(f, 0, SEEK_END) == 0;
    long size = ok ? ftell(f) : -1;
    char *t = size > 0 ? malloc(TAIL_MAX) : NULL;
    ok = t != NULL;
    if (ok) {
        bool corta = (size_t)size > HEAD_MAX + TAIL_MAX;
        size_t k = corta ? HEAD_MAX : (size_t)size, at = 0;
        rewind(f);
        while (ok && at < k) {
            size_t r = fread(t, 1, k - at < TAIL_MAX ? k - at : TAIL_MAX, f);
            ok = r > 0 && add(b, t, r);
            at += r;
        }
        if (ok && corta) {
            ok = addf(b, "\n\n[... %ld KB que no se mandan ...]\n\n", (size - (long)(HEAD_MAX + TAIL_MAX)) >> 10) &&
                 fseek(f, size - (long)TAIL_MAX, SEEK_SET) == 0;
            size_t r = ok ? fread(t, 1, TAIL_MAX, f) : 0;
            ok = r > 0 && add(b, t, r);
        }
    }
    free(t);
    fclose(f);
    return ok;
}

static void hora(char *o, size_t n, const char *fmt, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(o, n, fmt, &tm);
}

/* Lo que cambió desde la última vez, a por_enviar.txt. Devuelve cuántos. */
static int junta(const char *por)
{
    char p[256], when[40];
    char sent[NFILES][17];
    memset(sent, 0, sizeof(sent));
    path_of(p, sizeof(p), "enviados.txt");
    FILE *f = fopen(p, "r");
    if (f) {
        char l[120], nm[64], h[17];
        while (fgets(l, sizeof(l), f)) {
            if (sscanf(l, "%16s %63s", h, nm) == 2) {
                for (size_t i = 0; i < NFILES; i++) {
                    if (!strcmp(nm, k_files[i])) {
                        memcpy(sent[i], h, sizeof(h));
                    }
                }
            }
        }
        fclose(f);
    }
    Buf b = {0};
    int n = 0;
    hora(when, sizeof(when), "%Y-%m-%d %H:%M:%S", time(NULL));
    addf(&b, "######## XboxNX v%s · %s · %s ########\n", E.version, when, por);
    for (size_t i = 0; i < NFILES && !atomic_load(&E.stop); i++) {
        Buf c = {0};
        struct stat st;
        uint8_t sha[32];
        char hx[17];
        path_of(p, sizeof(p), k_files[i]);
        if (stat(p, &st) != 0 || !leer(p, &c)) {
            free(c.p);
            continue;
        }
        if (!strcmp(k_files[i], "red.txt")) {
            c.n = env_sin_ip(c.p, c.n);
        }
        act_sha256(c.p, c.n, sha);
        for (int k = 0; k < 8; k++) {
            snprintf(hx + k * 2, 3, "%02x", sha[k]);
        }
        if (strcmp(hx, sent[i]) != 0) {
            when[0] = 0;
            if (st.st_mtime > 0) {
                hora(when, sizeof(when), " · %Y-%m-%d %H:%M:%S", st.st_mtime);
            }
            if (addf(&b, "\n======== %s · %ld bytes%s ========\n", k_files[i], (long)st.st_size, when) && add(&b, c.p, c.n) && add(&b, "\n", 1)) {
                memcpy(sent[i], hx, sizeof(hx));
                n++;
            }
        }
        free(c.p);
    }
    if (n) {
        struct stat st;
        path_of(p, sizeof(p), "por_enviar.txt");
        bool mas = stat(p, &st) == 0 && st.st_size > 0 && (size_t)st.st_size + b.n <= PEND_MAX;
        f = fopen(p, mas ? "ab" : "wb");
        bool ok = f && fwrite(b.p, 1, b.n, f) == b.n;
        if (f && fclose(f) != 0) {
            ok = false;
        }
        path_of(p, sizeof(p), "enviados.txt");
        f = ok ? fopen(p, "w") : NULL;
        for (size_t i = 0; f && i < NFILES; i++) {
            if (sent[i][0]) {
                fprintf(f, "%s %s\n", sent[i], k_files[i]);
            }
        }
        if (f) {
            fclose(f);
        }
        n = ok ? n : 0;
    }
    free(b.p);
    return n;
}

/* ------------------------------------------------------------ GitHub */

static size_t recibe(char *p, size_t a, size_t b, void *u)
{
    Buf *s = u;
    size_t n = a * b;
    return !atomic_load(&E.stop) && s->n + n <= (256u << 10) && add(s, p, n) ? n : 0;
}

static int progreso(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)u, (void)a, (void)b, (void)c, (void)d;
    return atomic_load(&E.stop);
}

/* body NULL: GET; si no, PUT. El código de HTTP, o 0 si no hubo respuesta. */
static long pide(CURL *c, const char *path, const char *body, size_t n, Buf *out)
{
    char url[400], auth[300];
    long code = 0;
    snprintf(url, sizeof(url), "%s%s", E.api, path);
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", E.token);
    struct curl_slist *h = curl_slist_append(NULL, auth);
    h = curl_slist_append(h, "Accept: application/vnd.github+json");
    h = curl_slist_append(h, "X-GitHub-Api-Version: 2022-11-28");
    h = curl_slist_append(h, "Expect:");
    if (body) {
        h = curl_slist_append(h, "Content-Type: application/json");
    }
    out->n = 0;
    curl_easy_reset(c);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "XboxNX");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L); /* el token, a api.github.com y a nadie más */
#ifndef ENV_PRUEBA
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
#endif
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 200L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progreso);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, recibe);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    if (body) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)n);
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "PUT");
    }
    CURLcode r = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, NULL);
    curl_slist_free_all(h);
    add(out, "", 0);
    return r == CURLE_OK ? code : 0;
}

static bool sin_red(void)
{
    if (!atomic_load(&E.stop)) {
        cambia(ENV_ERROR, "Registros: sin conexión con GitHub; salen la próxima vez");
    }
    return false;
}

/* El dueño del token, y que su repositorio exista y sea privado. */
static bool busca_repo(CURL *c, Buf *o)
{
    char user[60], path[160];
    long r = pide(c, "/user", NULL, 0, o);
    const char *v = r == 200 ? js_val(o->p, "login") : NULL;
    if (!r) {
        return sin_red();
    }
    if (r == 401) {
        cambia(ENV_ERROR, "Registros: GitHub no acepta el token de github_token.txt (¿venció?)");
        return false;
    }
    if (!v || sscanf(v, "\"%59[A-Za-z0-9-]\"", user) != 1) {
        cambia(ENV_ERROR, "Registros: GitHub contestó con un error (%ld)", r);
        return false;
    }
    snprintf(path, sizeof(path), "/repos/%s/%s", user, ENV_REPO);
    r = pide(c, path, NULL, 0, o);
    if (!r) {
        return sin_red();
    }
    if (r != 200) {
        cambia(ENV_ERROR, r == 404 || r == 403 ? "Registros: el token no llega a %s/%s (créalo privado y dale permiso)" :
               "Registros: GitHub no dio %s/%s", user, ENV_REPO);
        return false;
    }
    v = js_val(o->p, "private");
    if (!v || strncmp(v, "true", 4) != 0) {
        cambia(ENV_ERROR, "Registros: %s/%s es público: no se manda nada hasta que sea privado", user, ENV_REPO);
        return false;
    }
    snprintf(E.repo, sizeof(E.repo), "%s/%s", user, ENV_REPO);
    return true;
}

static bool sube(void)
{
    char p[256], name[80], path[260];
    struct stat st;
    Buf b = {0}, o = {0};
    path_of(p, sizeof(p), "por_enviar.txt");
    if (stat(p, &st) != 0 || st.st_size <= 0) {
        return true;
    }
    FILE *f = fopen(p, "rb");
    size_t n = (size_t)st.st_size;
    char *raw = f && n <= PEND_MAX + (1u << 20) ? malloc(n) : NULL;
    bool ok = raw && fread(raw, 1, n, f) == n;
    if (f) {
        fclose(f);
    }
    char *b64 = ok ? malloc((n + 2) / 3 * 4 + 1) : NULL;
    ok = b64 != NULL;
    if (ok) {
        size_t k = env_base64(raw, n, b64);
        ok = addf(&b, "{\"message\":\"Registros de XboxNX %s\",\"content\":\"", E.version) && add(&b, b64, k) && add(&b, "\"}", 2);
    }
    free(raw);
    free(b64);
    if (!ok) {
        free(b.p);
        cambia(ENV_ERROR, "Registros: no alcanzó la memoria para mandarlos");
        return false;
    }
    CURL *c = act_red() ? curl_easy_init() : NULL;
    ok = c ? E.repo[0] || busca_repo(c, &o) : sin_red();
    if (ok) {
        long r = 0;
        for (int i = 0; i < 3; i++) { /* 422: ya hay uno con ese nombre */
            hora(name, sizeof(name), "%Y-%m-%d/%H-%M-%S", time(NULL));
            snprintf(path, sizeof(path), "/repos/%s/contents/%s_v%s%s.txt", E.repo, name, E.version, i == 0 ? "" : i == 1 ? "_b" : "_c");
            r = pide(c, path, b.p, b.n, &o);
            if (r != 422 && r != 409) {
                break;
            }
        }
        ok = r == 201 || r == 200;
        if (!r) {
            sin_red();
        } else if (!ok) {
            E.repo[0] = 0; /* la próxima vez se mira otra vez */
            cambia(ENV_ERROR, r == 403 || r == 404 ? "Registros: al token le falta el permiso Contents: Read and write" :
                   r == 401 ? "Registros: GitHub no acepta el token (¿venció?)" : "Registros: GitHub contestó con un error (%ld)", r);
        }
    }
    if (c) {
        curl_easy_cleanup(c);
    }
    free(b.p);
    free(o.p);
    if (ok) {
        remove(p);
#ifdef __SWITCH__
        fsdevCommitDevice("sdmc");
#endif
    }
    return ok;
}

/* ------------------------------------------------------------ el hilo */

static void *trabajo(void *u)
{
    (void)u;
#ifdef __SWITCH__
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 6); /* lejos del juego (núcleo 0) */
#endif
    bool ok;
    int n = 0;
    do {
        atomic_store(&E.otra, 0);
        if (E.juntar) {
            n += junta(E.por);
        }
        ok = sube();
        pthread_mutex_lock(&E.lock);
        E.juntar = true;
        snprintf(E.por, sizeof(E.por), "%s", E.por2);
        pthread_mutex_unlock(&E.lock);
    } while (atomic_load(&E.otra) && !atomic_load(&E.stop));
    if (ok) {
        char t[16];
        hora(t, sizeof(t), "%H:%M", time(NULL));
        cambia(ENV_LISTO, "Registros enviados a tu GitHub (%s)", t);
    }
    return NULL;
}

static bool lanza(void)
{
    if (E.running) {
        pthread_join(E.th, NULL);
        E.running = false;
    }
    atomic_store(&E.stop, 0);
    cambia(ENV_ENVIANDO, "Enviando los registros a tu GitHub...");
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    E.running = pthread_create(&E.th, &at, trabajo, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!E.running) {
        cambia(ENV_ERROR, "Registros: no se pudo empezar");
    }
    return E.running;
}

void env_init(const char *dir, const char *version)
{
    char p[256], l[300] = "";
    atomic_store(&E.stop, 0);
    E.repo[0] = 0;
    snprintf(E.dir, sizeof(E.dir), "%s", dir);
    snprintf(E.version, sizeof(E.version), "%s", version);
    path_of(p, sizeof(p), "github_token.txt");
    FILE *f = fopen(p, "r");
    if (!f) {
        return;
    }
    size_t n = fread(l, 1, sizeof(l) - 1, f);
    fclose(f);
    l[n] = 0;
    char *t = l;
    if (!strncmp(t, "\xEF\xBB\xBF", 3)) { /* el bloc de notas */
        t += 3;
    }
    t += strspn(t, " \t\r\n");
    t[strcspn(t, " \t\r\n")] = 0;
    E.hay = env_token_ok(t);
    if (!E.hay) {
        cambia(ENV_ERROR, !strncmp(t, "ghp_", 4) ? "Registros: ese token abre toda tu cuenta. Haz uno limitado (github_pat_...)" :
               "Registros: el token de github_token.txt está mal copiado");
        memset(l, 0, sizeof(l));
        return;
    }
    snprintf(E.token, sizeof(E.token), "%s", t);
    memset(l, 0, sizeof(l));
    junta("al abrir: lo que dejó la vez anterior"); /* ya: el juego que se abra escribe encima */
    struct stat st;
    path_of(p, sizeof(p), "por_enviar.txt");
    if (stat(p, &st) == 0 && st.st_size > 0) {
        E.juntar = false;
        lanza();
    }
}

bool env_hay(void) { return E.hay; }

bool env_enviar(const char *por)
{
    if (!E.hay) {
        return false;
    }
    if (env_estado() == ENV_ENVIANDO) { /* al terminar, otra vuelta */
        pthread_mutex_lock(&E.lock);
        snprintf(E.por2, sizeof(E.por2), "%s", por);
        pthread_mutex_unlock(&E.lock);
        atomic_store(&E.otra, 1);
        return true;
    }
    if (E.running) {
        pthread_join(E.th, NULL);
        E.running = false;
    }
    snprintf(E.por, sizeof(E.por), "%s", por);
    snprintf(E.por2, sizeof(E.por2), "%s", por);
    E.juntar = true;
    return lanza();
}

void env_exit(void)
{
    atomic_store(&E.stop, 1);
    if (E.running) {
        pthread_join(E.th, NULL);
        E.running = false;
    }
    memset(E.token, 0, sizeof(E.token));
    E.hay = false;
}

EnvEstado env_estado(void) { return (EnvEstado)atomic_load(&E.estado); }

void env_texto(char *o, size_t n)
{
    pthread_mutex_lock(&E.lock);
    snprintf(o, n, "%s", E.texto);
    pthread_mutex_unlock(&E.lock);
}

unsigned env_cambios(void) { return atomic_load(&E.cambios); }
