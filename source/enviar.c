/* v0.20.19: los registros a un repositorio privado de GitHub (enviar.h).
 *
 * Lo que se junta va primero a por_enviar.txt: si no hay red o se cierra la app,
 * sale la próxima vez. enviados.txt guarda la firma de cada archivo: si ninguno
 * cambió, no se manda nada.
 *
 * v0.20.20: en el repositorio queda solo lo último. Cada envío es un commit sin
 * padre que reemplaza al anterior (blobs, árbol, commit y la rama a la fuerza):
 * no se junta historia, y GitHub borra lo que ya nadie usa. */
#include "enviar.h"
#include "idioma.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <zlib.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#include "actualizar.h"

/* lo único que se manda */
static const char *const k_files[] = {
    "cierre.txt",      "cierre.txt.ant",  "caja_negra_anterior.txt", "caja_negra.txt", "vulkan.txt", "vulkan_anterior.txt",
    "diagnostico.txt", "parada.txt",      "resumen.txt",   "usb.txt",  "perfil.txt",     "perfil_gpu.txt", "salida.txt", "gpu.txt",
    "gpu_fallo.txt",   "pantalla.txt",    "reinicios.txt", "invalidas.txt", "partidas.txt", "red.txt",        "ajustes.txt",
    "cierre_atmosphere.txt", "recibir.txt",
};
#define NFILES (sizeof(k_files) / sizeof(k_files[0]))
#define HEAD_MAX (96u << 10)   /* de un archivo grande, el principio... */
#define TAIL_MAX (416u << 10)  /* ... y lo último */
#define PEND_MAX (16u << 20)

static struct {
    char dir[200], version[24], token[260], repo[120], rama[64];
    char cap[256]; /* la carpeta de la captura que falta mandar (con lock) */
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
    vsnprintf(E.texto, sizeof(E.texto), TR(fmt), ap);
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

/* El informe de Atmosphère, sin los volcados de la pila: las líneas con ocho
 * bytes seguidos en hexadecimal ("00 1A 2B ..."). */
size_t env_sin_bytes(char *p, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        size_t e = i;
        unsigned run = 0, best = 0;
        while (e < n && p[e] != '\n') {
            e++;
        }
        for (size_t k = i; k < e;) {
            size_t t = k;
            while (t < e && ((p[t] >= '0' && p[t] <= '9') || ((p[t] | 32) >= 'a' && (p[t] | 32) <= 'f'))) {
                t++;
            }
            if (t - k == 2 && (t == e || p[t] == ' ' || p[t] == '\r')) {
                run++;
                best = run > best ? run : best;
                k = t + 1;
            } else {
                run = 0;
                while (k < e && p[k] != ' ') {
                    k++;
                }
                k++;
            }
        }
        size_t end = e < n ? e + 1 : e;
        if (best < 8) {
            memmove(p + o, p + i, end - i);
            o += end - i;
        }
        i = end;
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

/* Todos los registros a por_enviar.txt, si alguno cambió desde la última vez.
 * Devuelve cuántos cambiaron. */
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
        } else if (!strcmp(k_files[i], "cierre_atmosphere.txt")) {
            c.n = env_sin_bytes(c.p, c.n);
        }
        act_sha256(c.p, c.n, sha);
        for (int k = 0; k < 8; k++) {
            snprintf(hx + k * 2, 3, "%02x", sha[k]);
        }
        bool nuevo = strcmp(hx, sent[i]) != 0;
        when[0] = 0;
        if (st.st_mtime > 0) {
            hora(when, sizeof(when), " · %Y-%m-%d %H:%M:%S", st.st_mtime);
        }
        if (addf(&b, "\n======== %s · %ld bytes%s%s ========\n", k_files[i], (long)st.st_size, when, nuevo ? " · nuevo" : "") &&
            add(&b, c.p, c.n) && add(&b, "\n", 1) && nuevo) {
            memcpy(sent[i], hx, sizeof(hx));
            n++;
        }
        free(c.p);
    }
    if (n) {
        path_of(p, sizeof(p), "por_enviar.txt");
        f = fopen(p, "wb");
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

/* body NULL: GET. El código de HTTP, o 0 si no hubo respuesta. */
static long pide(CURL *c, const char *metodo, const char *path, const char *body, size_t n, Buf *out)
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
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, metodo);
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
    long r = pide(c, "GET", "/user", NULL, 0, o);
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
    r = pide(c, "GET", path, NULL, 0, o);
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
    v = js_val(o->p, "default_branch");
    if (!v || sscanf(v, "\"%63[A-Za-z0-9._/-]\"", E.rama) != 1) {
        snprintf(E.rama, sizeof(E.rama), "main");
    }
    return true;
}

/* GitHub dijo que no: qué falta. */
static bool no_pudo(long r)
{
    if (!r) {
        return sin_red();
    }
    E.repo[0] = 0; /* la próxima vez se mira otra vez */
    cambia(ENV_ERROR, r == 403 || r == 404 ? "Registros: al token le falta el permiso Contents: Read and write" :
           r == 401 ? "Registros: GitHub no acepta el token (¿venció?)" : "Registros: GitHub contestó con un error (%ld)", r);
    return false;
}

/* los nombres que puede haber en el repositorio; lo demás se quita */
#define NOM_REG "registros.txt"
/* v0.20.56: la RAM va en 8 pedazos (juntos, uno tras otro, son el mismo gzip) */
static const char *const k_nombres[] = {NOM_REG, "captura_cuadro.bin.gz", "captura_estado.bin.gz", "captura_ram.bin.gz",
                                        "captura_ram_2.bin.gz", "captura_ram_3.bin.gz", "captura_ram_4.bin.gz", "captura_ram_5.bin.gz",
                                        "captura_ram_6.bin.gz", "captura_ram_7.bin.gz", "captura_ram_8.bin.gz"};
#define NNOM (sizeof(k_nombres) / sizeof(k_nombres[0]))
#define NRAM 3 /* el primero de los de la RAM */
#ifdef ENV_PRUEBA
#define PEDAZO (100000L)
#else
#define PEDAZO (8L << 20)
#endif

static bool sha_de(const char *j, const char *key, char o[41])
{
    const char *v = j ? js_val(j, key) : NULL;
    return v && sscanf(v, "\"%40[0-9a-f]\"", o) == 1 && strlen(o) == 40;
}

/* Sube un archivo; su firma de git a sha. */
static long sube_uno(CURL *c, const void *p, size_t n, Buf *o, char sha[41])
{
    static const char ini[] = "{\"encoding\":\"base64\",\"content\":\"";
    char path[180];
    size_t h = sizeof(ini) - 1;
    char *b = malloc(h + (n + 2) / 3 * 4 + 3);
    if (!b) {
        return 507;
    }
    memcpy(b, ini, h);
    size_t k = h + env_base64(p, n, b + h);
    memcpy(b + k, "\"}", 3);
    snprintf(path, sizeof(path), "/repos/%s/git/blobs", E.repo);
    long r = pide(c, "POST", path, b, k + 2, o);
    free(b);
    return r == 201 && !sha_de(o->p, "sha", sha) ? 502 : r;
}

/* El repositorio queda con lo que hay en nuevo[] (los que tienen firma) y, de
 * los demás de k_nombres, con el que ya tenía (al cambiar la captura, los de la
 * captura no). Sin historia. */
static bool publica(CURL *c, Buf *o, char nuevo[NNOM][41], bool captura)
{
    char path[260], sha[41];
    Buf b = {0};
    snprintf(path, sizeof(path), "/repos/%s/git/trees/%s", E.repo, E.rama);
    long r = pide(c, "GET", path, NULL, 0, o);
    if (r != 200) {
        return no_pudo(r);
    }
    addf(&b, "{\"tree\":[");
    bool coma = false;
    for (size_t i = 0; i < NNOM; i++) {
        char k[60];
        const char *q = NULL;
        if (!nuevo[i][0]) {
            snprintf(k, sizeof(k), "\"%s\"", k_nombres[i]);
            q = strstr(o->p, k);
        }
        if (nuevo[i][0] || (!(captura && i) && sha_de(q, "sha", sha))) {
            addf(&b, "%s{\"path\":\"%s\",\"mode\":\"100644\",\"type\":\"blob\",\"sha\":\"%s\"}", coma ? "," : "", k_nombres[i],
                 nuevo[i][0] ? nuevo[i] : sha);
            coma = true;
        }
    }
    addf(&b, "]}");
    snprintf(path, sizeof(path), "/repos/%s/git/trees", E.repo);
    r = pide(c, "POST", path, b.p, b.n, o);
    bool ok = r == 201 && sha_de(o->p, "sha", sha);
    if (ok) {
        char when[40];
        hora(when, sizeof(when), "%Y-%m-%d %H:%M:%S", time(NULL));
        b.n = 0;
        addf(&b, "{\"message\":\"XboxNX %s, %s\",\"tree\":\"%s\",\"parents\":[]}", E.version, when, sha);
        snprintf(path, sizeof(path), "/repos/%s/git/commits", E.repo);
        r = pide(c, "POST", path, b.p, b.n, o);
        ok = r == 201 && sha_de(o->p, "sha", sha);
    }
    if (ok) {
        b.n = 0;
        addf(&b, "{\"sha\":\"%s\",\"force\":true}", sha);
        snprintf(path, sizeof(path), "/repos/%s/git/refs/heads/%s", E.repo, E.rama);
        r = pide(c, "PATCH", path, b.p, b.n, o);
        ok = r == 200;
    }
    free(b.p);
    return ok || no_pudo(r);
}

/* Un repositorio recién creado no tiene ni una rama: se le pone un archivo. */
static bool estrena(CURL *c, Buf *o)
{
    char path[260];
    snprintf(path, sizeof(path), "/repos/%s/git/trees/%s", E.repo, E.rama);
    long r = pide(c, "GET", path, NULL, 0, o);
    if (r == 200) {
        return true;
    }
    if (r != 404 && r != 409) {
        return no_pudo(r);
    }
    static const char b[] = "{\"message\":\"XboxNX\",\"content\":\"WGJveE5YCg==\"}";
    snprintf(path, sizeof(path), "/repos/%s/contents/" NOM_REG, E.repo);
    r = pide(c, "PUT", path, b, sizeof(b) - 1, o);
    return r == 201 || no_pudo(r);
}

static void (*g_tapa)(uint8_t *p, size_t n); /* v0.20.52 */
void env_tapa(void (*fn)(uint8_t *p, size_t n)) { g_tapa = fn; }

/* ---- v0.20.56: la captura
 *
 * Son ~20 MB, y con un internet lento tardan más que la partida: hasta ahora los
 * registros esperaban a que ella terminara, y al cerrar XboxNX se perdía. Ahora
 * los registros van antes; ella se deja preparada en la SD (comprimida, en
 * pedazos y sin lo de la consola: en otra sesión ya no se sabría qué tapar) y se
 * manda de a un pedazo, anotando los que ya están: al volver a abrir, sigue. */
#define NOTA "envio_captura.txt"
#define MARGEN 64 /* lo que haya que tapar entre dos pedazos se ve entero en los dos */

static void pedazo_en(char *o, size_t n, size_t i)
{
    char f[40];
    snprintf(f, sizeof(f), "envio_captura_%u.gz", (unsigned)i);
    path_of(o, n, f);
}

/* [desde, desde + n) de un archivo, comprimido (gzip); tapar: es la RAM del juego */
static bool comprime(const char *path, long desde, long n, Buf *b, bool tapar)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    const long ini = desde > MARGEN ? desde - MARGEN : 0;
    uint8_t *in = malloc((size_t)(n + 2 * MARGEN));
    z_stream z = {0};
    bool ok = in && !fseek(f, ini, SEEK_SET);
    size_t hay = ok ? fread(in, 1, (size_t)(desde - ini + n + MARGEN), f) : 0;
    fclose(f);
    ok = ok && hay >= (size_t)(desde - ini);
    if (ok && tapar && g_tapa) {
        g_tapa(in, hay);
    }
    size_t q = ok ? hay - (size_t)(desde - ini) : 0;
    q = q > (size_t)n ? (size_t)n : q;
    ok = ok && deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK;
    if (ok) {
        unsigned char out[4096];
        for (size_t k = 0; ok && (k < q || !k);) {
            size_t v = q - k > 65536 ? 65536 : q - k;
            z.next_in = in + (desde - ini) + k;
            z.avail_in = (unsigned)v;
            k += v ? v : 1;
            do {
                z.next_out = out;
                z.avail_out = sizeof(out);
                deflate(&z, k >= q ? Z_FINISH : Z_NO_FLUSH);
                ok = add(b, out, sizeof(out) - z.avail_out) && !atomic_load(&E.stop);
            } while (ok && z.avail_out == 0);
        }
        deflateEnd(&z);
    }
    free(in);
    return ok;
}

static bool nota_pon(char sha[NNOM][41])
{
    char p[256];
    path_of(p, sizeof(p), NOTA);
    FILE *f = fopen(p, "wb");
    if (!f) {
        return false;
    }
    for (size_t i = 1; i < NNOM; i++) { /* "-": falta; ".": no hay ese pedazo */
        fprintf(f, "%s\n", sha[i][0] ? sha[i] : "-");
    }
    bool ok = fclose(f) == 0;
#ifdef __SWITCH__
    fsdevCommitDevice("sdmc");
#endif
    return ok;
}

static bool nota_lee(char sha[NNOM][41])
{
    char p[256];
    memset(sha, 0, NNOM * 41);
    path_of(p, sizeof(p), NOTA);
    FILE *f = fopen(p, "rb");
    bool ok = f != NULL;
    for (size_t i = 1; ok && i < NNOM; i++) {
        ok = fscanf(f, "%40s", sha[i]) == 1 && (strlen(sha[i]) == 40 || !strcmp(sha[i], "-") || !strcmp(sha[i], "."));
        if (ok && sha[i][0] == '-') {
            sha[i][0] = 0;
        }
    }
    if (f) {
        fclose(f);
    }
    return ok;
}

static void captura_borra(void)
{
    char p[256];
    path_of(p, sizeof(p), NOTA);
    remove(p);
    for (size_t i = 1; i < NNOM; i++) {
        pedazo_en(p, sizeof(p), i);
        remove(p);
    }
}

/* la captura recién hecha, a la SD: lista para mandar */
static bool captura_prepara(const char *cap)
{
    static const char *const partes[] = {NULL, "cuadro.bin", "cuadro_estado.bin", "cuadro_ram.bin"};
    char sha[NNOM][41], q[320], p[256];
    memset(sha, 0, sizeof(sha));
    captura_borra();
    cambia(ENV_ENVIANDO, "Preparando la captura...");
    bool ok = true;
    for (size_t i = 1; ok && i < NNOM; i++) {
        struct stat st;
        snprintf(q, sizeof(q), "%s/%s", cap, partes[i < NRAM ? i : NRAM]);
        const long desde = i < NRAM ? 0 : (long)(i - NRAM) * PEDAZO;
        if (stat(q, &st) != 0 || (desde && desde >= (long)st.st_size)) {
            strcpy(sha[i], ".");
            continue;
        }
        /* el último pedazo se lleva lo que quede */
        const long n = i < NRAM || i == NNOM - 1 || desde + PEDAZO > (long)st.st_size ? (long)st.st_size - desde : PEDAZO;
        Buf z = {0};
        ok = comprime(q, desde, n, &z, i >= NRAM);
        pedazo_en(p, sizeof(p), i);
        FILE *f = ok ? fopen(p, "wb") : NULL;
        ok = f && fwrite(z.p, 1, z.n, f) == z.n;
        ok = f && fclose(f) == 0 && ok;
        free(z.p);
    }
    ok = ok && nota_pon(sha);
    if (!ok) {
        captura_borra();
    }
    return ok;
}

/* los pedazos que falten; entre uno y otro, si hay registros nuevos, ellos primero */
static bool captura_sube(CURL *c, Buf *o, char sha[NNOM][41])
{
    unsigned total = 0, va = 0;
    for (size_t i = 1; i < NNOM; i++) {
        total += sha[i][0] != '.';
    }
    for (size_t i = 1; i < NNOM; i++) {
        va += sha[i][0] != '.';
        if (sha[i][0]) {
            continue;
        }
        if (atomic_load(&E.otra) || atomic_load(&E.stop)) {
            return !atomic_load(&E.stop); /* se sigue en la vuelta que viene */
        }
        char p[256];
        struct stat st;
        pedazo_en(p, sizeof(p), i);
        FILE *f = stat(p, &st) == 0 ? fopen(p, "rb") : NULL;
        void *b = f ? malloc((size_t)st.st_size + 1) : NULL;
        const size_t n = b ? fread(b, 1, (size_t)st.st_size, f) : 0;
        if (f) {
            fclose(f);
        }
        if (!b || n != (size_t)st.st_size) {
            free(b);
            captura_borra();
            cambia(ENV_ERROR, "La captura no se pudo leer de la SD");
            return false;
        }
        long r = 0;
        for (int k = 0; k < 3 && r != 201 && !atomic_load(&E.stop); k++) {
            cambia(ENV_ENVIANDO, "Enviando la captura a tu GitHub (%u de %u)...", va, total);
            r = sube_uno(c, b, n, o, sha[i]);
        }
        free(b);
        if (r != 201) {
            sha[i][0] = 0;
            return no_pudo(r);
        }
        nota_pon(sha);
        /* v0.20.58: lo chico (el cuadro y el estado) se ve enseguida: la RAM son 20 MB,
         * y con un internet lento tarda más que la partida */
        if (i == NRAM - 1) {
            char ya[NNOM][41];
            memset(ya, 0, sizeof(ya));
            for (size_t k = 1; k < NRAM; k++) {
                if (sha[k][0] != '.') {
                    memcpy(ya[k], sha[k], 41);
                }
            }
            if (!publica(c, o, ya, true)) {
                return false;
            }
        }
    }
    for (size_t i = 1; i < NNOM; i++) {
        if (sha[i][0] == '.') {
            sha[i][0] = 0;
        }
    }
    if (!publica(c, o, sha, true)) {
        if (E.repo[0] == 0) { /* GitHub contestó que no: por si ya no tiene los pedazos, todos otra vez */
            char q[NNOM][41];
            if (nota_lee(q)) {
                for (size_t i = 1; i < NNOM; i++) {
                    q[i][q[i][0] != '.' ? 0 : 1] = 0;
                }
                nota_pon(q);
            }
        }
        return false;
    }
    captura_borra();
    return true;
}

static bool sube(void)
{
    char p[256], cap[256], sha[NNOM][41];
    struct stat st;
    Buf reg = {0}, o = {0};
    pthread_mutex_lock(&E.lock);
    memcpy(cap, E.cap, sizeof(cap));
    pthread_mutex_unlock(&E.lock);
    if (cap[0]) {
        captura_prepara(cap);
        pthread_mutex_lock(&E.lock);
        if (!strcmp(cap, E.cap)) {
            E.cap[0] = 0;
        }
        pthread_mutex_unlock(&E.lock);
    }
    const bool foto = nota_lee(sha);
    path_of(p, sizeof(p), "por_enviar.txt");
    bool hay = stat(p, &st) == 0 && st.st_size > 0 && (size_t)st.st_size <= PEND_MAX;
    if (!hay && !foto) {
        return true;
    }
    cambia(ENV_ENVIANDO, "Enviando los registros a tu GitHub...");
    if (hay) {
        FILE *f = fopen(p, "rb");
        reg.p = f ? malloc((size_t)st.st_size) : NULL;
        reg.n = reg.p ? fread(reg.p, 1, (size_t)st.st_size, f) : 0;
        if (f) {
            fclose(f);
        }
        if (reg.n != (size_t)st.st_size) {
            free(reg.p);
            cambia(ENV_ERROR, "Registros: no se pudo leer por_enviar.txt");
            return false;
        }
    }
    CURL *c = act_red() ? curl_easy_init() : NULL;
    bool ok = c ? E.repo[0] || busca_repo(c, &o) : sin_red();
    ok = ok && estrena(c, &o);
    if (ok && hay) { /* v0.20.56: ellos primero, y ya quedan publicados */
        char s0[NNOM][41];
        memset(s0, 0, sizeof(s0));
        long r = sube_uno(c, reg.p, reg.n, &o, s0[0]);
        ok = (r == 201 || no_pudo(r)) && publica(c, &o, s0, false);
        if (ok) {
            remove(p);
#ifdef __SWITCH__
            fsdevCommitDevice("sdmc");
#endif
        }
    }
    free(reg.p);
    ok = ok && (!foto || captura_sube(c, &o, sha));
    if (c) {
        curl_easy_cleanup(c);
    }
    free(o.p);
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
    E.cap[0] = 0;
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
    char q[256];
    path_of(q, sizeof(q), NOTA); /* v0.20.56: o una captura a medio mandar */
    if ((stat(p, &st) == 0 && st.st_size > 0) || stat(q, &st) == 0) {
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

bool env_captura(const char *dir)
{
    if (!E.hay) {
        return false;
    }
    pthread_mutex_lock(&E.lock);
    snprintf(E.cap, sizeof(E.cap), "%s", dir);
    pthread_mutex_unlock(&E.lock);
    return env_enviar("una captura");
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
