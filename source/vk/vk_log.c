/*
 * XboxNX — v0.20.18: vulkan.txt (ver vk_log.h).
 */
#if defined(XBOXNX_VULKAN)

#include "vk_log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HEAD 6144      /* el arranque se guarda siempre */
#define TAIL 122880    /* y lo último, en redondo (v0.20.22: con el tiempo de cada dibujo) */
#define MAX_WRITES 60  /* de errores, en toda la sesión */

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_head[HEAD], s_tail[TAIL];
static size_t s_head_n, s_tail_at, s_tail_n;
static uint64_t s_t0;
static unsigned s_errors, s_writes;
static bool s_dirty;
static char s_last[200]; /* la línea de antes, sin la hora */
static unsigned s_again;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void put(const char *s, size_t n)
{
    if (s_head_n + n <= HEAD && !s_tail_n) {
        memcpy(s_head + s_head_n, s, n);
        s_head_n += n;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        s_tail[s_tail_at] = s[i];
        s_tail_at = (s_tail_at + 1) % TAIL;
    }
    s_tail_n = s_tail_n + n > TAIL ? TAIL : s_tail_n + n;
}

static void put_again(void)
{
    if (s_again) {
        char b[64];
        int n = snprintf(b, sizeof b, "          (otras %u veces)\n", s_again);
        put(b, (size_t)n);
        s_again = 0;
    }
}

static const char *path_of(const char *path)
{
    const char *e = path ? path : getenv("XBOXNX_VK_REGISTRO");
#if defined(__SWITCH__)
    return e ? e : "sdmc:/switch/XboxNX/vulkan.txt";
#else
    return e; /* en la PC, solo si se pide */
#endif
}

/* con s_lock */
static bool save(const char *path)
{
    path = path_of(path);
    FILE *f = path ? fopen(path, "w") : NULL;
    if (!f) {
        return false;
    }
    put_again();
    fwrite(s_head, 1, s_head_n, f);
    if (s_tail_n) {
        if (s_tail_n == TAIL) {
            fprintf(f, "\n[...]\n");
        }
        size_t at = (s_tail_at + TAIL - s_tail_n) % TAIL, first = TAIL - at < s_tail_n ? TAIL - at : s_tail_n;
        fwrite(s_tail + at, 1, first, f);
        fwrite(s_tail, 1, s_tail_n - first, f);
    }
    fclose(f);
    s_dirty = false;
    return true;
}

static void say(bool error, const char *fmt, va_list ap)
{
    char b[640];
    int n = vsnprintf(b, sizeof b - 2, fmt, ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof b - 3) {
        n = (int)sizeof b - 3;
    }
    if (!n || b[n - 1] != '\n') {
        b[n++] = '\n';
        b[n] = 0;
    }
#if !defined(__SWITCH__)
    fputs(b, stderr);
#endif
    pthread_mutex_lock(&s_lock);
    if (!s_t0) {
        s_t0 = now_ms();
    }
    s_errors += error;
    s_dirty = true;
    if (!strncmp(s_last, b, sizeof s_last - 1)) {
        s_again++;
    } else {
        char h[32];
        uint64_t t = now_ms() - s_t0;
        put_again();
        snprintf(s_last, sizeof s_last, "%s", b);
        int k = snprintf(h, sizeof h, "%5u.%03u %s ", (unsigned)(t / 1000), (unsigned)(t % 1000), error ? "!!" : " ");
        put(h, (size_t)k);
        put(b, (size_t)n);
        if (error && s_writes < MAX_WRITES) {
            s_writes++;
            save(NULL);
        }
    }
    pthread_mutex_unlock(&s_lock);
}

void vk_say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say(false, fmt, ap);
    va_end(ap);
}

void vk_say_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    say(true, fmt, ap);
    va_end(ap);
}

bool vk_log_save(const char *path)
{
    pthread_mutex_lock(&s_lock);
    bool ok = path || s_dirty ? save(path) : false;
    pthread_mutex_unlock(&s_lock);
    return ok;
}

unsigned vk_log_errors(void) { return s_errors; }

#endif /* XBOXNX_VULKAN */
