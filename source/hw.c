/*
 * XboxNX — hardware del Xbox simulado (etapa 3e). Ver hw.h.
 */
#include "hw.h"
#include "net.h"
#include "nv2a_sw.h"
#include "gpu.h"
#include "prof.h"
#include "usb/usb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aci.h"
#include "apu/apu.h"
#include "kernel.h"

/* ---- ventanas ---- */
#define NV2A_BASE  0xFD000000u
#define NV2A_SIZE  0x01000000u
#define APU_BASE   0xFE800000u
#define APU_SIZE   0x00080000u
#define ACI_BASE   0xFEC00000u
#define ACI_SIZE   0x00001000u
#define USB0_BASE  0xFED00000u
#define USB1_BASE  0xFED08000u
#define USB_SIZE   0x00001000u
#define NIC_BASE   0xFEF00000u
#define NIC_SIZE   0x00001000u
#define FLASH_BASE 0xFF000000u

/* ---- NV2A ---- */
#define NV_PMC_BOOT_0          0x000000u
#define NV_PMC_INTR_0          0x000100u
#define NV_PMC_INTR_EN_0       0x000140u
#define NV_PFIFO_RAMHT         0x002210u
#define NV_PFIFO_RUNOUT_STATUS 0x002400u
#define NV_PFIFO_CACHE1_PUSH1  0x003204u
#define NV_PFIFO_CACHE1_STATUS 0x003214u
#define NV_PFIFO_CACHE1_DMA_PUSH 0x003220u
#define NV_PFIFO_CACHE1_DMA_INSTANCE 0x00322Cu
#define NV_PFIFO_CACHE1_DMA_PUT  0x003240u
#define NV_PFIFO_CACHE1_DMA_GET  0x003244u
#define NV_PFIFO_CACHE1_REF      0x003248u
#define NV_PFIFO_CACHE1_DMA_SUBROUTINE 0x00324Cu
#define NV_PVIDEO_BUFFER       0x008700u
#define NV_PVIDEO_STOP         0x008704u
#define NV_PVIDEO_BASE         0x008900u
#define NV_PVIDEO_OFFSET       0x008920u
#define NV_PVIDEO_SIZE_IN      0x008928u
#define NV_PVIDEO_POINT_IN     0x008930u
#define NV_PVIDEO_DS_DX        0x008938u
#define NV_PVIDEO_DT_DY        0x008940u
#define NV_PVIDEO_POINT_OUT    0x008948u
#define NV_PVIDEO_SIZE_OUT     0x008950u
#define NV_PVIDEO_FORMAT       0x008958u
#define NV_PTIMER_INTR_0       0x009100u
#define NV_PTIMER_INTR_EN_0    0x009140u
#define NV_PTIMER_TIME_0       0x009400u
#define NV_PTIMER_TIME_1       0x009410u
#define NV_PTIMER_ALARM_0      0x009420u
#define NV_PFB_CSTATUS         0x10020Cu
#define NV_PFB_WBC             0x100410u
#define NV_PGRAPH_INTR         0x400100u
#define NV_PGRAPH_NSOURCE      0x400108u
#define NV_PGRAPH_INTR_EN      0x400140u
#define NV_PGRAPH_TRAPPED_ADDR 0x400704u
#define NV_PGRAPH_TRAPPED_DATA 0x400708u
#define NV_PGRAPH_SURFACE      0x400710u
#define NV_PGRAPH_INCREMENT    0x40071Cu
#define NV_PGRAPH_FIFO         0x400720u
#define NV_PGRAPH_PATT_COLOR0  0x400B10u /* v0.18.82 */
#define NV_PCRTC_INTR_0        0x600100u
#define NV_PCRTC_INTR_EN_0     0x600140u
#define NV_PCRTC_START         0x600800u
#define NV_PCRTC_RASTER        0x600808u
#define NV_PRAMIN              0x700000u
#define NV_PRAMIN_SIZE         0x100000u
#define NV_USER_DMA_PUT        0x800040u
#define NV_USER_DMA_GET        0x800044u
#define NV_USER_REF            0x800048u

#define PMC_INTR_PGRAPH (1u << 12)
#define PMC_INTR_PTIMER (1u << 20)
#define PMC_INTR_PCRTC  (1u << 24)
#define FRAME_NS  HW_VBLANK_NS
#define LINES     525u

#define SURF_WRITE  0x00700000u
#define SURF_READ   0x07000000u
#define SURF_MODULO 0x70000000u

#define NV097_SET_FLIP_READ        0x0120u
#define NV097_SET_FLIP_WRITE       0x0124u
#define NV097_SET_FLIP_MODULO      0x0128u
#define NV097_FLIP_INCREMENT_WRITE 0x012Cu
#define NV097_FLIP_STALL           0x0130u
#define NV097_SET_CONTEXT_DMA_SEMAPHORE 0x01A4u
#define NV097_SET_CONTEXT_DMA_REPORT    0x01A8u
#define NV097_GET_REPORT           0x17D0u
#define NV097_SET_SEMAPHORE_OFFSET 0x1D6Cu
#define NV097_SEMAPHORE_RELEASE    0x1D70u
#define NV097_SET_CONTEXT_DMA_COLOR     0x0194u
#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200u
#define NV097_SET_SURFACE_CLIP_VERTICAL 0x0204u
#define NV097_SET_SURFACE_FORMAT        0x0208u
#define NV097_SET_SURFACE_PITCH         0x020Cu
#define NV097_SET_SURFACE_COLOR_OFFSET  0x0210u
#define NV097_SET_COLOR_CLEAR_VALUE     0x1D90u
#define NV097_CLEAR_SURFACE             0x1D94u
#define NV097_SET_CLEAR_RECT_HORIZONTAL 0x1D98u
#define NV097_SET_CLEAR_RECT_VERTICAL   0x1D9Cu
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760u /* 16: tipo 3:0, tamaño 7:4, paso 31:8 */
#define NV097_SET_BEGIN_END        0x17FCu
#define NV097_ARRAY_ELEMENT16      0x1800u
#define NV097_ARRAY_ELEMENT32      0x1808u
#define NV097_DRAW_ARRAYS          0x1810u
#define NV097_INLINE_ARRAY         0x1818u
#define NV097_SET_VERTEX4F_W       0x1524u
#define NV097_SET_TEXTURE_FORMAT   0x1B04u /* + 0x40 por etapa */
#define NV097_SET_TEXTURE_CONTROL0 0x1B0Cu
#define NV097_SET_TRANSFORM_EXECUTION_MODE 0x1E94u

enum { PB_GO, PB_FLIP, PB_TRAP, PB_FIFO, PB_ERROR };

typedef struct Hw {
    uint8_t *nv;          /* 16 MB de registros del NV2A */
    uint64_t next_vblank;
    uint64_t alarm_due;
    bool alarm_on;
    /* el lector del push buffer */
    bool sub_active;
    uint32_t sub_return;
    uint32_t method, left;
    uint8_t subch;
    bool noninc;
    uint32_t obj_inst[8];
    uint8_t obj_class[8];
    uint32_t sem_inst, sem_offset, report_inst;
    /* la superficie de color (para borrarla por software) */
    uint32_t color_inst, surf_format, surf_pitch, color_offset, clip_h, clip_v;
    uint32_t last_target;   /* el destino de color del último cuadro terminado */
    uint32_t shown;         /* lo que se mostró la última vez (hw_screen) */
    uint32_t clear_value, clear_h, clear_v;
    /* lo que se ve: AvSetDisplayMode y PCRTC_START */
    uint32_t av_format, av_pitch, av_fb;
    /* lo que se dibuja (para saber qué hace falta en la etapa 4) */
    uint32_t va_format[16], tex_format[4], tex_control[4], xform_mode, prim;
    uint32_t inline_words;
    HwDraws cur;
    int stall;
    HwStats st;
} Hw;

void (*hw_flip_hook)(void);
static Hw g_hw;
static uint32_t dma_of_handle(uint32_t handle);

/* v0.18.79: los registros los usan dos hilos (el juego y el del push buffer):
 * con acquire/release, para que lo escrito antes (la RAM, otros registros)
 * se vea antes que el registro */
/* v0.20.24: sin orden con lo demás, para mirar en cada palabra del push buffer si
 * hay que parar. Con acquire (ldar), el A57 espera a que termine todo lo que
 * venía antes: una de cada cinco muestras de ese hilo estaba ahí. */
static uint32_t nv_rx(uint32_t off) { return __atomic_load_n((uint32_t *)(void *)(g_hw.nv + off), __ATOMIC_RELAXED); }
static uint32_t nv_ld(uint32_t off) { return __atomic_load_n((uint32_t *)(void *)(g_hw.nv + off), __ATOMIC_ACQUIRE); }
static void nv_st(uint32_t off, uint32_t v) { __atomic_store_n((uint32_t *)(void *)(g_hw.nv + off), v, __ATOMIC_RELEASE); }
static void nv_or(uint32_t off, uint32_t v) { __atomic_fetch_or((uint32_t *)(void *)(g_hw.nv + off), v, __ATOMIC_ACQ_REL); }
static void nv_andn(uint32_t off, uint32_t v) { __atomic_fetch_and((uint32_t *)(void *)(g_hw.nv + off), ~v, __ATOMIC_ACQ_REL); }

/* ---- v0.18.79: el push buffer en su propio hilo (como el PFIFO del Xbox) ----
 * Antes el hilo del juego recorría el push buffer en cuanto el juego movía
 * PUT: armar cada dibujo le quitaba al juego del 11 al 55% de su tiempo. Ahora
 * lo hace otro hilo (núcleo 1) mientras el juego sigue; GET avanza cuando ya
 * se hizo, como en el Xbox (el juego espera a GET, a REF o a los semáforos
 * antes de reusar memoria). Las trampas para el ISR levantan la interrupción
 * y el hilo para hasta que el ISR la atiende (como antes). */
#ifdef __SWITCH__
#include <switch.h>
typedef Mutex PfMutex;
typedef CondVar PfCond;
#define pf_init(m) mutexInit(m)
#define pf_lock(m) mutexLock(m)
#define pf_unlock(m) mutexUnlock(m)
#define pfc_init(c) condvarInit(c)
#define pfc_wait(c, m) condvarWait(c, m)
#define pfc_wait_ns(c, m, ns) condvarWaitTimeout(c, m, ns)
#define pfc_all(c) condvarWakeAll(c)
#else
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t PfMutex;
typedef pthread_cond_t PfCond;
#define pf_init(m) pthread_mutex_init(m, NULL)
#define pf_lock(m) pthread_mutex_lock(m)
#define pf_unlock(m) pthread_mutex_unlock(m)
#define pfc_init(c) pthread_cond_init(c, NULL)
#define pfc_wait(c, m) pthread_cond_wait(c, m)
#define pfc_all(c) pthread_cond_broadcast(c)
static void pfc_wait_ns(PfCond *c, PfMutex *m, uint64_t ns)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += (time_t)(ns / 1000000000u);
    dl.tv_nsec += (long)(ns % 1000000000u);
    if (dl.tv_nsec >= 1000000000) {
        dl.tv_sec++;
        dl.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(c, m, &dl);
}
#endif

static struct {
    bool started, want; /* el hilo existe; se quiere usar (ajustes) */
    Kernel *k;          /* NULL: no hay juego (no corre) */
    int kick;           /* hay trabajo nuevo (PUT, ISR, flip) */
    int busy;           /* recorriendo el push buffer */
    int hold;           /* el juego necesita que no corra (volcado, reinicio) */
    int sleep;          /* v0.22.12: el hilo duerme en more (hay que despertarlo) */
    int idle_w;         /* cuántos esperan en idle (con m) */
    uint64_t wakes;     /* veces que hubo que despertarlo */
    bool quit;
    PfMutex m;
    PfCond more, idle;
    uint64_t runs, ns_busy, waits, ns_waited;
#ifdef __SWITCH__
    Thread thr;
#else
    pthread_t thr;
#endif
} PF = {.want = true};

static void pb_run_(Kernel *k);
static uint64_t pf_now(void) { return prof_now_ns(); }

/* v0.22.12: esperar en idle, contándose (el hilo solo avisa si hay alguien) */
static void pf_wait_idle(void)
{
    PF.idle_w++;
    pfc_wait(&PF.idle, &PF.m);
    PF.idle_w--;
}

/* v0.22.12: el juego avisa en cada dibujo (~600 por cuadro) y el hilo termina
 * antes del siguiente: dormirse y despertar cada vez costaba al juego del 14
 * al 19% de su tiempo. Se queda atento un momento antes de dormir. */
#define PF_SPIN_NS 200000u
static void pf_spin(void)
{
    uint64_t t0 = pf_now();
    do {
        for (int i = 0; i < 24; i++) {
            if (__atomic_load_n(&PF.kick, __ATOMIC_ACQUIRE) || __atomic_load_n(&PF.hold, __ATOMIC_RELAXED) ||
                __atomic_load_n(&PF.quit, __ATOMIC_RELAXED)) {
                return;
            }
#if defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        }
    } while (pf_now() - t0 < PF_SPIN_NS);
}

static void pf_loop(void)
{
    pf_lock(&PF.m);
    for (;;) {
        while ((!__atomic_load_n(&PF.kick, __ATOMIC_SEQ_CST) || PF.hold || !PF.k) && !PF.quit) {
            /* primero sleep y luego mirar kick otra vez; pb_kick al revés: uno de los dos ve al otro */
            __atomic_store_n(&PF.sleep, 1, __ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&PF.kick, __ATOMIC_SEQ_CST) || PF.hold || !PF.k) {
                pfc_wait(&PF.more, &PF.m);
            }
            __atomic_store_n(&PF.sleep, 0, __ATOMIC_SEQ_CST);
        }
        if (PF.quit) {
            break;
        }
        Kernel *k = PF.k;
        /* busy antes de quitar kick (hw_pfifo_busy mira los dos sin candado);
         * el intercambio hace visible el PUT que se escribió antes del aviso */
        __atomic_store_n(&PF.busy, 1, __ATOMIC_SEQ_CST);
        __atomic_exchange_n(&PF.kick, 0, __ATOMIC_SEQ_CST);
        pf_unlock(&PF.m);
        uint64_t t0 = pf_now();
        gpu_batch(true); /* v0.20.24: despertar al hilo de la GPU cada tantos dibujos, no en cada uno */
        pb_run_(k);
        gpu_batch(false);
        PF.ns_busy += pf_now() - t0;
        PF.runs++;
        pf_lock(&PF.m);
        __atomic_store_n(&PF.busy, 0, __ATOMIC_SEQ_CST);
        const bool avisa = PF.idle_w != 0;
        pf_unlock(&PF.m);
        if (avisa) {
            pfc_all(&PF.idle);
        }
        pf_spin();
        pf_lock(&PF.m);
    }
    pf_unlock(&PF.m);
}

#ifdef __SWITCH__
static void pf_entry(void *a) { (void)a; pf_loop(); }
#else
static void *pf_entry(void *a) { (void)a; pf_loop(); return NULL; }
#endif

static bool pf_start(void)
{
    if (PF.started) {
        return true;
    }
#ifndef __SWITCH__
    if (!getenv("XBOXNX_PFIFO_HILO")) { /* en la PC (pruebas): como antes, salvo que se pida */
        return false;
    }
#endif
    pf_init(&PF.m);
    pfc_init(&PF.more);
    pfc_init(&PF.idle);
#ifdef __SWITCH__
    /* núcleo 1 (el del audio, que tiene más prioridad: 0x2C) */
    PF.started = R_SUCCEEDED(threadCreate(&PF.thr, pf_entry, NULL, NULL, 0x40000, 0x2D, 1)) &&
                 /* v0.22.16: 1 o 2, el que esté libre. Con el sonido fijo en el
                  * mismo núcleo, en un combate no cabían los dos y el juego
                  * esperaba al push buffer hasta 2,7 de cada 30 s */
                 (svcSetThreadCoreMask(PF.thr.handle, 1, 6), true) && R_SUCCEEDED(threadStart(&PF.thr));
#else
    PF.started = pthread_create(&PF.thr, NULL, pf_entry, NULL) == 0;
#endif
    return PF.started;
}

static bool pf_on(void) { return PF.started && PF.want; }

/* Hay trabajo: al hilo (o aquí mismo, sin el hilo). */
static void pb_run(Kernel *k);
static void pb_kick(Kernel *k)
{
    if (!pf_on()) {
        pb_run(k);
        return;
    }
    __atomic_store_n(&PF.kick, 1, __ATOMIC_SEQ_CST);
    /* v0.22.13: solo si duerme, y solo quien lo encuentra dormido. Al despertar,
     * el candado pasa a su nombre: si el sonido (con más prioridad) ocupaba el
     * núcleo 1, sleep seguía en 1 y el aviso siguiente esperaba ese candado
     * 200-400 us, varias veces por cuadro. */
    if (__atomic_load_n(&PF.sleep, __ATOMIC_SEQ_CST) && __atomic_exchange_n(&PF.sleep, 0, __ATOMIC_SEQ_CST)) {
        pf_lock(&PF.m);
        PF.wakes++;
        pf_unlock(&PF.m);
        pfc_all(&PF.more); /* v0.20.73: ya sin el candado (ver q_wake_consumer en gpu.c) */
    }
}

void hw_pfifo_hold(bool on)
{
    if (!PF.started) {
        return;
    }
    pf_lock(&PF.m);
    if (on) {
        /* primero lo pendiente (para que lo que el juego ya pidió esté hecho) */
        while (!PF.hold && PF.k && (__atomic_load_n(&PF.busy, __ATOMIC_SEQ_CST) || PF.kick)) {
            pf_wait_idle();
        }
        PF.hold++;
        while (__atomic_load_n(&PF.busy, __ATOMIC_SEQ_CST)) {
            pf_wait_idle();
        }
    } else if (PF.hold > 0) {
        PF.hold--;
        if (!PF.hold) {
            pfc_all(&PF.more);
        }
    }
    pf_unlock(&PF.m);
}

void hw_pfifo_detach(void)
{
    if (!PF.started) {
        return;
    }
    hw_pfifo_hold(true);
    pf_lock(&PF.m);
    PF.k = NULL;
    PF.kick = 0;
    pf_unlock(&PF.m);
    hw_pfifo_hold(false);
}

/* v0.18.81: al salir el hilo termina de verdad (si quedaba vivo, al volver
 * al hbmenu el cargador no podía soltar el programa: error 2001-0106) */
void hw_pfifo_exit(void)
{
    if (!PF.started) {
        return;
    }
    hw_pfifo_detach();
    pf_lock(&PF.m);
    PF.quit = 1;
    pfc_all(&PF.more);
    pf_unlock(&PF.m);
#ifdef __SWITCH__
    threadWaitForExit(&PF.thr);
    threadClose(&PF.thr);
#else
    pthread_join(PF.thr, NULL);
#endif
    PF.started = false;
    PF.quit = 0;
}

void *hw_pfifo_thread(void)
{
#ifdef __SWITCH__
    return pf_on() ? &PF.thr : NULL;
#else
    return NULL;
#endif
}

bool hw_pfifo_busy(void)
{
    return pf_on() && (__atomic_load_n(&PF.busy, __ATOMIC_SEQ_CST) || __atomic_load_n(&PF.kick, __ATOMIC_SEQ_CST));
}

uint64_t hw_pfifo_wakes(void) { return PF.wakes; }

uint64_t hw_pfifo_wait(uint64_t max_ns)
{
    if (!hw_pfifo_busy()) {
        return 0;
    }
    uint64_t t0 = pf_now();
    pf_lock(&PF.m);
    if (PF.busy || PF.kick) {
        PF.idle_w++;
        pfc_wait_ns(&PF.idle, &PF.m, max_ns);
        PF.idle_w--;
    }
    pf_unlock(&PF.m);
    uint64_t dt = pf_now() - t0;
    PF.waits++;
    PF.ns_waited += dt;
    return dt;
}

void hw_pfifo_set(bool on)
{
    hw_pfifo_hold(true); /* lo que esté haciendo, que termine */
    PF.want = on;
    hw_pfifo_hold(false);
    if (on && !PF.started) {
        pf_start();
    }
}

bool hw_pfifo_on(void) { return pf_on(); }
bool hw_pfifo_wanted(void) { return PF.want; }

void hw_pfifo_stats(uint64_t *runs, uint64_t *ns_busy, uint64_t *waits, uint64_t *ns_waited)
{
    *runs = PF.runs, *ns_busy = PF.ns_busy, *waits = PF.waits, *ns_waited = PF.ns_waited;
}

static void dac_init(void);

bool hw_init(Kernel *k)
{
    hw_pfifo_detach(); /* el hilo no toca nada mientras se reinicia */
    net_detach();
    if (!g_hw.nv) {
        g_hw.nv = calloc(1, NV2A_SIZE);
    } else {
        memset(g_hw.nv, 0, NV2A_SIZE);
    }
    if (!g_hw.nv || !apu_init(k)) {
        return false;
    }
    uint8_t *nv = g_hw.nv;
    memset(&g_hw, 0, sizeof(g_hw));
    g_hw.nv = nv;
    sw_init(k->vm->ram, VM_RAM_SIZE, dma_of_handle);
    nv_st(NV_PMC_BOOT_0, 0x02A000A1u);
    nv_st(NV_PFB_CSTATUS, 64u << 20);
    nv_st(NV_PGRAPH_FIFO, 1);
    g_hw.next_vblank = FRAME_NS;
    dac_init();
    aci_init(k);
    usb_init(k->vm->ram, VM_RAM_SIZE);
    if (pf_start()) {
        pf_lock(&PF.m);
        PF.k = k;
        PF.kick = 0;
        pf_unlock(&PF.m);
    }
    return true;
}

unsigned hw_draws_since_flip(void) { return __atomic_load_n(&g_hw.cur.draws, __ATOMIC_RELAXED); }
const HwStats *hw_stats(void) { return &g_hw.st; }

static uint32_t pmc_intr(void);

/* Para la pantalla: el estado de las interrupciones del GPU. */
void hw_irq_debug(char *b, size_t n)
{
    snprintf(b, n, "PGRAPH intr %X en %X · PMC %X en %X · trampa %X: %X (%u) · PCRTC %X en %X",
             (unsigned)nv_ld(NV_PGRAPH_INTR), (unsigned)nv_ld(NV_PGRAPH_INTR_EN), (unsigned)pmc_intr(),
             (unsigned)nv_ld(NV_PMC_INTR_EN_0), (unsigned)nv_ld(NV_PGRAPH_TRAPPED_ADDR),
             (unsigned)nv_ld(NV_PGRAPH_TRAPPED_DATA), (unsigned)g_hw.st.traps, (unsigned)nv_ld(NV_PCRTC_INTR_0),
             (unsigned)nv_ld(NV_PCRTC_INTR_EN_0));
}

/* ================================================================ NV2A */

static uint32_t pmc_intr(void)
{
    uint32_t v = 0;
    if (nv_ld(NV_PCRTC_INTR_0) & nv_ld(NV_PCRTC_INTR_EN_0)) {
        v |= PMC_INTR_PCRTC;
    }
    if (nv_ld(NV_PGRAPH_INTR) & nv_ld(NV_PGRAPH_INTR_EN)) {
        v |= PMC_INTR_PGRAPH;
    }
    if (nv_ld(NV_PTIMER_INTR_0) & nv_ld(NV_PTIMER_INTR_EN_0) & 1) {
        v |= PMC_INTR_PTIMER;
    }
    return v;
}

uint32_t hw_irq_lines(const Kernel *k)
{
    (void)k;
    uint32_t lines = 0;
    if ((nv_ld(NV_PMC_INTR_EN_0) & 1) && pmc_intr()) {
        lines |= 1u << HW_IRQ_NV2A;
    }
    if (aci_irq()) {
        lines |= 1u << HW_IRQ_ACI;
    }
    if (apu_irq()) {
        lines |= 1u << HW_IRQ_APU;
    }
    if (usb_irq()) {
        lines |= 1u << HW_IRQ_USB0;
    }
    if (net_irq()) {
        lines |= 1u << HW_IRQ_NIC;
    }
    return lines;
}

static uint32_t pramin(uint32_t off) { return off + 4 <= NV_PRAMIN_SIZE ? nv_ld(NV_PRAMIN + off) : 0; }

/* Un objeto en la tabla hash del canal (RAMHT): su instancia en PRAMIN, o 0. */
static uint32_t ramht_find(uint32_t handle)
{
    uint32_t ht = nv_ld(NV_PFIFO_RAMHT);
    uint32_t base = (ht & 0x1F0u) << 8;
    uint32_t size = 1u << (((ht >> 16) & 3) + 12);
    unsigned bits = (unsigned)__builtin_ctz(size) - 1;
    uint32_t hash = 0;
    for (uint32_t h = handle; h; h >>= bits) {
        hash ^= h & ((1u << bits) - 1);
    }
    hash ^= (nv_ld(NV_PFIFO_CACHE1_PUSH1) & 0x1Fu) << (bits - 4);
    uint32_t e = base + 8 * (hash & (size / 8 - 1));
    if (pramin(e) != handle || !(pramin(e + 4) & 0x80000000u)) {
        return 0;
    }
    return (pramin(e + 4) & 0xFFFFu) << 4;
}

static uint32_t dma_base(uint32_t inst)
{
    return ((pramin(inst + 8) & 0xFFFFF000u) | (pramin(inst) >> 20)) & 0x07FFFFFFu;
}

static uint32_t dma_of_handle(uint32_t handle)
{
    uint32_t inst = ramht_find(handle);
    return inst ? dma_base(inst) : 0;
}

static uint32_t surf_get(uint32_t mask) { return (nv_ld(NV_PGRAPH_SURFACE) & mask) >> __builtin_ctz(mask); }

static void surf_set(uint32_t mask, uint32_t v)
{
    /* v0.18.79: el flip lo escribe el hilo del push buffer y la lectura el
     * ISR del vblank (el hilo del juego): sin perder ninguno de los dos */
    uint32_t *r = (uint32_t *)(void *)(g_hw.nv + NV_PGRAPH_SURFACE);
    uint32_t old = __atomic_load_n(r, __ATOMIC_ACQUIRE), nw;
    do {
        nw = (old & ~mask) | ((v << __builtin_ctz(mask)) & mask);
    } while (!__atomic_compare_exchange_n(r, &old, nw, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
}

/* lo mismo, sumando 1 módulo mod de una vez (el vblank: READ + 1) */
static void surf_inc(uint32_t mask, uint32_t modmask)
{
    uint32_t *r = (uint32_t *)(void *)(g_hw.nv + NV_PGRAPH_SURFACE);
    uint32_t old = __atomic_load_n(r, __ATOMIC_ACQUIRE), nw;
    do {
        uint32_t mod = (old & modmask) >> __builtin_ctz(modmask), cur = (old & mask) >> __builtin_ctz(mask);
        uint32_t v = mod ? (cur + 1) % mod : 0;
        nw = (old & ~mask) | ((v << __builtin_ctz(mask)) & mask);
    } while (!__atomic_compare_exchange_n(r, &old, nw, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
}

/* memoria física del Xbox */
static uint32_t *phys32(Kernel *k, uint32_t pa)
{
    pa &= VM_RAM_SIZE - 1;
    return pa + 4 <= VM_RAM_SIZE ? (uint32_t *)(k->vm->ram + pa) : NULL;
}

/* CLEAR_SURFACE por software: el rectángulo de la superficie de color
 * (lineal, de 16 o 32 bits) con el color de borrado. Sin dibujo todavía,
 * es lo primero que se ve de un juego. */
static bool g_skipping; /* el cuadro en curso no se dibuja (saltar cuadros) */

static void clear_color(Kernel *k, uint32_t flags)
{
    if (!(flags & 0xF0u) || !g_hw.color_inst || g_skipping) {
        return;
    }
    unsigned fmt = g_hw.surf_format & 0xF, type = (g_hw.surf_format >> 8) & 0xF;
    unsigned aa = (g_hw.surf_format >> 12) & 0xF;
    unsigned bpp = fmt == 1 || fmt == 2 || fmt == 3 ? 2 : (fmt >= 4 && fmt <= 8) ? 4 : 0;
    uint32_t pitch = g_hw.surf_pitch & 0xFFFF;
    /* v0.18.65: con swizzle, solo en la GPU (la superficie es una textura normal) */
    unsigned lw = (g_hw.surf_format >> 16) & 0xFF, lh = (g_hw.surf_format >> 24) & 0xFF;
    bool swz = type == 2 && bpp == 4 && gpu_enabled() && lw >= 1 && lw <= 11 && lh <= 11;
    /* v0.20.15: las de 16 bits que se dibujan con swizzle (las sombras de
     * Conker). El juego las borra como lineales, enteras: el tamaño va igual en
     * el formato. En la GPU son de 32 bits, con la alfa en 1. */
    if (bpp == 2 && fmt == 3 && gpu_enabled() && gpu_vulkan() && lw >= 1 && lw <= 11 && lh >= 1 && lh <= 11 &&
        (type == 2 || (type == 1 && pitch == 2u << lw))) {
        uint32_t c = g_hw.clear_value, pw = 1u << lw, ph = 1u << lh;
        uint32_t argb = 0xFF000000u | ((c >> 11 & 31) * 255 / 31) << 16 | ((c >> 5 & 63) * 255 / 63) << 8 | (c & 31) * 255 / 31;
        uint32_t cx = (g_hw.clear_h >> 16) + 1, cy = (g_hw.clear_v >> 16) + 1;
        unsigned m = (flags & 0x10 ? 4u : 0) | (flags & 0x20 ? 2u : 0) | (flags & 0x40 ? 1u : 0);
        if (gpu_clear_color(dma_base(g_hw.color_inst) + g_hw.color_offset, pw * 4, (int)ph, (int)(g_hw.clear_h & 0xFFFF),
                            (int)(g_hw.clear_v & 0xFFFF), (int)(cx < pw ? cx : pw), (int)(cy < ph ? cy : ph), argb,
                            m | (m ? 8u : 0) | 0x10u | lh << 8)) {
            g_hw.st.clears++;
            return; /* v0.20.17: la RAM queda como está, igual que con las de 32 bits */
        }
    }
    if (type != 1 && !swz) {
        return;
    }
    if ((fmt == 9 || fmt == 0xA) && pitch) { /* v0.20.39: de 8 bits (B8) y G8B8 */
        const uint32_t b = fmt == 9 ? 1 : 2, w = pitch / b, c = g_hw.clear_value, a0 = dma_base(g_hw.color_inst) + g_hw.color_offset;
        const uint32_t ex = aa ? 2 : 1, ey = aa == 2 ? 2 : 1;
        uint32_t cx = ((g_hw.clear_h >> 16) + 1) * ex, cy = ((g_hw.clear_v >> 16) + 1) * ey, x0 = (g_hw.clear_h & 0xFFFF) * ex, y0 = (g_hw.clear_v & 0xFFFF) * ey;
        cx = cx < w ? cx : w;
        const unsigned m = (flags & 0x40 ? 1u : 0) | (b == 2 && (flags & 0x20) ? 2u : 0);
        if (!a0 || !m || x0 >= cx || y0 >= cy) {
            return;
        }
        if (!(gpu_enabled() && gpu_vulkan() &&
              gpu_clear_color(a0, w * 4, (int)cy, (int)x0, (int)y0, (int)cx, (int)cy, 0xFF000000u | (c & 0xFFFF),
                              (m == (b == 1 ? 1u : 3u) ? 0xFu : m) | b << 5))) {
            for (uint32_t y = y0; y < cy && phys32(k, a0 + y * pitch + cx * b - 4); y++) {
                for (uint32_t x = x0; x < cx; x++) {
                    uint8_t *p = k->vm->ram + ((a0 + y * pitch + x * b) & (VM_RAM_SIZE - 1));
                    p[0] = m & 1 ? (uint8_t)c : p[0];
                    if (m & 2) {
                        p[1] = (uint8_t)(c >> 8);
                    }
                }
            }
        }
        g_hw.st.clears++;
        return;
    }
    if (swz) {
        pitch = (1u << lw) * 4u;
    }
    if (!bpp || !pitch) {
        return;
    }
    unsigned fx = aa ? 2 : 1, fy = aa == 2 ? 2 : 1;
    uint32_t x1 = (g_hw.clear_h & 0xFFFF) * fx, x2 = ((g_hw.clear_h >> 16) + 1) * fx;
    uint32_t y1 = (g_hw.clear_v & 0xFFFF) * fy, y2 = ((g_hw.clear_v >> 16) + 1) * fy;
    uint32_t cw = ((g_hw.clip_h >> 16) ? (g_hw.clip_h >> 16) : 4096) * fx;
    uint32_t ch = ((g_hw.clip_v >> 16) ? (g_hw.clip_v >> 16) : 4096) * fy;
    if (x2 > cw) x2 = cw;
    if (y2 > ch) y2 = ch;
    if (x2 > pitch / bpp) x2 = pitch / bpp;
    if (swz && y2 > (1u << lh)) y2 = 1u << lh;
    if (x1 >= x2 || y1 >= y2) {
        return;
    }
    uint32_t mask = 0;
    if (bpp == 4) {
        mask = (flags & 0x10 ? 0x00FF0000u : 0) | (flags & 0x20 ? 0x0000FF00u : 0) |
               (flags & 0x40 ? 0x000000FFu : 0) | (flags & 0x80 ? 0xFF000000u : 0);
    } else {
        mask = (flags & 0x10 ? 0xF800u : 0) | (flags & 0x20 ? 0x07E0u : 0) | (flags & 0x40 ? 0x001Fu : 0);
    }
    uint32_t base = dma_base(g_hw.color_inst) + g_hw.color_offset;
    uint32_t val = g_hw.clear_value;
    if (!base) { /* v0.20.38: sin superficie de color (un mapa de sombras): en la dirección 0 hay otra cosa */
        return;
    }
    if (bpp == 4 && gpu_enabled()) { /* 4c: la superficie vive en la GPU */
        unsigned m4 = (flags & 0x10 ? 4u : 0) | (flags & 0x20 ? 2u : 0) | (flags & 0x40 ? 1u : 0) | (flags & 0x80 ? 8u : 0);
        if (swz) {
            m4 |= 0x10u | lh << 8; /* con swizzle y su alto (log2) */
        }
        if (gpu_clear_color(base, pitch, (int)y2, (int)x1, (int)y1, (int)x2, (int)y2, val, m4)) {
            g_hw.st.clears++;
            return;
        }
    }
    if (swz) {
        return;
    }
    if (bpp == 2 && gpu_enabled() && gpu_vulkan() && (flags & 0x70)) { /* v0.20.39: de 16 bits, también en la gráfica */
        const uint32_t c = val, r = fmt == 3 ? c >> 11 & 31 : c >> 10 & 31, g = fmt == 3 ? (c >> 5 & 63) * 255 / 63 : (c >> 5 & 31) * 255 / 31;
        const unsigned m = (flags & 0x10 ? 4u : 0) | (flags & 0x20 ? 2u : 0) | (flags & 0x40 ? 1u : 0);
        if (gpu_clear_color(base, pitch * 2, (int)y2, (int)x1, (int)y1, (int)x2, (int)y2,
                            0xFF000000u | r * 255 / 31 << 16 | g << 8 | (c & 31) * 255 / 31, m | 8u | (fmt == 3 ? 3u : 4u) << 5)) {
            g_hw.st.clears++;
            return;
        }
    }
    for (uint32_t y = y1; y < y2; y++) {
        uint32_t row = base + y * pitch;
        if (!phys32(k, row + x2 * bpp - 4)) {
            break;
        }
        uint8_t *p = k->vm->ram + ((row + x1 * bpp) & (VM_RAM_SIZE - 1));
        if (bpp == 4) {
            uint32_t *q = (uint32_t *)p;
            for (uint32_t x = x1; x < x2; x++, q++) {
                *q = (*q & ~mask) | (val & mask);
            }
        } else {
            uint16_t *q = (uint16_t *)p;
            for (uint32_t x = x1; x < x2; x++, q++) {
                *q = (uint16_t)((*q & ~mask) | (val & mask));
            }
        }
    }
    g_hw.st.clears++;
}

/* Bytes por vértice de INLINE_ARRAY: los atributos con tamaño (tipos del
 * NV2A: 0 UB_D3D y 4 UB_OGL de 1 byte, 1 S1 y 5 S32K de 2, 2 F de 4, 6 CMP
 * empaquetado en 4). */
static unsigned inline_stride(void)
{
    unsigned bytes = 0;
    for (int i = 0; i < 16; i++) {
        unsigned type = g_hw.va_format[i] & 0xF, size = (g_hw.va_format[i] >> 4) & 0xF;
        if (!size) {
            continue;
        }
        unsigned ts = type == 2 ? 4 : (type == 1 || type == 5) ? 2 : 1;
        bytes += type == 6 ? 4 : size * ts;
    }
    return bytes;
}

/* SET_BEGIN_END y los vértices: cuenta lo que el juego dibuja en el cuadro. */
/* v0.18.74: el destino de color actual ¿puede ser la pantalla? (lineal y
 * con el ancho de la pantalla). Al terminar un cuadro Halo 2 a veces deja
 * puesto otro destino (una textura con swizzle de la pantalla de carga): se
 * mostraba ese, leído como 640x480, y se veía como ruido de colores. */
static uint32_t g_screen_target;
/* v0.20.48: la última del ancho exacto de la pantalla en la que se dibujó, y si
 * fue en este cuadro (con antialiasing hay otra, del doble: esa no se muestra) */
static uint32_t g_exact_target;
static bool g_exact_now;

static bool screen_like(void)
{
    if (!g_hw.color_inst || ((g_hw.surf_format >> 8) & 0xF) != 1) {
        return false;
    }
    uint32_t pitch = g_hw.surf_pitch & 0xFFFF, avp = g_hw.av_pitch;
    unsigned aa = (g_hw.surf_format >> 12) & 0xF;
    return !avp || pitch == avp || (aa && pitch == 2 * avp);
}

static void note_screen(void)
{
    if (screen_like()) {
        g_screen_target = dma_base(g_hw.color_inst) + g_hw.color_offset;
        if (g_hw.av_pitch && (g_hw.surf_pitch & 0xFFFF) == g_hw.av_pitch) {
            g_exact_target = g_screen_target;
            g_exact_now = true;
        }
    }
}

/* ---- v0.20.69: la capa de video (PVIDEO) ----
 * El NV2A puede poner una imagen de video encima de la pantalla sin dibujarla: la
 * saca directo de la RAM al mostrar. Así pone sus videos el reproductor de la XDK
 * (XMVDecoder_Play: la intro de GTA San Andreas), sin terminar ni un cuadro
 * mientras tanto: se oían y la pantalla quedaba negra. Aquí cada imagen se dibuja
 * encima de la pantalla y se muestra como un cuadro más. Si el juego también está
 * terminando cuadros, va encima de cada uno. */
#define OVL_VIVA_NS 1000000000ull   /* una imagen que no cambia en este rato ya no se pone */
#define OVL_CUADROS_NS 100000000ull /* si terminó un cuadro hace menos que esto, sale con los suyos */
static struct { pthread_mutex_t m; bool on; SwVideo v; uint64_t t; } g_ovl = {.m = PTHREAD_MUTEX_INITIALIZER};
static uint64_t g_flip_ns; /* cuándo terminó el juego su último cuadro; con __atomic */

static bool ovl_dibuja(uint32_t pantalla)
{
    pthread_mutex_lock(&g_ovl.m);
    SwVideo v = g_ovl.v;
    const bool hay = g_ovl.on && prof_now_ns() - g_ovl.t < OVL_VIVA_NS;
    pthread_mutex_unlock(&g_ovl.m);
    if (!hay || !g_hw.av_pitch || !pantalla) {
        return false;
    }
    v.dst = pantalla & (VM_RAM_SIZE - 1);
    v.dpitch = g_hw.av_pitch;
    v.dbpp = g_hw.av_format == 0x10 || g_hw.av_format == 0x11 || g_hw.av_format == 0x1C ? 2 : 4;
    v.r565 = g_hw.av_format == 0x11;
    v.scr_w = (int)(v.dpitch / (uint32_t)v.dbpp);
    v.scr_h = v.scr_w >= 1920 ? 1080 : v.scr_w >= 1280 ? 720 : 480;
    return sw_video(&v);
}

static void draw_method(uint32_t m, uint32_t v)
{
    HwDraws *d = &g_hw.cur;
    switch (m) {
    case NV097_SET_BEGIN_END:
        if (v) {
            note_screen();
            g_hw.prim = v;
            g_hw.inline_words = 0;
            d->draws++;
            d->prims |= 1u << (v & 15);
            if ((g_hw.xform_mode & 3) == 2) {
                d->program++;
            }
            unsigned n = 0;
            for (int i = 0; i < 4; i++) {
                if (g_hw.tex_control[i] & (1u << 30)) {
                    n++;
                    uint8_t f = (uint8_t)(g_hw.tex_format[i] >> 8);
                    bool seen = false;
                    for (unsigned j = 0; j < d->nformats; j++) {
                        seen |= d->formats[j] == f;
                    }
                    if (!seen && d->nformats < 8) {
                        d->formats[d->nformats++] = f;
                    }
                }
            }
            if (n) {
                d->textured++;
            }
        } else if (g_hw.inline_words) {
            unsigned st = inline_stride();
            d->vertices += st ? g_hw.inline_words * 4 / st : 0;
            g_hw.inline_words = 0;
        }
        break;
    case NV097_ARRAY_ELEMENT16: d->vertices += 2; break;
    case NV097_ARRAY_ELEMENT32: d->vertices += 1; break;
    case NV097_DRAW_ARRAYS: d->vertices += (v >> 24) + 1; break;
    case NV097_INLINE_ARRAY: g_hw.inline_words++; break;
    case NV097_SET_VERTEX4F_W: d->vertices++; d->immediate++; break;
    case NV097_SET_TRANSFORM_EXECUTION_MODE: g_hw.xform_mode = v; break;
    default:
        if (m >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT && m < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 64) {
            g_hw.va_format[(m - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4] = v;
        } else if (m >= NV097_SET_TEXTURE_FORMAT && m < NV097_SET_TEXTURE_FORMAT + 0x100 && !((m - NV097_SET_TEXTURE_FORMAT) & 0x3F)) {
            g_hw.tex_format[(m - NV097_SET_TEXTURE_FORMAT) / 0x40] = v;
        } else if (m >= NV097_SET_TEXTURE_CONTROL0 && m < NV097_SET_TEXTURE_CONTROL0 + 0x100 &&
                   !((m - NV097_SET_TEXTURE_CONTROL0) & 0x3F)) {
            g_hw.tex_control[(m - NV097_SET_TEXTURE_CONTROL0) / 0x40] = v;
        }
        break;
    }
}

/* v0.20.39: límite de FPS. Un juego que calcula cada cuadro con el tiempo que
 * pasó (Unreal Championship 2) pide 60 por segundo; si la CPU no alcanza, ni
 * salen los 60 ni su reloj va al 100 %, y el sonido se estira. Con la gráfica
 * reteniendo cada cuadro dos vblanks, como una más lenta, el juego hace la
 * mitad de cuadros, cada uno del doble, y todo va a su velocidad. */
static unsigned g_flip_min;
static uint32_t g_flip_vb; /* el vblank del último que se soltó */
void hw_set_flip_min(unsigned vblanks) { __atomic_store_n(&g_flip_min, vblanks, __ATOMIC_RELAXED); }
unsigned hw_flip_min(void) { return __atomic_load_n(&g_flip_min, __ATOMIC_RELAXED); }

static unsigned g_frameskip = 1, g_frame_no; /* v0.18.81: 1/1 de serie */
static uint32_t g_last_drawn; /* el destino del último cuadro que sí se dibujó */
void hw_set_frameskip(unsigned n)
{
    g_frameskip = n ? n : 1;
    if (g_frameskip == 1) {
        g_skipping = false;
        sw_set_skip(false);
    }
}
unsigned hw_frameskip(void) { return g_frameskip; }

/* ---- captura de un cuadro (para repetirlo en la PC con tools/replay.c) ---- */

typedef struct { uint32_t m, v, base; } CapRec;
static struct {
    int state;          /* 0 nada, 1 esperando el flip, 2 capturando, 3 listo, -1 error */
    char dir[160];
    uint8_t *ram;       /* la RAM al empezar el cuadro */
    CapRec *rec;
    size_t n, cap;
} g_cap;

void hw_capture_arm(const char *dir)
{
    if (g_cap.state == 1 || g_cap.state == 2) {
        return;
    }
    snprintf(g_cap.dir, sizeof(g_cap.dir), "%s", dir);
    g_cap.state = 1;
}

int hw_capture_state(void) { return __atomic_load_n(&g_cap.state, __ATOMIC_ACQUIRE); }

static void cap_write(const char *name, const void *p, size_t n)
{
    char path[200];
    snprintf(path, sizeof(path), "%s/%s", g_cap.dir, name);
    remove(path);
    FILE *f = fopen(path, "wb");
    if (!f) {
        g_cap.state = -1;
        return;
    }
    if (fwrite(p, 1, n, f) != n) {
        g_cap.state = -1;
    }
    fclose(f);
}

/* En cada flip: empezar (con la RAM de ese momento) o terminar y guardar. */
static void cap_flip(Kernel *k)
{
    if (g_cap.state == 1) {
        g_cap.ram = malloc(VM_RAM_SIZE);
        if (!g_cap.ram) {
            g_cap.state = -1;
            return;
        }
        memcpy(g_cap.ram, k->vm->ram, VM_RAM_SIZE);
        g_cap.n = 0;
        g_cap.state = 2;
        /* el estado de Kelvin al empezar (lo que el cuadro no vuelve a poner) */
        size_t ss = sw_state_size();
        void *st = malloc(ss);
        if (st) {
            sw_state_get(st);
            /* v0.20.52: y al final, qué página física es cada virtual (para seguir el
             * código y los datos del juego en la RAM de la captura) */
            size_t np = 0;
            for (uint32_t v = 0x10; v < 0x80000u; v++) {
                np += k->vm->pt[v] != 0;
            }
            uint8_t *tod = malloc(ss + 8 + np * 8);
            if (tod) {
                uint32_t *q = (uint32_t *)(void *)(tod + ss), cab[2] = {0x53474150u, 0};
                memcpy(tod, st, ss);
                size_t e = 0;
                for (uint32_t v = 0x10; v < 0x80000u && e < np; v++) {
                    if (k->vm->pt[v]) {
                        uint32_t par[2] = {v, k->vm->pt[v]};
                        memcpy((uint8_t *)q + 8 + 8 * e++, par, 8);
                    }
                }
                cab[1] = (uint32_t)e;
                memcpy(q, cab, 8);
                cap_write("cuadro_estado.bin", tod, ss + 8 + e * 8);
                free(tod);
            }
            gpu_log_save(NULL); /* vulkan.txt al día */
            free(st);
            if (g_cap.state != 2) {
                free(g_cap.ram);
                g_cap.ram = NULL;
            }
        }
    } else if (g_cap.state == 2) {
        /* v0.20.58: "listo" (3) solo con todo ya escrito. Se ponía antes: quien la manda
         * la encontraba a medias y salía sin el cuadro ni la RAM. */
        cap_write("cuadro.bin", g_cap.rec, g_cap.n * sizeof(CapRec));
        if (g_cap.state == 2) {
            cap_write("cuadro_ram.bin", g_cap.ram, VM_RAM_SIZE);
        }
        const bool bien = g_cap.state == 2;
        free(g_cap.ram);
        g_cap.ram = NULL;
        free(g_cap.rec);
        g_cap.rec = NULL;
        g_cap.cap = 0;
        if (bien) {
            __atomic_store_n(&g_cap.state, 3, __ATOMIC_RELEASE);
        }
    }
}

static void cap_method(uint32_t m, uint32_t v)
{
    if (g_cap.state != 2) {
        return;
    }
    if (g_cap.n == g_cap.cap) {
        size_t nc = g_cap.cap ? g_cap.cap * 2 : 65536;
        if (nc > (16u << 20)) {
            return;
        }
        CapRec *n = realloc(g_cap.rec, nc * sizeof(CapRec));
        if (!n) {
            return;
        }
        g_cap.rec = n;
        g_cap.cap = nc;
    }
    uint32_t base = 0;
    if (m == 0x0184 || m == 0x0188 || m == 0x0194 || m == 0x0198 || m == 0x019C || m == 0x01A0) {
        base = dma_of_handle(v);
    }
    g_cap.rec[g_cap.n++] = (CapRec){m, v, base};
}

/* GET_REPORT: escribe en la RAM cuántos píxeles pasaron la prueba de Z desde
 * CLEAR_REPORT_VALUE (lo usan las pruebas de visibilidad: luces, destellos). */
static void get_report(Kernel *k, uint32_t v)
{
    g_hw.st.reports++;
    if (!g_hw.report_inst) {
        g_hw.st.reports_noinst++;
    }
    if (g_hw.report_inst) {
        uint32_t pa = dma_base(g_hw.report_inst) + (v & 0x00FFFFFFu);
        uint32_t *p = phys32(k, pa);
        if (p && phys32(k, pa + 12)) {
            if (!sw_skipping() && gpu_query_report(pa, k->now_ns)) {
                g_hw.st.report_last = 0x10000;
                return; /* Vulkan: lo escribe el hilo de la GPU al terminar */
            }
            /* en los cuadros que no se dibujan (saltar cuadros) no hay
             * cuenta: la última de ese mismo informe */
            static struct {
                uint32_t off, n;
            } last[64];
            unsigned slot = ((v & 0x00FFFFFFu) >> 4) & 63;
            uint32_t n;
            if (sw_skipping()) {
                n = last[slot].off == (v & 0x00FFFFFFu) ? last[slot].n : 0;
            } else {
                n = sw_zpass_result();
                last[slot].off = v & 0x00FFFFFFu;
                last[slot].n = n;
            }
            g_hw.st.report_last = n;
            g_hw.st.reports_zero += n == 0;
            uint64_t ts = k->now_ns;
            p[0] = (uint32_t)ts;
            p[1] = (uint32_t)(ts >> 32);
            p[2] = n;
            __atomic_store_n(&p[3], 0, __ATOMIC_RELEASE);
        }
    }
}

/* Un método del push buffer. Devuelve PB_GO o el motivo de parar. */
/* v0.20.12: cuántas veces pide el juego cada método de Kelvin (diag.c) */
static uint32_t g_mc[2048];
static bool g_mc_on;
void hw_count_methods(bool on)
{
    memset(g_mc, 0, sizeof(g_mc));
    g_mc_on = on;
}
const uint32_t *hw_method_counts(void) { return g_mc; }

static int pb_method(Kernel *k, unsigned subch, uint32_t m, uint32_t v)
{
    if (g_mc_on && g_hw.obj_class[subch] == 0x97) {
        g_mc[(m >> 2) & 2047]++;
    }
    /* v0.18.68: qué manda el juego tras apagar la prueba de visibilidad (el
     * informe nunca llega por GET_REPORT: ¿por dónde lo pide?) */
    if (g_hw.st.after_n < 8) {
        g_hw.st.after_off[g_hw.st.after_n][0] = (uint32_t)subch << 16 | m;
        g_hw.st.after_off[g_hw.st.after_n][1] = v;
        g_hw.st.after_n++;
    }
    if (m == 0) { /* SET_OBJECT */
        uint32_t inst = ramht_find(v);
        g_hw.obj_inst[subch] = inst;
        g_hw.obj_class[subch] = inst ? (uint8_t)pramin(inst) : 0;
        return PB_GO;
    }
    if (m == 0x0050) { /* SET_REFERENCE */
        nv_st(NV_PFIFO_CACHE1_REF, v);
        return PB_GO;
    }
    if (m == 0x0100) { /* NO_OPERATION: con argumento, una trampa para el ISR de D3D */
        if (!v) {
            return PB_GO;
        }
        nv_st(NV_PGRAPH_TRAPPED_ADDR, subch << 16 | m);
        nv_st(NV_PGRAPH_TRAPPED_DATA, v);
        nv_st(NV_PGRAPH_NSOURCE, 1);
        nv_or(NV_PGRAPH_INTR, 1u << 20);
        g_hw.st.traps++;
        __atomic_store_n(&k->irq_kick, 1, __ATOMIC_RELEASE); /* que el ISR de D3D la atienda ya, no al final del turno */
        return PB_TRAP;
    }
    if (g_hw.obj_class[subch] == 0x44 && m == 0x0310) {
        /* v0.18.82: NV044_SET_MONOCHROME_COLOR0 (como xemu): va a PGRAPH_PATT_COLOR0.
         * El D3D de Halo 2 lo usa para saber hasta dónde llegó la GPU (la
         * dirección del push buffer << 5 y un contador en los bits 2-6) y la
         * espera en 003FA910 lo lee en un bucle; antes quedaba siempre en 0:
         * el juego se trababa (cinemáticas, la pantalla quieta) o esperaba de más */
        nv_st(NV_PGRAPH_PATT_COLOR0, v);
        g_hw.st.patt++;
        return PB_GO;
    }
    if (g_hw.obj_class[subch] != 0x97) {
        /* el informe de visibilidad no es de ninguna otra clase: si llega por
         * otro subcanal (clase mal hallada), igual se atiende; si no, el juego
         * esperaba un resultado que nunca llegaba */
        if (m == NV097_GET_REPORT) {
            g_hw.st.reports_other++;
            g_hw.st.other_class = g_hw.obj_class[subch] | (uint32_t)subch << 8 | 0x10000u;
            get_report(k, v);
        }
        return PB_GO;
    }
    if ((m & ~0x3Fu) == 0x17C0u) {
        g_hw.st.m17c[(m >> 2) & 15]++;
        if (m == 0x17CC && v) {
            g_hw.st.zpass_on++;
        }
        if (m == 0x17CC && !v) {
            g_hw.st.zpass_off++;
            g_hw.st.after_n = 0; /* los 8 siguientes */
        }
    }
    draw_method(m, v);
    cap_method(m, v);
    sw_method(m, v);
    switch (m) { /* Kelvin */
    case NV097_SET_FLIP_READ: surf_set(SURF_READ, v); break;
    case NV097_SET_FLIP_WRITE: surf_set(SURF_WRITE, v); break;
    case NV097_SET_FLIP_MODULO: surf_set(SURF_MODULO, v); break;
    case NV097_FLIP_INCREMENT_WRITE: {
        surf_inc(SURF_WRITE, SURF_MODULO);
        g_hw.st.flips++;
        __atomic_store_n(&g_flip_ns, prof_now_ns(), __ATOMIC_RELAXED);
        if (hw_flip_hook) {
            hw_flip_hook();
        }
        cap_flip(k);
        /* saltar cuadros: dibujar solo 1 de cada g_frameskip (no al capturar) */
        g_frame_no++;
        uint32_t done = !g_hw.color_inst ? 0 : screen_like() || !g_screen_target
                                                  ? dma_base(g_hw.color_inst) + g_hw.color_offset
                                                  : g_screen_target;
        if (g_exact_now && done && (g_hw.surf_pitch & 0xFFFF) != g_hw.av_pitch) {
            done = g_exact_target;
        }
        g_exact_now = false;
        if (done && !screen_like()) {
            g_hw.st.flip_other++;
        }
        if (!g_skipping && done) {
            g_last_drawn = done;
            {
                int zf = g_zone;
                g_zone = Z_FLIP;
                ovl_dibuja(g_last_drawn);
                gpu_flush_surface_async(g_last_drawn); /* 4c: el cuadro terminado, a la RAM (para la pantalla; sin esperar a la GPU) */
                g_zone = zf;
            }
        }
        gpu_end_frame();
        sw_frame_end();
        {
            /* v0.18.74: con el hilo de la GPU, se salta un cuadro solo si la
             * GPU todavía no terminó el anterior (y a lo sumo g_frameskip - 1
             * seguidos): si la GPU da abasto se ven todos (antes, con 1/2, se
             * veía la mitad siempre aunque la GPU estuviera libre: saltos) */
            static unsigned run;
            int behind = gpu_frames_behind();
            bool cap = g_cap.state == 2 || g_cap.state == 1;
            if (g_frameskip <= 1 || cap) {
                g_skipping = false;
            } else if (behind < 0) {
                g_skipping = (g_frame_no % g_frameskip) != 0;
            } else {
                g_skipping = behind >= 2 && run + 1 < g_frameskip;
            }
            run = g_skipping ? run + 1 : 0;
            if (g_skipping) {
                g_hw.st.frames_skipped++;
            }
        }
        sw_set_skip(g_skipping);
        if (done) {
            g_hw.last_target = done;
        }
        g_hw.st.last = g_hw.cur; /* el cuadro terminado */
        g_hw.st.total_draws += g_hw.cur.draws;
        memset(&g_hw.cur, 0, sizeof(g_hw.cur));
        break;
    }
    case NV097_FLIP_STALL:
        if (surf_get(SURF_READ) == surf_get(SURF_WRITE)) {
            return PB_FLIP; /* hasta que el ISR del vblank haga el flip */
        }
        if (g_flip_min > 1) { /* y, con límite, hasta el vblank que toca */
            uint32_t vb = __atomic_load_n(&g_hw.st.vblanks, __ATOMIC_RELAXED);
            if (vb - g_flip_vb < g_flip_min) {
                return PB_FLIP;
            }
            g_flip_vb = vb;
        }
        break;
    case NV097_SET_CONTEXT_DMA_SEMAPHORE: g_hw.sem_inst = ramht_find(v); break;
    case NV097_SET_CONTEXT_DMA_REPORT: g_hw.report_inst = ramht_find(v); break;
    case NV097_SET_SEMAPHORE_OFFSET: g_hw.sem_offset = v; break;
    case NV097_SET_CONTEXT_DMA_COLOR: g_hw.color_inst = ramht_find(v); break;
    case NV097_SET_SURFACE_CLIP_HORIZONTAL: g_hw.clip_h = v; break;
    case NV097_SET_SURFACE_CLIP_VERTICAL: g_hw.clip_v = v; break;
    case NV097_SET_SURFACE_FORMAT: g_hw.surf_format = v; break;
    case NV097_SET_SURFACE_PITCH: g_hw.surf_pitch = v; break;
    case NV097_SET_SURFACE_COLOR_OFFSET: g_hw.color_offset = v; break;
    case NV097_SET_COLOR_CLEAR_VALUE: g_hw.clear_value = v; break;
    case NV097_SET_CLEAR_RECT_HORIZONTAL: g_hw.clear_h = v; break;
    case NV097_SET_CLEAR_RECT_VERTICAL: g_hw.clear_v = v; break;
    case NV097_CLEAR_SURFACE: {
        int zc = g_zone;
        g_zone = Z_CLEAR;
        if (v & 0xF0u) {
            note_screen();
        }
        clear_color(k, v);
        g_zone = zc;
        break;
    }
    case NV097_SEMAPHORE_RELEASE:
        if (g_hw.sem_inst) {
            uint32_t *p = phys32(k, dma_base(g_hw.sem_inst) + g_hw.sem_offset);
            if (p) {
                /* con el push buffer en su hilo: lo de antes, visible antes */
                __atomic_store_n(p, v, __ATOMIC_RELEASE);
                g_hw.st.sem_releases++;
                g_gpu_epoch++;
            }
        }
        break;
    case 0x17C8: /* CLEAR_REPORT_VALUE */
        g_hw.st.zpass_tests++;
        break;
    case NV097_GET_REPORT: /* los píxeles que pasaron Z (pruebas de visibilidad), informe listo */
        get_report(k, v);
        break;
    default:
        break;
    }
    return PB_GO;
}

/* v0.22.9: métodos de Kelvin que aquí no le importan a nadie más que a
 * sw_method (estado del dibujo, combiners, programas y constantes, direcciones
 * de los vértices): un paquete entero de ellos va de una vez. */
static bool pb_plain(uint32_t m, uint32_t n)
{
    static const uint16_t r[][2] = {{0x0260, 0x0400}, {0x09C0, 0x09CC}, {0x0A20, 0x0C00}, {0x1720, 0x1760}, {0x1E20, 0x1E60}};
    uint32_t e = m + 4 * n;
    for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++) {
        if (m >= r[i][0] && e <= r[i][1]) {
            return true;
        }
    }
    return false;
}

/* v0.20.50: hasta dónde se leyó, contra el GET que ve el juego: siempre menos de 8 KB (pruebas) */
static inline void pb_atraso(uint32_t bytes)
{
    if (bytes > g_hw.st.pb_atraso) {
        g_hw.st.pb_atraso = bytes;
    }
}

/* v0.20.52: el push buffer está parado en un FLIP_STALL (el cuadro ya está, falta
 * el vblank) y detrás hay trabajo del cuadro siguiente; y si el juego va detrás
 * del tiempo de verdad (se mira en cada vblank). Ver kps_adelanta_flip. */
#define DETRAS_BYTES 1024u
static int g_flip_espera, g_atrasado;
bool hw_flip_espera(uint64_t *vblank)
{
    if (!g_hw.nv || !__atomic_load_n(&g_flip_espera, __ATOMIC_ACQUIRE) || surf_get(SURF_READ) != surf_get(SURF_WRITE) ||
        (nv_ld(NV_PCRTC_INTR_0) & 1) || !(nv_ld(NV_PCRTC_INTR_EN_0) & 1)) {
        return false; /* o el ISR del último vblank todavía no corrió */
    }
    *vblank = g_hw.next_vblank;
    return true;
}

/* Recorre el push buffer de GET a PUT (o hasta tener que esperar). */
static void pb_run_(Kernel *k);

static void pb_run(Kernel *k)
{
    prof_push(PROF_GPU);
    ZONE_SET(Z_PB);
    pb_run_(k);
    ZONE_END();
    prof_pop();
}

static void pb_run_(Kernel *k)
{
    uint32_t inst = (nv_ld(NV_PFIFO_CACHE1_DMA_INSTANCE) & 0xFFFFu) << 4;
    uint32_t base = 0, limit = 0x07FFFFFFu;
    if (inst && inst + 12 <= NV_PRAMIN_SIZE) {
        base = dma_base(inst);
        limit = pramin(inst + 4);
    }
    uint32_t get = nv_ld(NV_PFIFO_CACHE1_DMA_GET), put = nv_ld(NV_PFIFO_CACHE1_DMA_PUT);
    unsigned branches = 0;
    uint32_t dicho = get; /* el GET que ve el juego */
    g_hw.stall = PB_GO;
    __atomic_store_n(&g_flip_espera, 0, __ATOMIC_RELAXED);
    for (unsigned budget = 0; get != put && budget < 4000000; budget++) {
        /* v0.18.79: que el juego vea el avance (el hilo). v0.20.50: cada 1 KB, y antes
         * de leer un paquete largo. D3D cambia órdenes que ya mandó si GET dice que
         * faltan 8 KB o más para llegar a ellas (así se avisa a sí mismo cuando la
         * GPU pase por ahí, y espera ese aviso). Se decía cada 4096 palabras justas,
         * y con los paquetes enteros casi nunca caía en el número: la GPU ya había
         * pasado, el aviso no llegaba y el juego se quedaba para siempre (Prince of
         * Persia: The Two Thrones, en el menú). */
        if (get - dicho >= 1024u || !budget || (g_hw.left > 64 && get != dicho)) {
            nv_st(NV_PFIFO_CACHE1_DMA_GET, get);
            __atomic_thread_fence(__ATOMIC_SEQ_CST); /* antes de leer lo que sigue */
            dicho = get;
            put = nv_ld(NV_PFIFO_CACHE1_DMA_PUT);
        }
        if (!(nv_rx(NV_PGRAPH_FIFO) & 1) || (nv_rx(NV_PGRAPH_INTR) & (1u << 20))) {
            g_hw.stall = (nv_ld(NV_PGRAPH_INTR) & (1u << 20)) ? PB_TRAP : PB_FIFO;
            break;
        }
        if (get > limit) {
            g_hw.stall = PB_ERROR;
            break;
        }
        uint32_t *w = phys32(k, base + get);
        if (!w) {
            g_hw.stall = PB_ERROR;
            break;
        }
        if (g_hw.left > 1 && g_hw.noninc && put > get && g_hw.obj_class[g_hw.subch] == 0x97 &&
            (g_hw.method == NV097_ARRAY_ELEMENT16 || g_hw.method == NV097_INLINE_ARRAY) && g_cap.state != 2 &&
            g_hw.st.after_n >= 8) {
            /* v0.18.92: los índices (ARRAY_ELEMENT16) y vértices en línea
             * (INLINE_ARRAY) de un paquete, de una vez: en Halo 2 son ~85% de
             * las palabras del push buffer (118 000 de 138 000 en un cuadro),
             * y cada una pasaba por pb_method, draw_method y sw_method */
            uint32_t pa = (base + get) & (VM_RAM_SIZE - 1);
            uint32_t n = g_hw.left;
            uint32_t room = (VM_RAM_SIZE - pa) / 4, upto = (put - get) / 4, lim = (limit - get) / 4 + 1;
            n = n < room ? n : room;
            n = n < upto ? n : upto;
            n = n < lim ? n : lim;
            n = n < 1024 ? n : 1024;
            if (n > 1) {
                pb_atraso(get + 4 * n - dicho);
                if (g_hw.method == NV097_ARRAY_ELEMENT16) {
                    g_hw.cur.vertices += 2 * n;
                    sw_array_elements16(w, n);
                } else {
                    g_hw.inline_words += n;
                    sw_inline_words(w, n);
                }
                get += 4 * n;
                g_hw.left -= n;
                g_hw.st.pb_words += n;
                budget += n - 1;
                continue;
            }
        }
        if (g_hw.left && !g_hw.noninc && put > get && g_hw.obj_class[g_hw.subch] == 0x97 && g_cap.state != 2 &&
            g_hw.st.after_n >= 8 && (put - get) / 4 >= g_hw.left && get + 4 * g_hw.left <= limit &&
            ((base + get) & (VM_RAM_SIZE - 1)) + 4 * g_hw.left <= VM_RAM_SIZE && pb_plain(g_hw.method, g_hw.left)) {
            uint32_t n = g_hw.left;
            pb_atraso(get + 4 * n - dicho);
            sw_method_run(g_hw.method, w, n);
            get += 4 * n;
            g_hw.method += 4 * n;
            g_hw.left = 0;
            g_hw.st.pb_words += n;
            budget += n - 1;
            continue;
        }
        if (g_hw.left) { /* datos del paquete */
            int r = pb_method(k, g_hw.subch, g_hw.method, *w);
            if (r == PB_FLIP) {
                g_hw.stall = r; /* el método se repite cuando haya flip */
                put = nv_ld(NV_PFIFO_CACHE1_DMA_PUT);
                if (put - (get + 4) >= DETRAS_BYTES) { /* sin signo: si PUT dio la vuelta, también */
                    __atomic_store_n(&g_flip_espera, 1, __ATOMIC_RELEASE);
                    if (__atomic_load_n(&g_atrasado, __ATOMIC_RELAXED)) {
                        __atomic_store_n(&k->irq_kick, 1, __ATOMIC_RELEASE); /* que el juego lo mire ya */
                    }
                }
                break;
            }
            get += 4;
            g_hw.left--;
            g_hw.st.pb_words++;
            if (!g_hw.noninc) {
                g_hw.method += 4;
            }
            if (r != PB_GO) {
                g_hw.stall = r;
                break;
            }
            continue;
        }
        uint32_t cmd = *w;
        pb_atraso(get + 4 - dicho);
        g_hw.st.pb_words++;
        if ((cmd & 0xE0000003u) == 0x20000000u) { /* salto antiguo */
            get = cmd & 0x1FFFFFFCu;
        } else if ((cmd & 3) == 1) { /* salto */
            get = cmd & ~3u;
        } else if ((cmd & 3) == 2) { /* llamada */
            g_hw.sub_active = true;
            g_hw.sub_return = get + 4;
            nv_st(NV_PFIFO_CACHE1_DMA_SUBROUTINE, g_hw.sub_return | 1);
            get = cmd & ~3u;
        } else if (cmd == 0x00020000u) { /* vuelta */
            g_hw.sub_active = false;
            nv_st(NV_PFIFO_CACHE1_DMA_SUBROUTINE, g_hw.sub_return);
            get = g_hw.sub_return;
        } else if ((cmd & 0xE0030003u) == 0 || (cmd & 0xE0030003u) == 0x40000000u) {
            g_hw.method = cmd & 0x1FFCu;
            g_hw.subch = (uint8_t)((cmd >> 13) & 7);
            g_hw.left = (cmd >> 18) & 0x7FFu;
            g_hw.noninc = (cmd & 0x40000000u) != 0;
            get += 4;
            branches = 0;
            continue;
        } else {
            g_hw.stall = PB_ERROR;
            break;
        }
        if (++branches > 65536) {
            g_hw.stall = PB_ERROR;
            break;
        }
    }
    nv_st(NV_PFIFO_CACHE1_DMA_GET, get);
    g_hw.st.pb_stall = (unsigned)g_hw.stall;
}

/* v0.20.40: esperar a la GPU preguntando. D3DDevice_IsBusy compara PUT y GET del
 * push buffer, y hay juegos que la llaman en un bucle hasta que diga que no
 * (Need for Speed: Underground, en cada pantalla de carga y a media carrera).
 * Cada vuelta son 16 instrucciones, 16 ns de su tiempo, pero leer los registros
 * tarda aquí veinte veces más: esperar un vblank, 17 ms, tardaba 330. Si pregunta
 * lo mismo SONDEOS veces seguidas sin hacer nada más, es una espera como las
 * otras (kps_idle_skip): se espera al hilo de la GPU o se salta al vblank. */
#define SONDEOS 64u
#ifdef __SWITCH__
#define SONDEO_NS 20000u /* más que eso entre una y otra: algo hizo */
#else
#define SONDEO_NS 1000000u /* en las pruebas con qemu, en un servidor ocupado, cada vuelta tarda mucho más */
#endif
static void sondeo(Kernel *k, uint32_t get)
{
    static uint32_t visto;
    static unsigned n;
    static uint64_t antes;
    if (get == nv_ld(NV_PFIFO_CACHE1_DMA_PUT) || get != visto) {
        visto = get;
        n = 0;
        return;
    }
    uint64_t t = prof_now_ns();
    n = t - antes < SONDEO_NS ? n + 1 : 0;
    antes = t;
    if (n >= SONDEOS) {
        n = 0;
        k->sondea = true;
        __atomic_store_n(&k->irq_kick, 1, __ATOMIC_RELEASE); /* que la CPU vuelva ya */
    }
}

/* v0.20.47: la curva de brillo (gamma) del conversor de video: 256 pasos de
 * rojo, verde y azul por los que pasa todo lo que sale a la pantalla. El D3D
 * la carga byte a byte después de un vblank (D3DDevice_SetGammaRamp: el índice
 * en 6813C8 y luego 768 datos en 6813C9). XboxNX nunca la usó: Black dibuja a
 * media luz y con ella la dobla (127 sale como 245), y Unreal Championship 2
 * saca 183 de 127, así que se veían oscuros. */
#define NV_USER_DAC_READ_INDEX  0x6813C7u
#define NV_USER_DAC_WRITE_INDEX 0x6813C8u
#define NV_USER_DAC_DATA        0x6813C9u
static struct { uint8_t t[768]; unsigned w, r, cambios; bool nueva; } g_dac;
void (*hw_gamma_hook)(const uint8_t *rgb); /* 256 veces rojo, verde y azul */

static void dac_init(void)
{
    memset(&g_dac, 0, sizeof(g_dac));
    for (unsigned i = 0; i < 768; i++) {
        g_dac.t[i] = (uint8_t)(i / 3);
    }
    if (hw_gamma_hook) {
        hw_gamma_hook(g_dac.t);
    }
}

/* Al vblank siguiente, ya con la curva entera. */
static void dac_vblank(void)
{
    if (g_dac.nueva) {
        g_dac.nueva = false;
        g_dac.cambios++;
        if (hw_gamma_hook) {
            hw_gamma_hook(g_dac.t);
        }
    }
}

unsigned hw_gamma(uint8_t *rgb)
{
    if (rgb) {
        memcpy(rgb, g_dac.t, sizeof(g_dac.t));
    }
    return g_dac.cambios;
}

static uint32_t nv_read(Kernel *k, uint32_t off, int size)
{
    uint32_t word = off & ~3u, v;
    if (size == 1 && (off == NV_USER_DAC_DATA || off == NV_USER_DAC_WRITE_INDEX)) {
        if (off == NV_USER_DAC_WRITE_INDEX) {
            return g_dac.w / 3;
        }
        v = g_dac.t[g_dac.r];
        g_dac.r = (g_dac.r + 1) % 768;
        return v;
    }
    switch (word) {
    case NV_PMC_INTR_0: v = pmc_intr(); break;
    case NV_PFIFO_RUNOUT_STATUS:
    case NV_PFIFO_CACHE1_STATUS:
        v = nv_ld(NV_PFIFO_CACHE1_DMA_GET) == nv_ld(NV_PFIFO_CACHE1_DMA_PUT) ? 0x10 : 0; /* vacía */
        break;
    case NV_PFIFO_CACHE1_DMA_PUSH:
        v = nv_ld(word) & ~0x10u; /* nunca ocupada */
        break;
    case NV_USER_DMA_PUT:
    case NV_USER_DMA_GET:
    case NV_USER_REF:
        v = nv_ld(word - NV_USER_DMA_PUT + NV_PFIFO_CACHE1_DMA_PUT);
        if (word == NV_USER_DMA_GET) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST); /* v0.20.50: lo que el juego escribió antes, ya a la vista */
            v = nv_ld(NV_PFIFO_CACHE1_DMA_GET);
            sondeo(k, v);
        }
        break;
    case NV_PFIFO_CACHE1_DMA_GET:
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        v = nv_ld(word);
        sondeo(k, v);
        break;
    case NV_PFB_WBC: v = 0; break;
    case NV_PTIMER_TIME_0: v = (uint32_t)k->now_ns & ~0x1Fu; break;
    case NV_PTIMER_TIME_1: v = (uint32_t)(k->now_ns >> 32) & 0x1FFFFFFFu; break;
    case NV_PCRTC_RASTER: {
        uint64_t since = k->now_ns + FRAME_NS - g_hw.next_vblank;
        v = (uint32_t)((since % FRAME_NS) * LINES / FRAME_NS);
        break;
    }
    default: v = nv_ld(word); break;
    }
    unsigned shift = (off & 3) * 8;
    return size == 4 ? v : (v >> shift) & (size == 1 ? 0xFFu : 0xFFFFu);
}

/* v0.20.69: el juego puso otra imagen en la capa de video (en su hilo) */
static void ovl_imagen(Kernel *k)
{
    const uint32_t f = nv_ld(NV_PVIDEO_FORMAT), in = nv_ld(NV_PVIDEO_SIZE_IN), out = nv_ld(NV_PVIDEO_SIZE_OUT);
    const uint32_t pi = nv_ld(NV_PVIDEO_POINT_IN), po = nv_ld(NV_PVIDEO_POINT_OUT);
    SwVideo v = {0};
    v.pa = (nv_ld(NV_PVIDEO_BASE) + nv_ld(NV_PVIDEO_OFFSET)) & (VM_RAM_SIZE - 1);
    v.pitch = f & 0x1FFF;
    v.uyvy = (f >> 16 & 3) != 1;
    v.w = (int)(in & 0x7FF), v.h = (int)(in >> 16 & 0x7FF);
    v.u = (float)(pi & 0x7FFF) / 16.0f, v.v = (float)(pi >> 16 & 0xFFFE) / 16.0f;
    v.x = (int)(po & 0xFFF), v.y = (int)(po >> 16 & 0xFFF);
    v.dw = (int)(out & 0xFFF), v.dh = (int)(out >> 16 & 0xFFF);
    v.uw = (float)v.w - v.u, v.vh = (float)v.h - v.v; /* SIZE_IN cuenta desde la dirección alineada */
    pthread_mutex_lock(&g_ovl.m);
    g_ovl.v = v, g_ovl.on = true, g_ovl.t = prof_now_ns();
    pthread_mutex_unlock(&g_ovl.m);
    g_hw.st.videos++;
    if (prof_now_ns() - __atomic_load_n(&g_flip_ns, __ATOMIC_RELAXED) < OVL_CUADROS_NS) {
        return; /* sale con el cuadro que sigue */
    }
    hw_pfifo_hold(true);
    uint32_t pantalla = nv_ld(NV_PCRTC_START) & (VM_RAM_SIZE - 1);
    if (!pantalla) {
        pantalla = g_hw.last_target;
    }
    if (ovl_dibuja(pantalla)) { /* un cuadro entero, como en FLIP_INCREMENT_WRITE */
        g_hw.cur.draws++;
        g_hw.st.flips++;
        if (hw_flip_hook) {
            hw_flip_hook();
        }
        cap_flip(k);
        g_last_drawn = g_hw.last_target = pantalla;
        gpu_flush_surface_async(pantalla);
        gpu_end_frame();
        sw_frame_end();
        g_hw.st.last = g_hw.cur;
        g_hw.st.total_draws += g_hw.cur.draws;
        memset(&g_hw.cur, 0, sizeof(g_hw.cur));
    }
    hw_pfifo_hold(false);
}

static void nv_write(Kernel *k, uint32_t off, int size, uint32_t value)
{
    if (size == 1 && off >= NV_USER_DAC_READ_INDEX && off <= NV_USER_DAC_DATA) {
        if (off == NV_USER_DAC_DATA) {
            uint8_t *d = &g_dac.t[g_dac.w];
            g_dac.nueva |= *d != (uint8_t)value;
            *d = (uint8_t)value;
            g_dac.w = (g_dac.w + 1) % 768;
        } else if (off == NV_USER_DAC_WRITE_INDEX) {
            g_dac.w = (value & 0xFF) * 3;
        } else {
            g_dac.r = (value & 0xFF) * 3;
        }
        return;
    }
    if (size != 4) {
        uint32_t word = off & ~3u, shift = (off & 3) * 8, mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
        nv_st(word, (nv_ld(word) & ~mask) | ((value << shift) & mask));
        return;
    }
    switch (off) {
    case NV_PMC_INTR_0:
        return; /* resumen de las unidades */
    case NV_PCRTC_INTR_0:
    case NV_PTIMER_INTR_0:
        nv_st(off, nv_ld(off) & ~value); /* 1 borra */
        return;
    case NV_PGRAPH_INTR:
        nv_andn(off, value);
        pb_kick(k); /* el ISR atendió la trampa: sigue */
        return;
    case NV_PTIMER_ALARM_0: {
        nv_st(off, value);
        uint32_t d = value - ((uint32_t)k->now_ns & ~0x1Fu);
        g_hw.alarm_due = d >= (uint32_t)-1000000000 ? k->now_ns : k->now_ns + d;
        g_hw.alarm_on = true;
        return;
    }
    case NV_PCRTC_START:
        if (value != nv_ld(off)) {
            g_hw.st.frames++;
        }
        nv_st(off, value);
        return;
    case NV_PGRAPH_INCREMENT:
        if (value & 2) { /* el flip del ISR del vblank: avanza la lectura */
            surf_inc(SURF_READ, SURF_MODULO);
            kps_flip_hecho(k, g_hw.st.vblanks);
            pb_kick(k);
        }
        return;
    case NV_PGRAPH_FIFO:
        nv_st(off, value);
        if (value & 1) {
            pb_kick(k);
        }
        return;
    case NV_USER_DMA_PUT:
    case NV_USER_DMA_GET:
    case NV_USER_REF:
        if (off == NV_USER_DMA_GET) { /* mover GET: con el hilo quieto */
            hw_pfifo_hold(true);
            nv_st(NV_PFIFO_CACHE1_DMA_GET, value);
            g_hw.left = 0;
            g_hw.sub_active = false;
            hw_pfifo_hold(false);
            return;
        }
        nv_st(off - NV_USER_DMA_PUT + NV_PFIFO_CACHE1_DMA_PUT, value);
        if (off == NV_USER_DMA_PUT) {
            pb_kick(k);
        }
        return;
    case NV_PVIDEO_STOP:
        nv_st(off, value);
        if (value & 1) {
            nv_st(NV_PVIDEO_BUFFER, 0);
            pthread_mutex_lock(&g_ovl.m);
            g_ovl.on = false;
            pthread_mutex_unlock(&g_ovl.m);
        }
        return;
    case NV_PVIDEO_BUFFER:
        nv_st(off, value);
        if (value & 0x11) {
            ovl_imagen(k);
        }
        return;
    default:
        nv_st(off, value);
        return;
    }
}

bool hw_mmio(void *kernel, uint32_t addr, int size, bool write, uint32_t *value)
{
    Kernel *k = kernel;
    if (addr < NV2A_BASE || !g_hw.nv) {
        return false;
    }
    g_hw.st.accesses++;
    if (addr >= APU_BASE && addr - APU_BASE + (uint32_t)size <= APU_SIZE) { /* v0.22.15: el más usado, primero y sin anotarlo */
        if (write) {
            apu_write(k, addr - APU_BASE, size, *value);
        } else {
            *value = apu_read(k, addr - APU_BASE, size);
        }
        return true;
    }
    g_hw.st.last_addr = addr;
    g_hw.st.last_write = write;
    if (addr - NV2A_BASE + (uint32_t)size <= NV2A_SIZE) {
        uint32_t off = addr - NV2A_BASE;
        if (write) {
            nv_write(k, off, size, *value);
        } else {
            *value = nv_read(k, off, size);
        }
    } else if (addr >= ACI_BASE && addr - ACI_BASE + (uint32_t)size <= ACI_SIZE) {
        if (write) {
            aci_write(k, addr - ACI_BASE, size, *value);
        } else {
            *value = aci_read(k, addr - ACI_BASE, size);
        }
    } else if (addr >= USB0_BASE && addr < USB0_BASE + USB_SIZE) {
        uint32_t off = (addr - USB0_BASE) & 0xFFC;
        if (write) {
            usb_write(off, *value);
        } else {
            *value = usb_read(off) >> (8 * (addr & 3));
        }
    } else if (addr >= USB1_BASE && addr < USB1_BASE + USB_SIZE) {
        if (!write) { /* el segundo controlador: sin nada conectado */
            uint32_t off = addr - USB1_BASE;
            *value = off == 0 ? 0x10 : off == 0x48 ? 0x204 : 0;
        }
    } else if (addr >= NIC_BASE && addr - NIC_BASE + (uint32_t)size <= NIC_SIZE) {
        if (write) {
            net_write(k, addr - NIC_BASE, size, *value);
        } else {
            *value = net_read(addr - NIC_BASE, size);
        }
    } else if (addr >= FLASH_BASE) {
        if (!write) {
            *value = 0; /* la flash: nada que leer */
        }
    } else {
        return false;
    }
    g_hw.st.last_value = *value;
    {
        HwStats *st = &g_hw.st;
        int i = 0;
        while (i < HW_RECENT - 1 && (st->recent[i].addr != addr || st->recent[i].write != write) &&
               st->recent[i].count) {
            i++;
        }
        uint32_t cnt = st->recent[i].addr == addr && st->recent[i].write == write ? st->recent[i].count : 0;
        memmove(&st->recent[1], &st->recent[0], (size_t)i * sizeof(st->recent[0]));
        st->recent[0].addr = addr;
        st->recent[0].value = *value;
        st->recent[0].write = write;
        st->recent[0].count = cnt + 1;
    }
    return true;
}

/* ================================================================ puertos */

#define ACPI_PM_TIMER   0x8008u
#define MCPX_GPIO_FIELD 0x80C0u

uint32_t hw_port_in(void *kernel, uint16_t port, int size)
{
    Kernel *k = kernel;
    uint32_t ones = size == 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1;
    switch (port) {
    case ACPI_PM_TIMER: /* 3,375 MHz */
        return (uint32_t)((unsigned __int128)k->now_ns * 3375000u / 1000000000u);
    case MCPX_GPIO_FIELD: /* bit 5: el campo de video, alterno en cada vblank */
        return (ones & ~0x20u) | ((g_hw.st.vblanks & 1) ? 0x20u : 0);
    default:
        return ones;
    }
}

void hw_port_out(void *kernel, uint16_t port, int size, uint32_t value)
{
    (void)kernel;
    (void)port;
    (void)size;
    (void)value;
}

/* ================================================================ tiempo */

/* v0.22.13: que el juego no corra más rápido que un Xbox. Antes nunca llegaba
 * al 100%; quieto en Cairo ya iba al 106%. En cada vblank, si el tiempo del
 * juego va delante del de verdad, se duerme la diferencia. v0.22.15: lo que
 * se atrasó en un cuadro pesado (hasta 0,15 s) lo recupera en los livianos que
 * siguen, sin dormir; antes, pasados dos cuadros lo daba por perdido y en un
 * combate dormía 4 de cada 30 s yendo al 74%. */
static struct { bool on; uint64_t real, guest, slept; } g_pace;
void hw_set_pace(bool on) { g_pace.on = on, g_pace.real = 0; }
uint64_t hw_paced_ns(void) { return g_pace.slept; }

#define PACE_DEBT_NS 150000000ll

/* v0.20.41: cuánto va el juego detrás del tiempo de verdad (negativo: delante),
 * a lo sumo lo que se recuerda. false: sin freno, o antes del primer vblank. */
bool hw_pace_lag(uint64_t guest, int64_t *ns)
{
    if (!g_pace.on || !g_pace.real || guest < g_pace.guest) {
        return false;
    }
    int64_t lag = (int64_t)(prof_now_ns() - g_pace.real) - (int64_t)(guest - g_pace.guest);
    *ns = lag < PACE_DEBT_NS ? lag : PACE_DEBT_NS;
    return true;
}

static void pace_vblank(uint64_t guest)
{
    if (!g_pace.on) {
        return;
    }
    uint64_t now = prof_now_ns();
    if (!g_pace.real || guest < g_pace.guest) {
        g_pace.real = now, g_pace.guest = guest;
        return;
    }
    int64_t ahead = (int64_t)(guest - g_pace.guest) - (int64_t)(now - g_pace.real);
    __atomic_store_n(&g_atrasado, ahead < -1000000, __ATOMIC_RELAXED);
    if (ahead > 100000000) { /* un salto grande: desde aquí */
        g_pace.real = now, g_pace.guest = guest;
    } else if (ahead < -PACE_DEBT_NS) { /* demasiado atrasado (o suspendido): solo se recuerda eso */
        g_pace.real = now - PACE_DEBT_NS, g_pace.guest = guest;
    } else if (ahead > 500000) {
#ifdef __SWITCH__
        svcSleepThread(ahead);
#else
        struct timespec ts = {0, (long)ahead};
        nanosleep(&ts, NULL);
#endif
        g_pace.slept += prof_now_ns() - now;
    }
}

void hw_tick(Kernel *k)
{
    if (!g_hw.nv) {
        return;
    }
    if (k->now_ns >= g_hw.next_vblank) {
        uint64_t missed = (k->now_ns - g_hw.next_vblank) / FRAME_NS;
        g_hw.next_vblank += (missed + 1) * FRAME_NS;
        g_hw.st.vblanks++;
        dac_vblank();
        pace_vblank(k->now_ns);
        nv_st(NV_PCRTC_INTR_0, nv_ld(NV_PCRTC_INTR_0) | 1);
        if (g_flip_min > 1) {
            pb_kick(k); /* puede que este sea el vblank que esperaba el cuadro */
        }
    }
    if (g_hw.alarm_on && k->now_ns >= g_hw.alarm_due) {
        nv_st(NV_PTIMER_INTR_0, nv_ld(NV_PTIMER_INTR_0) | 1);
        g_hw.alarm_due += 1ull << 32;
    }
    prof_push(PROF_HW);
    aci_tick(k);
    usb_tick(k->now_ns);
    net_tick(k);
    prof_pop();
    prof_push(PROF_APU);
    apu_tick(k);
    prof_pop();
}

bool hw_next_event(const Kernel *k, uint64_t *ns)
{
    if (!g_hw.nv) {
        return false;
    }
    /* solo los eventos futuros: los ya pasados (el APU en su hilo puede ir
     * atrasado) los atiende hw_tick, y no deben frenar el salto del tiempo */
    uint64_t now = k->now_ns, t = g_hw.next_vblank;
    if (g_hw.alarm_on && (nv_ld(NV_PTIMER_INTR_EN_0) & 1) && g_hw.alarm_due > now && g_hw.alarm_due < t) {
        t = g_hw.alarm_due;
    }
    uint64_t f;
    if (k->irq_obj[HW_IRQ_APU] && apu_next_frame(&f) && f > now && f < t) {
        t = f; /* el APU avisa al terminar sus cuadros */
    }
    if (k->irq_obj[HW_IRQ_USB0] && usb_next_frame(&f) && f > now && f < t) {
        t = f; /* los cuadros USB de 1 ms */
    }
    *ns = t;
    return true;
}

/* ================================================================ pantalla */

void hw_set_display(Kernel *k, uint32_t format, uint32_t pitch, uint32_t fb)
{
    (void)k;
    /* v0.20.48: el ancho, para saber qué superficie es la pantalla */
    gpu_display_mode(pitch / (format == 0x10 || format == 0x11 || format == 0x1C ? 2 : 4),
                     (g_hw.av_pitch && g_hw.av_pitch != pitch) || (g_hw.av_format && g_hw.av_format != format));
    g_hw.av_format = format;
    g_hw.av_pitch = pitch;
    g_hw.av_fb = fb;
    g_hw.st.av_modes++;
    if (fb) {
        nv_st(NV_PCRTC_START, fb);
    }
}

/* La imagen que el Xbox muestra (la de PCRTC_START con el modo de
 * AvSetDisplayMode), en RGBA. false si todavía no hay modo. */
bool hw_screen(const Kernel *k, XImage *out)
{
    unsigned bpp = g_hw.av_format == 0x10 || g_hw.av_format == 0x11 || g_hw.av_format == 0x1C ? 2 : 4;
    uint32_t pitch = g_hw.av_pitch;
    if (!g_hw.nv || !pitch || !k || !k->vm) {
        return false;
    }
    int w = (int)(pitch / bpp);
    int h = w >= 1920 ? 1080 : w >= 1280 ? 720 : 480;
    if (w > 1920) {
        w = 1920;
    }
    if (!out->px || out->w != w || out->h != h) {
        free(out->px);
        out->px = malloc((size_t)w * h * 4);
        if (!out->px) {
            out->w = out->h = 0;
            return false;
        }
        out->w = w;
        out->h = h;
    }
    uint32_t start = nv_ld(NV_PCRTC_START) & (VM_RAM_SIZE - 1);
    if (g_frameskip > 1 && g_last_drawn) {
        /* saltando cuadros, el búfer de PCRTC puede ser uno sin dibujar */
        start = g_last_drawn & (VM_RAM_SIZE - 1);
    }
    /* Si lo que apunta PCRTC está todo negro (todavía no se pintó o el
     * flip no llegó) y hay un cuadro terminado en otro lado, ese. */
    uint32_t alt = g_hw.last_target & (VM_RAM_SIZE - 1);
    if (alt && alt != start && start + pitch * (uint32_t)h <= VM_RAM_SIZE && alt + pitch * (uint32_t)h <= VM_RAM_SIZE) {
        bool black = true;
        for (int i = 0; i < 257 && black; i++) {
            uint32_t y = (uint32_t)(i * 37) % (uint32_t)h, x = (uint32_t)(i * 101) % (uint32_t)w;
            const uint8_t *q = k->vm->ram + start + y * pitch + x * bpp;
            black = !(q[0] | q[1] | (bpp == 4 ? q[2] : 0));
        }
        if (black) {
            start = alt;
        }
    }
    g_hw.shown = start;
    for (int y = 0; y < h; y++) {
        uint8_t *d = out->px + (size_t)y * w * 4;
        uint32_t row = start + (uint32_t)y * pitch;
        if (row + pitch > VM_RAM_SIZE) {
            memset(d, 0, (size_t)w * 4);
            continue;
        }
        const uint8_t *src = k->vm->ram + row;
        if (bpp == 4) { /* BGRA -> RGBA de a 32 bits */
            uint32_t *d32 = (uint32_t *)d;
            for (int x = 0; x < w; x++) {
                uint32_t v;
                memcpy(&v, src + x * 4, 4);
                d32[x] = ((v >> 16) & 0xFFu) | (v & 0xFF00u) | ((v & 0xFFu) << 16) | 0xFF000000u;
            }
            continue;
        }
        for (int x = 0; x < w; x++, d += 4) {
            if (bpp == 4) {
                d[0] = src[x * 4 + 2];
                d[1] = src[x * 4 + 1];
                d[2] = src[x * 4];
            } else {
                uint16_t p = (uint16_t)(src[x * 2] | src[x * 2 + 1] << 8);
                if (g_hw.av_format == 0x11) {
                    d[0] = (uint8_t)((p >> 11) * 255 / 31);
                    d[1] = (uint8_t)(((p >> 5) & 63) * 255 / 63);
                } else {
                    d[0] = (uint8_t)(((p >> 10) & 31) * 255 / 31);
                    d[1] = (uint8_t)(((p >> 5) & 31) * 255 / 31);
                }
                d[2] = (uint8_t)((p & 31) * 255 / 31);
            }
            d[3] = 255;
        }
    }
    return true;
}

uint32_t hw_scanout(void) { return g_hw.nv ? nv_ld(NV_PCRTC_START) : 0; }
uint32_t hw_shown(void) { return g_hw.shown; }
uint32_t hw_last_target(void) { return g_hw.last_target; }
