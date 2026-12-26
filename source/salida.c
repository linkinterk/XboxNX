/*
 * XboxNX — v0.20.12: la salida al menú homebrew (ver salida.h).
 */
#ifdef __SWITCH__
#include "salida.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#include "crash.h"

#define SALIDA_FILE "sdmc:/switch/XboxNX/salida.txt"

/* mesa-switch (src/nouveau/horizon/nouveau_horizon_runtime.c): suelta lo que
 * el driver Vulkan siga teniendo. No hace nada si ya se cerró bien. */
extern void nouveau_horizon_runtime_shutdown(void (*step)(const char *what)) __attribute__((weak));

static char g_next[256];
static bool g_armed;
static FILE *g_log;

void salida_next(const char *nro)
{
    snprintf(g_next, sizeof(g_next), "%s", nro ? nro : "");
    g_armed = true;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    if (!g_log) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
}

static void vk_step(const char *what) { say("  driver Vulkan sin cerrar: %s\n", what); }

typedef struct Dirty {
    unsigned n;
    u64 bytes, borrowed, uncached, device, ipc, perm, other;
} Dirty;

static bool clean(const MemoryInfo *m)
{
    return (m->type & 0xFF) == MemType_Heap && !m->attr && m->perm == Perm_Rw && !m->ipc_refcount && !m->device_refcount;
}

/* Recorre el montón. list: anota cada tramo que no está como lo dejó el
 * cargador; fix: devuelve la caché y los permisos. */
static Dirty heap_scan(bool list, bool fix)
{
    Dirty d = {0};
    u64 a = (u64)envGetHeapOverrideAddr(), end = a + envGetHeapOverrideSize();
    while (a < end) {
        MemoryInfo m = {0};
        u32 pi;
        if (R_FAILED(svcQueryMemory(&m, &pi, a)) || !m.size) {
            break;
        }
        u64 lo = m.addr > a ? m.addr : a, hi = m.addr + m.size < end ? m.addr + m.size : end;
        a = m.addr + m.size;
        if (clean(&m) || hi <= lo) {
            continue;
        }
        d.n++;
        d.bytes += hi - lo;
        d.borrowed += m.attr & MemAttr_IsBorrowed ? hi - lo : 0;
        d.uncached += m.attr & MemAttr_IsUncached ? hi - lo : 0;
        d.device += m.device_refcount ? hi - lo : 0;
        d.ipc += m.ipc_refcount ? hi - lo : 0;
        d.perm += m.perm != Perm_Rw ? hi - lo : 0;
        d.other += (m.type & 0xFF) != MemType_Heap ? hi - lo : 0;
        if (list && d.n <= 24) {
            say("  +%08llX %6llu KB tipo %02X atributos %X permisos %X ipc %u gpu %u\n",
                (unsigned long long)(lo - (u64)envGetHeapOverrideAddr()), (unsigned long long)((hi - lo) >> 10),
                (unsigned)(m.type & 0xFF), (unsigned)m.attr, (unsigned)m.perm, (unsigned)m.ipc_refcount,
                (unsigned)m.device_refcount);
        }
        if (fix && (m.type & 0xFF) == MemType_Heap) {
            if (m.attr & MemAttr_IsUncached) {
                svcSetMemoryAttribute((void *)lo, hi - lo, 8, 0);
            }
            if (!(m.attr & MemAttr_IsBorrowed) && m.perm != Perm_Rw) {
                svcSetMemoryPermission((void *)lo, hi - lo, Perm_Rw);
            }
        }
    }
    return d;
}

/* Cuántos hilos tiene el programa (0: el sistema no lo dice). */
static int threads_now(void)
{
    static u64 ids[128];
    s32 n = 0;
    Handle self = envGetOwnProcessHandle();
    if (self == INVALID_HANDLE || !envIsSyscallHinted(0x66) || R_FAILED(svcGetThreadList(&n, ids, 128, self))) {
        return 0;
    }
    return n;
}

/* La pila de un hilo que terminó sin que nadie lo cerrara: sigue vista en otra
 * dirección (svcMapMemory) y sus páginas del montón quedan prestadas. El
 * kernel solo acepta deshacer la pareja exacta, así que probar no rompe nada.
 * Solo con un hilo vivo: ninguno está usando esas pilas. */
static unsigned unmap_stacks(void)
{
    unsigned done = 0;
    int here;
    u64 sp = (u64)&here, h0 = (u64)envGetHeapOverrideAddr(), h1 = h0 + envGetHeapOverrideSize();
    for (unsigned pass = 0; pass < 32; pass++) {
        bool any = false;
        for (u64 a = 0;;) {
            MemoryInfo m = {0};
            u32 pi;
            if (R_FAILED(svcQueryMemory(&m, &pi, a)) || !m.size) {
                break;
            }
            u64 next = m.addr + m.size;
            u32 ty = m.type & 0xFF;
            if ((ty == MemType_MappedMemory || ty == MemType_WeirdMappedMem) && !(sp >= m.addr && sp < next) &&
                m.size <= (4u << 20)) {
                for (u64 b = h0; b < h1 && !any;) {
                    MemoryInfo s = {0};
                    if (R_FAILED(svcQueryMemory(&s, &pi, b)) || !s.size) {
                        break;
                    }
                    u64 e = s.addr + s.size;
                    if (s.attr & MemAttr_IsBorrowed) {
                        for (u64 o = s.addr; o + m.size <= e && o < s.addr + (8u << 20); o += 0x1000) {
                            if (R_SUCCEEDED(svcUnmapMemory((void *)m.addr, (void *)o, m.size))) {
                                any = true;
                                done++;
                                break;
                            }
                        }
                    }
                    b = e;
                }
                if (any) {
                    break;
                }
            }
            if (next <= a) {
                break; /* el final del espacio de direcciones */
            }
            a = next;
        }
        if (!any) {
            break;
        }
    }
    return done;
}

/* libnx la llama al terminar, después de main y de las funciones de atexit
 * (las de mesa) y antes de cerrar la SD y los servicios. */
void userAppExit(void)
{
    if (!g_armed) {
        return;
    }
    crash_step("limpiar el montón antes de volver al menú");
    g_log = fopen(SALIDA_FILE, "w");
    say("XboxNX: la salida al menú homebrew\n");
    say("montón %llu MB · sigue: %s\n", (unsigned long long)(envGetHeapOverrideSize() >> 20), g_next[0] ? g_next : "(lo decide el cargador)");
    int nt = threads_now();
    for (int i = 0; nt > 1 && i < 50; i++) {
        svcSleepThread(10000000ull);
        nt = threads_now();
    }
    say("hilos vivos: %d%s\n", nt, nt > 1 ? " (quedó alguno sin cerrar)" : nt ? "" : " (el sistema no lo dice)");
    Dirty d = heap_scan(true, false);
    say("tramos tomados: %u (%llu KB: prestados %llu, sin caché %llu, en la GPU %llu)\n", d.n, (unsigned long long)(d.bytes >> 10),
        (unsigned long long)(d.borrowed >> 10), (unsigned long long)(d.uncached >> 10), (unsigned long long)(d.device >> 10));

    /* la gráfica: lo que el driver no soltó, y las sesiones que sobren */
    if (nouveau_horizon_runtime_shutdown) {
        nouveau_horizon_runtime_shutdown(vk_step);
    }
    unsigned nv = 0;
    for (; serviceIsActive(nvGetServiceSession()) && nv < 64; nv++) {
        nvGpuExit();
        nvMapExit();
        nvFenceExit();
        nvExit();
    }
    if (nv) {
        say("  sesiones de la gráfica que seguían abiertas: %u\n", nv);
    }
    if (d.n) {
        /* el sistema devuelve las páginas un momento después de cerrar */
        for (int i = 0; i < 150; i++) {
            d = heap_scan(false, true);
            if (!d.n || (!d.device && !d.ipc && d.borrowed == d.bytes)) {
                break;
            }
            svcSleepThread(10000000ull);
        }
        if (d.borrowed && nt == 1) {
            say("  pilas de hilos soltadas: %u\n", unmap_stacks());
        }
        d = heap_scan(true, true);
        d = heap_scan(false, false);
        say("después de limpiar: %u tramos (%llu KB)\n", d.n, (unsigned long long)(d.bytes >> 10));
    }
    bool ok = !d.n && nt <= 1;
    if (ok && g_next[0] && envHasNextLoad()) {
        /* el primer argumento es la ruta: entre comillas, por si tiene espacios */
        char args[sizeof(g_next) + 2];
        snprintf(args, sizeof(args), "\"%s\"", g_next);
        envSetNextLoad(g_next, args);
        say("listo: se abre %s\n", g_next);
    } else {
        /* sin decir qué sigue, un acceso directo vuelve al menú HOME sin
         * error, y hbloader abre su hbmenu.nro */
        say("%s\n", ok ? "listo: sigue lo que diga el cargador" : "no quedó limpio: no se pide abrir nada");
    }
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
    crash_step("después de limpiar (libnx)");
}
#endif
