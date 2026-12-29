/*
 * XboxNX — etapa 5: muestreo del tiempo del hilo principal.
 *
 * Un hilo aparte (núcleo 2) mira cada ~250 µs qué bloque del JIT corre
 * (Cpu.jit_cur, que el código traducido escribe al entrar a cada bloque) o,
 * fuera del JIT, en qué parte está (prof.h). Cada ~30 s escribe en
 * sdmc:/switch/XboxNX/perfil.txt los bloques donde más tiempo se va, con los
 * bytes de su código x86: así se sabe qué optimizar con datos de la Switch.
 */
#include "sampler.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "prof.h"
#include "gpu.h"
#include "hw.h"

#ifdef __SWITCH__
#include <switch.h>
#include <sys/stat.h>
#define PERFIL_FILE "sdmc:/switch/XboxNX/perfil.txt"
#define PILAS_FILE "sdmc:/switch/XboxNX/perfil_gpu.txt"
#endif

#define HSIZE 8192u

typedef struct {
    uint32_t eip, n;
} Slot;

static Slot g_h[HSIZE];
static uint32_t g_total, g_out[PROF_N + 1], g_zh[Z_N];
static uint32_t g_pz[Z_N], g_pn, g_pbusy; /* v0.18.95: el hilo del push buffer */
static uint32_t g_gz[Z_N + 1], g_gn; /* el hilo de la GPU: por zona, [Z_N] sin trabajo */
static const uint32_t *const volatile *g_cur;
static Vm *g_vm;
static const char *g_version;

/* lo mismo desde el principio (no se borra cada 30 s): para el perfil del
 * JIT al salir (cpu_profile_w) */
#define ASIZE 32768u
static Slot g_all[ASIZE];

static void add_all(uint32_t eip)
{
    unsigned h = (eip * 2654435761u) >> 17;
    for (unsigned i = 0; i < 64; i++) {
        Slot *s = &g_all[(h + i) & (ASIZE - 1)];
        if (s->eip == eip) {
            s->n++;
            return;
        }
        if (!s->eip) {
            s->eip = eip;
            s->n = 1;
            return;
        }
    }
}

/* v0.18.68: los n bloques con más muestras desde el principio (para
 * resumen.txt); devuelve cuántos y el total de muestras en bloques. */
unsigned sampler_top(unsigned n, uint32_t *eip, uint32_t *cnt, uint64_t *total)
{
    unsigned k = 0;
    uint64_t t = 0;
    for (unsigned i = 0; i < ASIZE; i++) {
        const Slot *s = &g_all[i];
        if (!s->eip) {
            continue;
        }
        t += s->n;
        unsigned j = k < n ? k++ : n;
        if (j == n && (n == 0 || s->n <= cnt[n - 1])) {
            continue;
        }
        if (j == n) {
            j = n - 1;
        }
        while (j > 0 && cnt[j - 1] < s->n) {
            eip[j] = eip[j - 1];
            cnt[j] = cnt[j - 1];
            j--;
        }
        eip[j] = s->eip;
        cnt[j] = s->n;
    }
    *total = t;
    return k;
}

uint32_t sampler_hits(uint32_t eip)
{
    unsigned h = (eip * 2654435761u) >> 17;
    for (unsigned i = 0; i < 64; i++) {
        const Slot *s = &g_all[(h + i) & (ASIZE - 1)];
        if (s->eip == eip) {
            return s->n;
        }
        if (!s->eip) {
            return 0;
        }
    }
    return 0;
}

/* v0.20.25: las últimas miradas: el bloque, o la parte (menos de PROF_N + 1) */
#define RN 16384u
static uint32_t g_r[RN], g_rt[RN]; /* rt: en ms */
static volatile uint32_t g_rn;

static void reciente(uint32_t que, uint32_t ms)
{
    uint32_t i = g_rn & (RN - 1);
    g_r[i] = que, g_rt[i] = ms;
    g_rn++;
}

void sampler_reciente(unsigned ms, char *out, unsigned n)
{
    static Slot h[2048];
    uint32_t rn = g_rn, van = rn < RN ? rn : RN, tot = 0, jit = 0, ker = 0, k = 0, fin = van ? g_rt[(rn - 1) & (RN - 1)] : 0;
    memset(h, 0, sizeof h);
    for (; k < van; k++) {
        uint32_t i = (rn - 1 - k) & (RN - 1), q = g_r[i];
        if (fin - g_rt[i] > ms) {
            break;
        }
        tot++;
        if (q <= PROF_N) {
            ker += q == PROF_KERNEL;
            continue;
        }
        jit++;
        for (uint32_t j = (q * 2654435761u) >> 21, m = 0; m < 32; m++, j = (j + 1) & 2047) {
            if (!h[j].n || h[j].eip == q) {
                h[j].eip = q, h[j].n++;
                break;
            }
        }
    }
    if (!tot) {
        snprintf(out, n, "sin miradas");
        return;
    }
    int o = snprintf(out, n, "el juego: %u%% su código, %u%% kernel, %u%% esperando;", jit * 100 / tot, ker * 100 / tot, (tot - jit - ker) * 100 / tot);
    for (int v = 0; v < 8 && o > 0 && o < (int)n - 20; v++) {
        Slot *b = NULL;
        for (int j = 0; j < 2048; j++) {
            if (h[j].n && (!b || h[j].n > b->n)) {
                b = &h[j];
            }
        }
        if (!b || b->n * 100 < tot) { /* menos del 1 % no dice nada */
            break;
        }
        o += snprintf(out + o, n - (unsigned)o, " %06X %u%%", b->eip, b->n * 100 / tot);
        b->n = 0;
    }
}

static void add(uint32_t eip)
{
    add_all(eip);
    unsigned h = (eip * 2654435761u) >> 19;
    for (unsigned i = 0; i < HSIZE; i++) {
        Slot *s = &g_h[(h + i) & (HSIZE - 1)];
        if (s->eip == eip) {
            s->n++;
            return;
        }
        if (!s->eip) {
            s->eip = eip;
            s->n = 1;
            return;
        }
    }
}

#ifdef __SWITCH__
static Thread g_thr;
static volatile bool g_on;

/* ---- caja negra ---- */
#define CN_FILE "sdmc:/switch/XboxNX/caja_negra.txt"
#define CN_LINES 60
#define CN_W 240
static void (*g_status)(char *out, unsigned n);
static char g_cn[CN_LINES][CN_W];
static unsigned g_cn_n; /* líneas escritas en total */
static FILE *g_cnf;

void sampler_set_status(void (*fn)(char *out, unsigned n)) { g_status = fn; }

/* Las últimas líneas, de la más vieja a la más nueva, a la SD. Tamaño fijo:
 * se escribe encima sin cambiar el largo del archivo. */
static void cn_write(const char *last)
{
    if (!g_cnf) {
        g_cnf = fopen(CN_FILE, "w");
        if (!g_cnf) {
            return;
        }
        setvbuf(g_cnf, NULL, _IOFBF, 16384);
    }
    static char buf[CN_LINES * CN_W + 800];
    int o = snprintf(buf, 400, "XboxNX v%s · caja negra: el estado cada segundo (la última línea es lo último antes de cerrar)\n",
                     g_version ? g_version : "?");
    unsigned n = g_cn_n < CN_LINES ? g_cn_n : CN_LINES;
    for (unsigned i = 0; i < n; i++) {
        const char *l = g_cn[(g_cn_n - n + i) % CN_LINES];
        size_t len = strnlen(l, CN_W - 1);
        memcpy(buf + o, l, len);
        o += (int)len;
        buf[o++] = '\n';
    }
    if (last) {
        o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s\n", last);
    }
    /* relleno hasta el tamaño máximo: así no quedan restos de una escritura anterior */
    size_t full = sizeof(buf) - 1;
    memset(buf + o, ' ', full - (size_t)o);
    buf[full - 1] = '\n';
    fseek(g_cnf, 0, SEEK_SET);
    fwrite(buf, 1, full, g_cnf);
    fflush(g_cnf);
}

static void cn_tick(void)
{
    char *l = g_cn[g_cn_n % CN_LINES];
    l[0] = 0;
    if (g_status) {
        g_status(l, CN_W);
    }
    g_cn_n++;
    cn_write(NULL);
}

void sampler_mark_clean(const char *end)
{
    if (g_on || !g_cn_n) {
        return; /* primero sampler_stop; sin juego no hubo caja negra */
    }
    /* v0.18.87: si el juego se detuvo solo, por qué (la app sí salió bien) */
    char last[256];
    if (end && end[0]) {
        snprintf(last, sizeof(last), "el juego terminó: %s\nfin: salida normal", end);
    } else {
        snprintf(last, sizeof(last), "fin: salida normal");
    }
    cn_write(last);
    if (g_cnf) {
        fclose(g_cnf);
        g_cnf = NULL;
    }
}

/* ---- v0.20.22: el hilo de la GPU por dentro ----
 * Una de cada 16 miradas, si está ocupado: se lo para un instante (el núcleo
 * es el mismo, así que casi siempre ya estaba parado), se leen su pc y las
 * direcciones de retorno que cuelgan de fp, y sigue. Las pilas iguales se
 * cuentan juntas; van como distancia al principio del programa, para buscarlas
 * en XboxNX_vulkan.elf (addr2line). */
#define PILA_N 10
#define PILAS 1024u
typedef struct {
    uint32_t h, n, a[PILA_N];
} Pila;
static Pila g_pilas[2][PILAS]; /* v0.20.23: [1], el del push buffer */
static uint32_t g_pi_n[2], g_pi_lost[2];
static u64 g_base, g_text;

static void pila_mira(Thread *t, int cual)
{
    Pila *g_pi = g_pilas[cual];
    static ThreadContext x;
    uint32_t a[PILA_N] = {0}, h = 2166136261u;
    unsigned n = 0;
    if (!g_base) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&pila_mira))) {
            return;
        }
        g_base = mi.addr, g_text = mi.size;
    }
    if (R_FAILED(svcSetThreadActivity(t->handle, ThreadActivity_Paused))) {
        return;
    }
    bool ok = R_SUCCEEDED(svcGetThreadContext3(&x, t->handle));
    if (ok) {
#define PILA_ADD(v) do { u64 v_ = (v) - g_base; if (n < PILA_N && v_ < g_text && (!n || a[n - 1] != (uint32_t)v_)) a[n++] = (uint32_t)v_; } while (0)
        u64 lo = (u64)(uintptr_t)t->stack_mirror, hi = lo + t->stack_sz, fp = x.fp;
        PILA_ADD(x.pc.x);
        PILA_ADD(x.lr);
        for (int i = 0; i < 16 && n < PILA_N && fp >= lo && fp + 16 <= hi && !(fp & 7); i++) {
            const u64 *f = (const u64 *)(uintptr_t)fp;
            PILA_ADD(f[1]);
            if (f[0] <= fp) {
                break;
            }
            fp = f[0];
        }
#undef PILA_ADD
    }
    svcSetThreadActivity(t->handle, ThreadActivity_Runnable);
    if (!n) {
        return;
    }
    for (unsigned i = 0; i < PILA_N; i++) {
        h = (h ^ a[i]) * 16777619u;
    }
    h |= !h;
    g_pi_n[cual]++;
    for (unsigned i = 0; i < 32; i++) {
        unsigned k = (h + i) & (PILAS - 1);
        if (!g_pi[k].h) {
            g_pi[k].h = h;
            memcpy(g_pi[k].a, a, sizeof(a));
        }
        if (g_pi[k].h == h) {
            g_pi[k].n++;
            return;
        }
    }
    g_pi_lost[cual]++;
}

/* las 70 pilas más vistas de estos 30 s */
static void pila_report(unsigned secs)
{
    static bool begun;
    FILE *f = fopen(PILAS_FILE, begun ? "a" : "w");
    if (f && !begun) {
        fprintf(f, "XboxNX v%s · el hilo de la GPU por dentro (cada ~30 s; veces que se lo vio ahí, y de adentro hacia afuera)\n",
                g_version ? g_version : "?");
        begun = true;
    }
    for (int cual = 0; cual < 2 && f; cual++) {
        Pila *g_pi = g_pilas[cual];
        if (g_pi_n[cual] <= 100) {
            continue;
        }
        fprintf(f, "\n=== %u s · %s · ocupado %.0f%% · %u miradas (%u sin lugar) ===\n", secs, cual ? "el del push buffer" : "el de la GPU",
                cual ? (g_pn ? 100.0 * g_pbusy / g_pn : 0.0) : g_gn ? 100.0 * (g_gn - g_gz[Z_N]) / g_gn : 0.0,
                (unsigned)g_pi_n[cual], (unsigned)g_pi_lost[cual]);
        for (int k = 0; k < 70; k++) {
            unsigned b = 0;
            for (unsigned i = 1; i < PILAS; i++) {
                b = g_pi[i].n > g_pi[b].n ? i : b;
            }
            if (!g_pi[b].n) {
                break;
            }
            fprintf(f, "%u", (unsigned)g_pi[b].n);
            for (int j = 0; j < PILA_N && g_pi[b].a[j]; j++) {
                fprintf(f, " %X", (unsigned)g_pi[b].a[j]);
            }
            fprintf(f, "\n");
            g_pi[b].n = 0;
        }
    }
    if (f) {
        fclose(f);
    }
    memset(g_pilas, 0, sizeof(g_pilas));
    memset(g_pi_n, 0, sizeof(g_pi_n));
    memset(g_pi_lost, 0, sizeof(g_pi_lost));
}

static void report(FILE *f, unsigned secs)
{
    fprintf(f, "\n=== %u s · %u muestras ===\n", secs, (unsigned)g_total);
    if (!g_total) {
        return;
    }
    uint32_t in_jit = 0;
    for (unsigned i = 0; i < HSIZE; i++) {
        in_jit += g_h[i].n;
    }
    fprintf(f, "Código del juego (JIT) %.1f%%; lo demás:", 100.0 * in_jit / g_total);
    for (int p = 0; p <= PROF_N; p++) {
        if (g_out[p]) {
            fprintf(f, " %s %.1f%%", p < PROF_N ? prof_name((ProfPart)p) : "otro", 100.0 * g_out[p] / g_total);
        }
    }
    fprintf(f, "\n");
    if (g_gn) {
        fprintf(f, "Hilo de la GPU (núcleo 2): ocupado %.1f%%; por pasos:", 100.0 * (g_gn - g_gz[Z_N]) / g_gn);
        for (int z = 0; z < Z_N; z++) {
            if (g_gz[z]) {
                fprintf(f, " %s %.1f%%", zone_name(z), 100.0 * g_gz[z] / g_gn);
            }
        }
        fprintf(f, "\n");
    }
    if (g_pn) {
        fprintf(f, "Hilo del push buffer (núcleo 1): ocupado %.1f%%; por pasos:", 100.0 * g_pbusy / g_pn);
        for (int z = 0; z < Z_N; z++) {
            if (g_pz[z]) {
                fprintf(f, " %s %.1f%%", zone_name(z), 100.0 * g_pz[z] / g_pn);
            }
        }
        fprintf(f, "\n");
    }
    if (g_out[PROF_GPU]) {
        fprintf(f, "GPU por pasos:");
        for (int z = 0; z < Z_N; z++) {
            if (g_zh[z]) {
                fprintf(f, " %s %.1f%%", zone_name(z), 100.0 * g_zh[z] / g_total);
            }
        }
        fprintf(f, "\n");
    }
    /* los 24 bloques con más muestras */
    for (int t = 0; t < 24; t++) {
        unsigned best = HSIZE;
        for (unsigned i = 0; i < HSIZE; i++) {
            if (g_h[i].n && (best == HSIZE || g_h[i].n > g_h[best].n)) {
                best = i;
            }
        }
        if (best == HSIZE) {
            break;
        }
        uint8_t code[96];
        memset(code, 0, sizeof(code));
        if (g_vm) {
            vm_read(g_vm, g_h[best].eip, code, sizeof(code));
        }
        fprintf(f, "%08X %5.2f%% ", (unsigned)g_h[best].eip, 100.0 * g_h[best].n / g_total);
        for (unsigned k = 0; k < sizeof(code); k++) {
            fprintf(f, "%02X", code[k]);
        }
        fprintf(f, "\n");
        g_h[best].n = 0; /* ya salió (se borra todo después) */
    }
}

/* v0.20.65: lo mismo, pero solo de los segundos lentos (de 8 a 26 cuadros): en un
 * promedio de 30 s se pierden entre los que van bien, y son los que hay que mirar */
static Slot g_lh[HSIZE];
static uint32_t g_ln, g_lesp, g_lseg, g_lflips;

static void lento_mira(uint32_t ms, unsigned cuadros)
{
    if (cuadros < 8 || cuadros >= 27) {
        return;
    }
    uint32_t rn = g_rn, van = rn < RN ? rn : RN, fin = van ? g_rt[(rn - 1) & (RN - 1)] : 0;
    g_lseg++, g_lflips += cuadros;
    for (uint32_t k = 0; k < van; k++) {
        uint32_t i = (rn - 1 - k) & (RN - 1), q = g_r[i];
        if (fin - g_rt[i] > ms) {
            break;
        }
        g_ln++;
        if (q <= PROF_N) {
            g_lesp++;
            continue;
        }
        for (uint32_t j = (q * 2654435761u) >> 19, m = 0; m < 64; m++, j = (j + 1) & (HSIZE - 1)) {
            if (!g_lh[j].n || g_lh[j].eip == q) {
                g_lh[j].eip = q, g_lh[j].n++;
                break;
            }
        }
    }
}

static void lento_report(FILE *f)
{
    if (g_ln) {
        fprintf(f, "Los %u segundos lentos de estos 30 (%.1f cuadros cada uno): %.1f%% fuera del código del juego; bloques:\n", (unsigned)g_lseg,
                (double)g_lflips / g_lseg, 100.0 * g_lesp / g_ln);
        for (int t = 0; t < 60; t++) {
            unsigned b = 0;
            for (unsigned i = 1; i < HSIZE; i++) {
                b = g_lh[i].n > g_lh[b].n ? i : b;
            }
            if (!g_lh[b].n) {
                break;
            }
            fprintf(f, " %06X %.2f%%%s", (unsigned)g_lh[b].eip, 100.0 * g_lh[b].n / g_ln, t % 10 == 9 ? "\n" : "");
            g_lh[b].n = 0;
        }
        fprintf(f, "\n");
    }
    memset(g_lh, 0, sizeof(g_lh));
    g_ln = g_lesp = g_lseg = g_lflips = 0;
}

static void thr(void *arg)
{
    (void)arg;
    FILE *f = fopen(PERFIL_FILE, "w");
    if (f) {
        fprintf(f, "XboxNX v%s · perfil del hilo principal (cada ~30 s: %% del tiempo por bloque, y 96 bytes de su código x86)\n",
                g_version ? g_version : "?");
        fclose(f);
    }
    unsigned secs = 0;
    uint64_t t0 = armGetSystemTick(), t_cn = t0;
    struct stat sp; /* para no mirar: crear sin_perfil_gpu.txt */
    const bool pilas = envIsSyscallHinted(0x32) && envIsSyscallHinted(0x33) && stat("sdmc:/switch/XboxNX/sin_perfil_gpu.txt", &sp) != 0;
    remove(PILAS_FILE);
    while (g_on) {
        svcSleepThread(250000);
        const uint32_t *cur = *g_cur; /* v0.22.14: en la cabecera del bloque traducido */
        uint32_t eip = cur ? *cur : 0;
        int p = prof_now();
        reciente(eip && (p < 0 || p == PROF_CPU) ? eip : (uint32_t)(p >= 0 && p < PROF_N ? p : PROF_N), (uint32_t)(armTicksToNs(armGetSystemTick()) / 1000000u));
        if (eip && (p < 0 || p == PROF_CPU)) {
            add(eip); /* en el código del juego (o en lo que llama del CPU) */
        } else {
            /* fuera del JIT, o dentro pero en el GPU/kernel/audio (lo que una
             * escritura a un registro dispara): la parte */
            g_out[p >= 0 && p < PROF_N ? p : PROF_N]++;
            if (p == PROF_GPU) {
                int z = g_zone;
                g_zh[z >= 0 && z < Z_N ? z : 0]++;
            }
        }
        g_total++;
        if (hw_pfifo_on()) { /* v0.18.95: qué hace el hilo del push buffer */
            g_pn++;
            if (hw_pfifo_busy()) {
                int z = g_zone;
                g_pz[z >= 0 && z < Z_N ? z : 0]++;
                g_pbusy++;
                static unsigned mira_pb;
                Thread *pt = pilas && !(++mira_pb & 15) ? hw_pfifo_thread() : NULL;
                if (pt) {
                    pila_mira(pt, 1);
                }
            }
        }
        int gz = gpu_thread_zone();
        if (gz >= -1) {
            g_gz[gz >= 0 && gz < Z_N ? gz : Z_N]++;
            g_gn++;
            static unsigned mira;
            if (gz >= 0 && !(++mira & 15) && pilas) {
                Thread *gt = gpu_thread_ptr();
                if (gt) {
                    pila_mira(gt, 0);
                }
            }
        }
        uint64_t now = armGetSystemTick();
        if (armTicksToNs(now - t_cn) >= 1000000000ull) {
            static uint64_t fl;
            uint64_t ahora = hw_stats()->flips;
            lento_mira((uint32_t)(armTicksToNs(now - t_cn) / 1000000u), ahora > fl ? (unsigned)(ahora - fl) : 0);
            fl = ahora;
            t_cn = now;
            cn_tick();
        }
        if (armTicksToNs(now - t0) >= 30000000000ull) {
            secs += 30;
            t0 = now;
            f = fopen(PERFIL_FILE, "a");
            if (f) {
                report(f, secs);
                lento_report(f);
                fclose(f);
            }
            if (pilas) {
                pila_report(secs);
            }
            memset(g_h, 0, sizeof(g_h));
            memset(g_out, 0, sizeof(g_out));
            memset(g_zh, 0, sizeof(g_zh));
            memset(g_pz, 0, sizeof(g_pz));
            g_pn = g_pbusy = 0;
            memset(g_gz, 0, sizeof(g_gz));
            g_gn = 0;
            g_total = 0;
        }
    }
}

void sampler_start(const uint32_t *const volatile *cur, Vm *vm, const char *version)
{
    if (g_on) {
        return;
    }
    g_cur = cur;
    g_vm = vm;
    g_version = version;
    g_on = true;
    if (R_FAILED(threadCreate(&g_thr, thr, NULL, NULL, 0x8000, 0x2B, 2)) || R_FAILED(threadStart(&g_thr))) {
        g_on = false;
    }
}
void sampler_stop(void)
{
    if (!g_on) {
        return;
    }
    g_on = false;
    threadWaitForExit(&g_thr);
    threadClose(&g_thr);
}
#else
void sampler_stop(void) {}
void sampler_set_status(void (*fn)(char *out, unsigned n)) { (void)fn; }
void sampler_mark_clean(const char *end) { (void)end; }

void sampler_start(const uint32_t *const volatile *cur, Vm *vm, const char *version)
{
    (void)cur;
    (void)vm;
    (void)version;
    (void)add;
    (void)g_total;
    (void)g_out;
    (void)g_zh;
    (void)g_gz;
    (void)g_gn;
    (void)g_cur;
    (void)g_vm;
    (void)g_version;
}
#endif
