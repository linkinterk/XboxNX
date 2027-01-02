/*
 * XboxNX — los relojes de la Switch mientras corre la app.
 *
 * Un homebrew arranca con los relojes de modo portátil: CPU a 1020 MHz,
 * GPU a 307 MHz. El emulador está limitado por un núcleo de la CPU, así que
 * se sube a 1785 MHz (lo más alto que usan los juegos de Nintendo), la
 * memoria a 1600 MHz y el GPU a lo que usan los juegos (768 MHz en la base,
 * 460.8 MHz en portátil). Al salir se dejan como estaban.
 *
 * Idea tomada de Halo Content Evolved (Watanoge), escrito de nuevo aquí con
 * el servicio clkrst de libnx.
 */
#include "clocks.h"

#include <stdio.h>
#include <string.h>

#ifdef __SWITCH__
#include <switch.h>

#define CPU_HZ 1785000000u
#define MEM_HZ 1600000000u
#define GPU_DOCK_HZ 768000000u
#define GPU_HAND_HZ 460800000u
/* v0.18.71: la Switch nueva (Mariko: OLED, Lite y la V2) tiene en sus
 * tablas de serie 1963.5 MHz de CPU y 921.6 de GPU (lo que sys-clk llama
 * seguro en Mariko); el emulador va limitado por un núcleo de la CPU. */
#define CPU_MARIKO_HZ 1963500000u
#define GPU_MARIKO_DOCK_HZ 921600000u
#define GPU_MARIKO_HAND_HZ 614400000u

static bool is_mariko(void)
{
    u64 hw = 0;
    if (R_FAILED(splInitialize())) {
        return false;
    }
    bool ok = R_SUCCEEDED(splGetConfig(SplConfigItem_HardwareType, &hw));
    splExit();
    /* 0 Icosa y 1 Copper son la primera (Erista); 2 Hoag, 3 Iowa, 4 Calcio y 5 Aula, Mariko */
    return ok && hw >= 2;
}

static u32 g_orig[3];   /* cpu, memoria, gpu (0: no se pudo leer) */
static bool g_raised;
static char g_short[96];
static char g_info[288] = "relojes: sin cambiar";

static const PcvModuleId k_mod[3] = {PcvModuleId_CpuBus, PcvModuleId_EMC, PcvModuleId_GPU};

static u32 get_hz(PcvModuleId m)
{
    ClkrstSession s;
    u32 hz = 0;
    if (R_SUCCEEDED(clkrstOpenSession(&s, m, 3))) {
        clkrstGetClockRate(&s, &hz);
        clkrstCloseSession(&s);
    }
    return hz;
}

static void set_hz(PcvModuleId m, u32 hz)
{
    ClkrstSession s;
    if (hz && R_SUCCEEDED(clkrstOpenSession(&s, m, 3))) {
        clkrstSetClockRate(&s, hz);
        clkrstCloseSession(&s);
    }
}

static void describe(const char *pre)
{
    snprintf(g_info, sizeof(g_info), "%sCPU %u MHz · memoria %u MHz · GPU %u MHz", pre,
             (unsigned)(get_hz(k_mod[0]) / 1000000), (unsigned)(get_hz(k_mod[1]) / 1000000),
             (unsigned)(get_hz(k_mod[2]) / 1000000));
}

/* v0.20.75: con un perfil de sys-clk o de Horizon OC para el procesador, cada vez que
 * el reloj automático lo bajaba, lo volvían a subir: se quedaba al máximo (y el
 * ventilador) aunque al juego le sobrara. Los dos dejan que un programa pida un valor
 * temporal por encima del perfil, el mismo que se elige a mano en su menú (su orden 8,
 * SetOverride; 0 lo quita). Solo se usa si hace falta, para bajar, y se quita al salir. */
static Service g_oc;
static int g_oc_hay = -1; /* -1 sin mirar, 0 no está (o no contesta), 1 sí */
static bool g_oc_usa;

static bool oc_abre(void)
{
    static const char *const k_nom[2] = {"hoc:clk", "sys:clk"};
    for (int i = 0; g_oc_hay < 0 && i < 2; i++) {
        /* pedir un servicio que no existe no vuelve nunca: se mira igual que su propio
         * menú, registrando el nombre (si se puede, es que no estaba) */
        const SmServiceName n = smEncodeName(k_nom[i]);
        Handle h;
        const Result r = smRegisterService(&h, n, false, 1);
        if (R_SUCCEEDED(r)) {
            smUnregisterService(n);
            svcCloseHandle(h);
            continue;
        }
        if (r != MAKERESULT(21, 4)) { /* solo "ya está registrado" dice que existe */
            continue;
        }
        u32 v = 0;
        if (R_SUCCEEDED(smGetServiceWrapper(&g_oc, n))) {
            if (R_SUCCEEDED(serviceDispatchOut(&g_oc, 0, v)) && v) {
                g_oc_hay = 1;
                return true;
            }
            serviceClose(&g_oc);
        }
    }
    if (g_oc_hay < 0) {
        g_oc_hay = 0;
    }
    return g_oc_hay == 1;
}

static bool oc_cpu(u32 hz)
{
    const struct {
        u32 modulo, hz; /* 0: el procesador */
    } q = {0, hz};
    return oc_abre() && R_SUCCEEDED(serviceDispatchIn(&g_oc, 8, q));
}

/* v0.20.69: el reloj automático (resauto.c): los de serie, de menor a mayor */
static const unsigned k_cpu_mhz[] = {1224, 1428, 1581, 1785, 1963};
static u32 g_cpu_want; /* 0: el máximo */
static unsigned g_altos;
static bool g_otro;
int clocks_escalones(const unsigned **mhz)
{
    static int n;
    if (!n) {
        n = is_mariko() ? 5 : 4; /* la primera Switch llega a 1785 */
    }
    *mhz = k_cpu_mhz;
    return n;
}
bool clocks_otro(void) { return g_otro; }
void clocks_cpu(int escalon)
{
    const unsigned *m;
    int n = clocks_escalones(&m);
    u32 hz = escalon >= n - 1 || escalon < 0 || g_otro ? 0 : m[escalon] * 1000000u;
    if (hz == g_cpu_want || !g_raised || R_FAILED(clkrstInitialize())) {
        return;
    }
    g_cpu_want = hz;
    g_altos = 0;
    if (g_oc_usa) {
        oc_cpu(hz); /* al máximo, 0: otra vez su perfil */
    }
    set_hz(k_mod[0], hz ? hz : is_mariko() ? CPU_MARIKO_HZ : CPU_HZ);
    clkrstExit();
}

void clocks_raise(void)
{
    if (g_raised || R_FAILED(clkrstInitialize())) {
        if (!g_raised) {
            snprintf(g_info, sizeof(g_info), "relojes: clkrst no disponible");
        }
        return;
    }
    for (int i = 0; i < 3; i++) {
        g_orig[i] = get_hz(k_mod[i]);
    }
    bool mariko = is_mariko(), dock = appletGetOperationMode() == AppletOperationMode_Console;
    u32 gpu = mariko ? (dock ? GPU_MARIKO_DOCK_HZ : GPU_MARIKO_HAND_HZ) : (dock ? GPU_DOCK_HZ : GPU_HAND_HZ);
    const u32 want[3] = {mariko ? CPU_MARIKO_HZ : CPU_HZ, MEM_HZ, gpu};
    for (int i = 0; i < 3; i++) {
        if (g_orig[i] && g_orig[i] < want[i]) { /* nunca se baja lo que ya puso sys-clk */
            set_hz(k_mod[i], want[i]);
        }
    }
    g_raised = true;
    describe("");
    clkrstExit();
}

/* v0.22.9: el sistema pone otra vez los suyos al suspender, al entrar o salir de
 * la base o si otra cosa los cambia, y antes solo se pedían al abrir: el juego
 * seguía a 1020 MHz (casi la mitad) sin que se notara. Se miran cada segundo.
 * Si algo los baja a cada rato (un perfil de sys-clk), se dejan como quiere. */
void clocks_hold(void)
{
    static u64 last;
    static unsigned lows[3], total, seen_low;
    static bool give_up[3];
    u64 now = armTicksToNs(armGetSystemTick());
    if (!g_raised || now - last < 1000000000ull) {
        return;
    }
    last = now;
    if (R_FAILED(clkrstInitialize())) {
        return;
    }
    static int mariko = -1;
    if (mariko < 0) {
        mariko = is_mariko();
    }
    bool dock = appletGetOperationMode() == AppletOperationMode_Console;
    u32 gpu = mariko ? (dock ? GPU_MARIKO_DOCK_HZ : GPU_MARIKO_HAND_HZ) : (dock ? GPU_DOCK_HZ : GPU_HAND_HZ);
    const u32 want[3] = {g_cpu_want ? g_cpu_want : mariko ? CPU_MARIKO_HZ : CPU_HZ, MEM_HZ, gpu};
    u32 hz[3];
    for (int i = 0; i < 3; i++) {
        hz[i] = get_hz(k_mod[i]);
        if (!i && g_cpu_want && hz[i] > want[i] + 50000000u) { /* alguien lo sube */
            if (!g_oc_usa && oc_cpu(g_cpu_want)) {
                g_oc_usa = true;
                g_altos = 0;
            } else if (++g_altos > 3 && !g_otro) { /* ni así: que mande él */
                g_otro = true;
                if (g_oc_usa) {
                    oc_cpu(0);
                    g_oc_usa = false;
                }
            }
        } else if (!i) {
            g_altos = 0;
        }
        if (!hz[i] || hz[i] + 20000000u >= want[i]) { /* el sistema redondea un poco */
            lows[i] = 0;
            continue;
        }
        if (!i && (!seen_low || hz[0] / 1000000u < seen_low)) {
            seen_low = hz[0] / 1000000u;
        }
        if (give_up[i]) {
            continue;
        }
        if (++lows[i] > 10) {
            give_up[i] = true;
            continue;
        }
        set_hz(k_mod[i], want[i]);
        total++;
    }
    /* v0.22.10: la media de los últimos ~30 s (un gobernador los mueve todo el tiempo) */
    static unsigned sum[3], ns, mean[3];
    for (int i = 0; i < 3; i++) {
        sum[i] += hz[i] / 1000000u;
    }
    ns++;
    if (ns == 30 || !mean[0]) {
        for (int i = 0; i < 3; i++) {
            mean[i] = sum[i] / ns;
            sum[i] = 0;
        }
        ns = 0;
    }
    snprintf(g_info, sizeof(g_info), "CPU %u MHz · memoria %u MHz · GPU %u MHz%s · media %u/%u/%u", (unsigned)(hz[0] / 1000000),
             (unsigned)(hz[1] / 1000000), (unsigned)(hz[2] / 1000000), dock ? " · en la base" : "", mean[0], mean[1], mean[2]);
    snprintf(g_short, sizeof(g_short), "CPU %u · GPU %u MHz%s", mean[0], mean[2],
             give_up[0] || give_up[1] || give_up[2] ? " (gobernador: apágalo)" : "");
    if (g_cpu_want || g_otro) { /* v0.20.75 */
        size_t o = strlen(g_info);
        snprintf(g_info + o, sizeof(g_info) - o, g_otro ? " · otro programa lo deja alto" : " · automático, pide %u%s", g_cpu_want / 1000000u,
                 g_oc_usa ? " (por sys-clk)" : "");
    }
    if (total) {
        size_t o = strlen(g_info);
        snprintf(g_info + o, sizeof(g_info) - o, " (vueltos a subir %u veces%s", total,
                 give_up[0] || give_up[1] || give_up[2] ? ", un gobernador tipo Horizon OC o sys-clk los baja: apágalo para XboxNX" : "");
        o = strlen(g_info);
        snprintf(g_info + o, sizeof(g_info) - o, seen_low ? "; CPU vista a %u)" : ")", seen_low);
    }
    clkrstExit();
}

void clocks_restore(void)
{
    if (g_oc_hay == 1) { /* v0.20.75 */
        if (g_oc_usa) {
            oc_cpu(0);
            g_oc_usa = false;
        }
        serviceClose(&g_oc);
        g_oc_hay = -1;
    }
    if (!g_raised || R_FAILED(clkrstInitialize())) {
        return;
    }
    for (int i = 0; i < 3; i++) {
        set_hz(k_mod[i], g_orig[i]);
    }
    g_raised = false;
    clkrstExit();
}

const char *clocks_info(void) { return g_info; }
const char *clocks_short(void) { return g_short[0] ? g_short : g_info; }

#else /* PC */

void clocks_raise(void) {}
void clocks_restore(void) {}
void clocks_hold(void) {}
int clocks_escalones(const unsigned **mhz)
{
    static const unsigned m[] = {1224, 1428, 1581, 1785, 1963};
    *mhz = m;
    return 5;
}
void clocks_cpu(int escalon) { (void)escalon; }
bool clocks_otro(void) { return false; }
const char *clocks_info(void) { return "relojes: PC"; }
const char *clocks_short(void) { return "relojes: PC"; }

#endif
