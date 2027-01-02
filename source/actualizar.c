/* v0.20.16: las versiones publicadas (actualizar.h).
 *
 * La lista sale de la API de GitHub y el archivo de la descarga de esa
 * versión, siempre por HTTPS y comprobando el certificado. Lo bajado se guarda
 * al lado (.nuevo) y solo reemplaza al .nro si el tamaño, la firma SHA-256 que
 * da GitHub y la cabecera están bien. El de antes queda como .anterior. */
#include "actualizar.h"
#include "idioma.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <switch.h>
#include "net.h"
#endif

/* ------------------------------------------------------------ SHA-256 */

typedef struct {
    uint32_t h[8];
    uint8_t b[64];
    uint64_t n;
} Sha;

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha_block(Sha *s, const uint8_t *p)
{
    uint32_t w[64], a[8];
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + (ROR(x, 7) ^ ROR(x, 18) ^ x >> 3) + w[i - 7] + (ROR(y, 17) ^ ROR(y, 19) ^ y >> 10);
    }
    memcpy(a, s->h, sizeof(a));
    for (int i = 0; i < 64; i++) {
        uint32_t t = a[7] + (ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + K[i] + w[i];
        uint32_t u = (ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
        memmove(a + 1, a, 7 * sizeof(a[0]));
        a[4] += t;
        a[0] = t + u;
    }
    for (int i = 0; i < 8; i++) {
        s->h[i] += a[i];
    }
}

static void sha_init(Sha *s)
{
    static const uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h, sizeof(h));
    s->n = 0;
}

static void sha_add(Sha *s, const uint8_t *p, size_t n)
{
    while (n) {
        size_t at = (size_t)(s->n & 63), k = 64 - at < n ? 64 - at : n;
        memcpy(s->b + at, p, k);
        s->n += k, p += k, n -= k;
        if (!(s->n & 63)) {
            sha_block(s, s->b);
        }
    }
}

static void sha_end(Sha *s, uint8_t out[32])
{
    uint64_t bits = s->n * 8;
    uint8_t z = 0x80, len[8];
    sha_add(s, &z, 1);
    for (z = 0; (s->n & 63) != 56;) {
        sha_add(s, &z, 1);
    }
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha_add(s, len, 8);
    for (int i = 0; i < 32; i++) {
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i & 3)));
    }
}

void act_sha256(const void *p, size_t n, uint8_t out[32])
{
    Sha s;
    sha_init(&s);
    sha_add(&s, p, n);
    sha_end(&s, out);
}

/* --------------------------------------------------- la lista de versiones */

/* Un texto JSON a o (lo que no quepa se corta); p, en la comilla. Devuelve lo que sigue. */
static const char *js_str(const char *p, const char *e, char *o, size_t cap)
{
    size_t n = 0;
    for (p++; p < e && *p != '"'; p++) {
        char c = *p;
        if (c == '\\' && p + 1 < e) {
            c = *++p;
        }
        if (n + 1 < cap) {
            o[n++] = c;
        }
    }
    o[n] = 0;
    return p < e ? p + 1 : e;
}

static bool version_ok(const char *v)
{
    int dots = 0;
    if (*v < '0' || *v > '9' || strlen(v) > 20) {
        return false;
    }
    for (; *v; v++) {
        if (*v == '.') {
            dots++;
        } else if (*v < '0' || *v > '9') {
            return false;
        }
    }
    return dots >= 1;
}

/* [ { "tag_name": .., "assets": [ { "name", "size", "digest",
 * "browser_download_url" } ] } ]: por profundidad, sin mirar lo demás. */
int act_leer_lista(const char *p, size_t len, const char *asset, ActVersion *v, int max)
{
    const char *e = p + len;
    char key[40] = "", s[256], tag[32] = "", date[16] = "", name[64] = "", url[200] = "", dig[80] = "";
    unsigned long size = 0;
    bool in_assets = false, bad = false, found = false;
    ActVersion cur;
    int depth = 0, n = 0;
    memset(&cur, 0, sizeof(cur));
    while (p < e) {
        char c = *p;
        if (c == '{' || c == '[') {
            depth++;
            if (depth == 2 && c == '{') {
                tag[0] = date[0] = 0;
                bad = found = false;
            } else if (depth == 3 && c == '[') {
                in_assets = !strcmp(key, "assets");
            } else if (depth == 4 && c == '{' && in_assets) {
                name[0] = url[0] = dig[0] = 0;
                size = 0;
            }
            key[0] = 0;
            p++;
        } else if (c == '}' || c == ']') {
            char pre[128];
            snprintf(pre, sizeof(pre), "https://github.com/%s/releases/download/", ACT_REPO);
            if (depth == 4 && c == '}' && in_assets && !strcmp(name, asset) && !strncmp(url, pre, strlen(pre)) && size > 0x1000 &&
                size < 200u << 20) {
                found = true;
                snprintf(cur.url, sizeof(cur.url), "%s", url);
                cur.size = (uint32_t)size;
                cur.sha_ok = !strncmp(dig, "sha256:", 7) && strlen(dig) == 71;
                for (int i = 0; cur.sha_ok && i < 32; i++) {
                    unsigned x;
                    cur.sha_ok = sscanf(dig + 7 + i * 2, "%2x", &x) == 1;
                    cur.sha[i] = (uint8_t)x;
                }
            } else if (depth == 3 && c == ']') {
                in_assets = false;
            } else if (depth == 2 && c == '}' && found && !bad && n < max) {
                const char *t = tag[0] == 'v' ? tag + 1 : tag;
                if (version_ok(t)) {
                    snprintf(cur.version, sizeof(cur.version), "%.20s", t);
                    snprintf(cur.date, sizeof(cur.date), "%.10s", date);
                    v[n++] = cur;
                }
            }
            depth--;
            p++;
        } else if (c == '"') {
            p = js_str(p, e, s, sizeof(s));
            while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) {
                p++;
            }
            if (p < e && *p == ':') {
                snprintf(key, sizeof(key), "%.39s", s);
                p++;
                continue;
            }
            if (depth == 2 && !strcmp(key, "tag_name")) {
                snprintf(tag, sizeof(tag), "%.31s", s);
            } else if (depth == 2 && !strcmp(key, "published_at")) {
                snprintf(date, sizeof(date), "%.10s", s);
            } else if (depth == 4 && in_assets && !strcmp(key, "name")) {
                snprintf(name, sizeof(name), "%.63s", s);
            } else if (depth == 4 && in_assets && !strcmp(key, "browser_download_url")) {
                snprintf(url, sizeof(url), "%.199s", s);
            } else if (depth == 4 && in_assets && !strcmp(key, "digest")) {
                snprintf(dig, sizeof(dig), "%.79s", s);
            }
            key[0] = 0;
        } else {
            if (depth == 4 && in_assets && !strcmp(key, "size") && c >= '0' && c <= '9') {
                size = 0;
                while (p < e && *p >= '0' && *p <= '9') {
                    size = size * 10 + (unsigned long)(*p++ - '0');
                }
                key[0] = 0;
                continue;
            }
            if (depth == 2 && c == 't' && (!strcmp(key, "draft") || !strcmp(key, "prerelease"))) {
                bad = true;
            }
            p++;
        }
    }
    /* la más nueva primero, por número */
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0 && act_comparar(v[j].version, v[j - 1].version) > 0; j--) {
            ActVersion t = v[j];
            v[j] = v[j - 1], v[j - 1] = t;
        }
    }
    return n;
}

int act_comparar(const char *a, const char *b)
{
    while (*a || *b) {
        char *x, *y;
        long i = strtol(a, &x, 10), j = strtol(b, &y, 10);
        if (i != j) {
            return i > j ? 1 : -1;
        }
        if (x == a && y == b) {
            break;
        }
        a = *x == '.' ? x + 1 : x;
        b = *y == '.' ? y + 1 : y;
    }
    return 0;
}

/* ----------------------------------------------------------- el trabajo */

static struct {
    char path[256], asset[48], version[24], put[24];
    ActVersion v[ACT_MAX];
    int n, job;
    char err[160];
    atomic_int estado, stop, n_ok;
    atomic_uint avance, cambios;
    pthread_t th;
    bool running, curl;
} A;

static void cambia(ActEstado e)
{
    atomic_store(&A.estado, e);
    atomic_fetch_add(&A.cambios, 1);
}

static int falla(const char *s)
{
    snprintf(A.err, sizeof(A.err), "%s", s);
    return -1;
}

typedef struct {
    char *mem;
    size_t n, cap;
    FILE *f;
    Sha sha;
    uint32_t size;
    bool lleno;
} Salida;

static size_t recibe(char *p, size_t a, size_t b, void *u)
{
    Salida *s = u;
    size_t n = a * b;
    if (atomic_load(&A.stop)) {
        return 0;
    }
    if (s->f) {
        if (s->n + n > s->size) {
            return 0;
        }
        if (fwrite(p, 1, n, s->f) != n) {
            s->lleno = true;
            return 0;
        }
        sha_add(&s->sha, (const uint8_t *)p, n);
        s->n += n;
        unsigned v = (unsigned)((uint64_t)s->n * 1000 / s->size);
        if (v / 10 != atomic_load(&A.avance) / 10) {
            atomic_fetch_add(&A.cambios, 1);
        }
        atomic_store(&A.avance, v);
        return n;
    }
    if (s->n + n + 1 > s->cap) {
        size_t c = (s->n + n + 1) * 2;
        char *m = c <= 8u << 20 ? realloc(s->mem, c) : NULL;
        if (!m) {
            return 0;
        }
        s->mem = m, s->cap = c;
    }
    memcpy(s->mem + s->n, p, n);
    s->n += n;
    return n;
}

static int progreso(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)u, (void)a, (void)b, (void)c, (void)d;
    return atomic_load(&A.stop);
}

static int pide(const char *url, Salida *s)
{
    CURL *c = curl_easy_init();
    struct curl_slist *h = NULL;
    long code = 0;
    if (!c) {
        return falla("no se pudo preparar la conexión");
    }
    if (!s->f) {
        h = curl_slist_append(h, "Accept: application/vnd.github+json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "XboxNX");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 200L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progreso);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, recibe);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    CURLcode r = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (atomic_load(&A.stop)) {
        return falla("cancelado");
    }
    if (r == CURLE_OK) {
        return 0;
    }
    if (s->lleno) {
        return falla("no se pudo escribir en la tarjeta SD (¿llena?)");
    }
    if (r == CURLE_HTTP_RETURNED_ERROR) {
        snprintf(A.err, sizeof(A.err), code == 403 || code == 429 ? TR("GitHub pide esperar un rato (%ld)") : TR("GitHub contestó con un error (%ld)"), code);
        return -1;
    }
    snprintf(A.err, sizeof(A.err), "%s: %.100s", r == CURLE_COULDNT_RESOLVE_HOST || r == CURLE_COULDNT_CONNECT ? TR("sin conexión con GitHub") :
             TR("se cortó la conexión"), curl_easy_strerror(r));
    return -1;
}

static int busca(void)
{
    Salida s = {0};
    int r = pide("https://api.github.com/repos/" ACT_REPO "/releases?per_page=40", &s);
    if (r == 0) {
        A.n = act_leer_lista(s.mem ? s.mem : "", s.n, A.asset, A.v, ACT_MAX);
        r = A.n ? 0 : falla("GitHub no dio ninguna versión");
    }
    free(s.mem);
    return r;
}

static int instala(const ActVersion *v)
{
    char nuevo[272], ant[272];
    struct stat st;
    Salida s = {0};
    uint8_t sha[32], cab[4] = {0};
    if (!v->sha_ok) {
        return falla("GitHub no dio la firma de esta versión: no se instala");
    }
    snprintf(nuevo, sizeof(nuevo), "%s.nuevo", A.path);
    snprintf(ant, sizeof(ant), "%s.anterior", A.path);
    s.f = fopen(nuevo, "wb");
    if (!s.f) {
        return falla("no se pudo escribir en la tarjeta SD");
    }
    s.size = v->size;
    sha_init(&s.sha);
    int r = pide(v->url, &s);
    if (fclose(s.f) != 0 && r == 0) {
        r = falla("no se pudo escribir en la tarjeta SD (¿llena?)");
    }
    sha_end(&s.sha, sha);
    if (r == 0 && (s.n != v->size || memcmp(sha, v->sha, 32) != 0)) {
        r = falla("lo que se bajó no coincide con la firma de GitHub: no se instaló");
    }
    if (r == 0) { /* y en la tarjeta quedó entero, y es un .nro */
        FILE *f = fopen(nuevo, "rb");
        bool ok = f && fseek(f, 0x10, SEEK_SET) == 0 && fread(cab, 1, 4, f) == 4 && !memcmp(cab, "NRO0", 4) &&
                  fseek(f, 0, SEEK_END) == 0 && ftell(f) == (long)v->size;
        if (f) {
            fclose(f);
        }
        r = ok ? 0 : falla("el archivo bajado no es un .nro entero: no se instaló");
    }
    if (r == 0) {
        bool habia = stat(A.path, &st) == 0;
        if (habia) {
            remove(ant);
            if (rename(A.path, ant) != 0) {
                r = falla("no se pudo guardar la versión de ahora: no se cambió nada");
            }
        }
        if (r == 0 && rename(nuevo, A.path) != 0) {
            if (habia) {
                rename(ant, A.path);
            }
            r = falla("no se pudo poner la versión nueva: sigue la de ahora");
        }
    }
    if (r != 0) {
        remove(nuevo);
    } else {
        snprintf(A.put, sizeof(A.put), "%s", v->version);
    }
    return r;
}

bool act_red(void)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    bool ok = true;
    pthread_mutex_lock(&lock);
#ifdef __SWITCH__
    ok = net_sockets();
#endif
    if (ok && !A.curl) {
        ok = A.curl = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

static void *trabajo(void *u)
{
    (void)u;
    int j = A.job, r;
    if (!act_red()) {
        falla("la Switch no dejó usar la red");
        cambia(ACT_ERROR);
        return NULL;
    }
    r = j < 0 ? busca() : instala(&A.v[j]);
    if (r == 0 && j < 0) {
        atomic_store(&A.n_ok, A.n);
    }
#ifdef __SWITCH__
    if (r == 0 && j >= 0) {
        fsdevCommitDevice("sdmc");
    }
#endif
    cambia(r != 0 ? ACT_ERROR : j < 0 ? ACT_LISTA : ACT_INSTALADA);
    return NULL;
}

static bool lanza(int job, ActEstado e)
{
    ActEstado a = act_estado();
    if (a == ACT_BUSCANDO || a == ACT_BAJANDO) {
        return false;
    }
    if (A.running) {
        pthread_join(A.th, NULL);
        A.running = false;
    }
    A.job = job;
    A.err[0] = 0;
    atomic_store(&A.stop, 0);
    atomic_store(&A.avance, 0);
    cambia(e);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 0x40000);
    A.running = pthread_create(&A.th, &at, trabajo, NULL) == 0;
    pthread_attr_destroy(&at);
    if (!A.running) {
        falla("no se pudo empezar");
        cambia(ACT_ERROR);
    }
    return A.running;
}

void act_init(const char *path, const char *asset, const char *version)
{
    snprintf(A.path, sizeof(A.path), "%s", path);
    snprintf(A.asset, sizeof(A.asset), "%s", asset);
    snprintf(A.version, sizeof(A.version), "%s", version);
}

bool act_buscar(void)
{
    if (act_estado() != ACT_BUSCANDO && act_estado() != ACT_BAJANDO) {
        atomic_store(&A.n_ok, 0);
    }
    return lanza(-1, ACT_BUSCANDO);
}

bool act_instalar(int i) { return i >= 0 && i < act_cuantas() && lanza(i, ACT_BAJANDO); }

void act_parar(void)
{
    atomic_store(&A.stop, 1);
    if (A.running) {
        pthread_join(A.th, NULL);
        A.running = false;
    }
}

void act_exit(void)
{
    act_parar();
    if (A.curl) {
        curl_global_cleanup();
        A.curl = false;
    }
}

ActEstado act_estado(void) { return (ActEstado)atomic_load(&A.estado); }
int act_cuantas(void) { return atomic_load(&A.n_ok); }
const ActVersion *act_version(int i) { return i >= 0 && i < act_cuantas() ? &A.v[i] : NULL; }
const char *act_nueva(void) { return act_cuantas() && !A.put[0] && act_comparar(A.v[0].version, A.version) > 0 ? A.v[0].version : NULL; }
const char *act_path(void) { return A.path; }
const char *act_instalada(void) { return A.put[0] && act_estado() != ACT_BAJANDO ? A.put : NULL; }
unsigned act_avance(void) { return atomic_load(&A.avance); }
const char *act_error(void) { return A.err; }
unsigned act_cambios(void) { return atomic_load(&A.cambios); }
