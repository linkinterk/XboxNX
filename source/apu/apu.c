/*
 * XboxNX — el APU del MCPX (0xFE800000, IRQ 5): el procesador de voces (VP),
 * los DSP56300 GP y EP, sus registros y su interrupción (etapa 3f).
 *
 * Adaptado de hakuX (native/dev/apu/apu.c, GPL-3.0-or-later), que viene del
 * APU de xemu (GPL-2.0-or-later; el DSP56300, de Hatari). La diferencia: en
 * hakuX los cuadros corren en un hilo a tiempo real; aquí corren en el hilo
 * del juego, un cuadro del GP cada 32 muestras (0,667 ms) del tiempo
 * virtual, y el GP y el EP corren cada cuadro hasta terminarlo. Así
 * DirectSound ve al DSP tomar sus órdenes al ritmo del juego, por lento que
 * vaya el intérprete. El sonido de cada cuadro del EP (256 muestras
 * estéreo) queda en monitor.frame_buf para la salida (apu_out_frame).
 */
#include "apu/apu_int.h"

#include "apu/apu.h"
#include "kernel.h"
#include "cpu.h"

MCPXAPUState *g_state;
uint8_t *g_apu_ram;
uint32_t g_apu_ram_size;
ApuConfig g_apu_config = {
    /* v0.18.70: false, la mezcla del VP directa a la salida (como xemu de
     * fábrica) y los DSP con 1000 ciclos por cuadro. Con true, el GP y el EP
     * corrían cada cuadro hasta el final: en la Switch cada cuadro tardaba
     * ~3 ms (hay 1500 por segundo), el hilo iba al 100%, saltaba 3 de cada
     * 4 cuadros (sonido quebrado) y DirectSound esperaba cada voz apagada. */
    .use_dsp = false,
    .hrtf = true,
    .volume_limit = 1.0f,
    .num_workers = 1, /* sin hilos: el VP en el hilo del juego */
};

static Kernel *g_k;
static bool g_irq;
static uint64_t g_next_frame_ns;
static ApuStats g_stats;
static ApuOutFn g_out;
static void *g_out_ctx;

/* Los cuadros corren en su propio hilo (otro núcleo de la Switch), como el
 * DSP real corre junto a la CPU: el intérprete solo publica hasta dónde
 * llegó el tiempo virtual (g_target_ns). g_mx protege el estado del APU
 * entre ese hilo y los registros que toca la CPU. */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_target_ns; /* con __atomic */
static bool g_thread_on;

/* v0.20.67: el chip, a su ritmo. En un Xbox el sonido no sabe si el juego se
 * atrasa: el chip toca 48000 muestras por segundo, pase lo que pase. Aquí sus
 * cuadros iban con la hora del juego, y con el juego al 70 % faltaba un 30 % del
 * sonido, que se rellenaba repitiendo pedacitos (24 por segundo en GTA San
 * Andreas: voz de robot). Ahora, si a la salida le va a faltar sonido, el chip
 * hace cuadros de más sin esperar al juego; y si después el juego se pone al día
 * de golpe, los que ya hizo no los repite. Lo pide la salida (sound.c). */
#define VIVO_NS 200000000u       /* el juego detenido más que esto: el chip también */
static ApuRitmoFn g_falta;       /* muestras que le faltan a la salida (negativo: le sobran) */
static int64_t g_extra;          /* cuadros que lleva de más; con __atomic */
static uint64_t g_visto;         /* la hora del juego la última vez que pasó por aquí; con __atomic */
static uint64_t g_visto_ant, g_visto_t; /* del hilo de los cuadros: cuándo cambió */
static bool g_mudo;              /* se va a soltar la RAM del juego: ni un cuadro más */

/* v0.22.15: la cola del procesador de voces. En el Xbox el juego deja sus
 * órdenes en una cola y sigue; aquí cada una tomaba g_mx, que el hilo de los
 * cuadros tiene mientras mezcla las voces: en un combate de Halo 2, hasta el
 * 10% del tiempo del juego era esperarlo.
 * v0.22.17: las órdenes ya no usan g_mx (el VP de hakuX protege cada voz con
 * su candado, fe_spin y walk_spin). El juego las aplica él mismo; solo si la
 * voz se está mezclando ahora quedan en g_q, y las aplica quien pase después.
 * g_qmx: un solo consumidor a la vez, en orden. */
#define Q_LEN 1024u
static CpuPio g_pio; /* v0.20.11: también la llena el código traducido (cpu.h) */
#define g_q g_pio.q
#define g_qh g_pio.h /* solo el hilo del juego */
static uint32_t g_qt; /* con g_qmx */
_Static_assert(Q_LEN == CPU_PIO_LEN, "la cola de cpu.h");
CpuPio *apu_pio(void) { return &g_pio; }
static pthread_mutex_t g_qmx = PTHREAD_MUTEX_INITIALIZER;
static bool q_some(void) { return __atomic_load_n(&g_qh, __ATOMIC_SEQ_CST) != __atomic_load_n(&g_qt, __ATOMIC_SEQ_CST); }
/* wait: también las que tienen que esperar a que su voz termine de mezclarse */
static void q_drain(bool wait)
{
    if (!q_some()) {
        return;
    }
    pthread_mutex_lock(&g_qmx);
    uint32_t t = g_qt;
    while (t != __atomic_load_n(&g_qh, __ATOMIC_ACQUIRE)) {
        if (g_state) {
            if (!wait && mcpx_apu_vp_busy(g_state, g_q[t % Q_LEN].off, g_q[t % Q_LEN].v)) {
                g_stats.queued++;
                break;
            }
            mcpx_apu_vp_write(g_state, g_q[t % Q_LEN].off, g_q[t % Q_LEN].v, 4);
        }
        __atomic_store_n(&g_qt, ++t, __ATOMIC_SEQ_CST);
    }
    pthread_mutex_unlock(&g_qmx);
}
/* v0.20.11: las órdenes que solo ponen valores (volumen, tono, filtros) se
 * hacen juntas: con la siguiente que no puede esperar, cuando el juego mira un
 * registro, al empezar o terminar un cuadro de sonido, o cada Q_BATCH. */
#define Q_BATCH 64u
static void pio_lim(void)
{
    uint32_t room = __atomic_load_n(&g_qt, __ATOMIC_ACQUIRE) + Q_LEN - g_qh;
    g_pio.lim = g_qh + (room < Q_BATCH ? room : Q_BATCH);
}
static void mx_lock(void)
{
    pthread_mutex_lock(&g_mx);
    q_drain(true);
}
static void mx_unlock(void)
{
    q_drain(true);
    pthread_mutex_unlock(&g_mx);
}

/* Las copias del juego a la memoria del GP (los efectos: SetEffectData). Cada
 * palabra esperaba a g_mx y a d->lock, que el DSP tiene mientras corre: en
 * Halo 2, hasta el 6% del tiempo. Quedan aquí y se aplican, en orden, antes
 * de que el DSP corra otra vez o de que alguien lea o escriba en el GP. */
#define GQ_LEN 8192u
static struct { uint32_t off, v; } g_gq[GQ_LEN];
static uint32_t g_gqh, g_gqt; /* g_gqh: solo el hilo del juego; g_gqt: con d->lock */
static void gq_drain_locked(MCPXAPUState *d)
{
    uint32_t t = g_gqt;
    while (t != __atomic_load_n(&g_gqh, __ATOMIC_ACQUIRE)) {
        mcpx_apu_gp_mem_write(d, g_gq[t % GQ_LEN].off, g_gq[t % GQ_LEN].v);
        __atomic_store_n(&g_gqt, ++t, __ATOMIC_RELEASE);
    }
}
static void gq_drain(MCPXAPUState *d)
{
    if (__atomic_load_n(&g_gqt, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_gqh, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&d->lock);
        gq_drain_locked(d);
        pthread_mutex_unlock(&d->lock);
    }
}

/* ---- lo que pide el código de hakuX ---- */

void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
    g_stats.logs++;
}

void nc_irq_set(int line, bool level)
{
    (void)line;
    bool old = __atomic_exchange_n(&g_irq, level, __ATOMIC_RELAXED);
    if (level && !old && g_k) {
        /* v0.18.70: que la CPU atienda la interrupción ya (antes esperaba al
         * final del turno, hasta 2 millones de instrucciones: DirectSound
         * daba vueltas todo ese tiempo esperando el aviso de una voz) */
        g_k->irq_kick = 1;
    }
}

uint64_t nc_ke_now_ns(void) { return g_k ? __atomic_load_n(&g_k->now_ns, __ATOMIC_RELAXED) : 0; }

void hle_host_mem_set_dirty(uint32_t pa, uint32_t len)
{
    (void)pa;
    (void)len;
}

/* La salida no hace esperar a nadie: el VP no espera a una voz que el juego
 * tiene bloqueada (no puede soltarla mientras corre el cuadro). */
int apu_out_queued(void) { return 0; }

void apu_cond_init(pthread_cond_t *c) { pthread_cond_init(c, NULL); }

bool apu_cond_timedwait_us(pthread_cond_t *c, pthread_mutex_t *m, int64_t us)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += us / 1000000;
    ts.tv_nsec += (long)(us % 1000000) * 1000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_nsec -= 1000000000L;
        ts.tv_sec++;
    }
    return pthread_cond_timedwait(c, m, &ts) == 0;
}

bool apu_cond_timedwait_ms(pthread_cond_t *c, pthread_mutex_t *m, int ms)
{
    return apu_cond_timedwait_us(c, m, (int64_t)ms * 1000);
}

#ifdef __SWITCH__
#include <switch.h>
/* XboxNX: un pthread de libnx nace con prioridad 0x3B (la más baja de la
 * app) y con preferencia por el núcleo 0, el del intérprete, donde casi nunca
 * le tocaba: el hilo del audio (núcleo 1) lo esperaba cada cuadro del GP
 * (1500 por segundo). Los ayudantes de las voces van al núcleo 2 con
 * prioridad 0x2B (por encima del hilo de la GPU, como el muestreo). */
typedef struct {
    void *(*fn)(void *);
    void *arg;
} ApuTramp;

static void *apu_tramp(void *p)
{
    ApuTramp t = *(ApuTramp *)p;
    free(p);
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 1u << 2);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B);
    return t.fn(t.arg);
}
#endif

void apu_thread_start(pthread_t *t, const char *name, void *(*fn)(void *), void *arg, bool joinable)
{
    (void)name;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 20);
#ifdef __SWITCH__
    ApuTramp *tr = malloc(sizeof(*tr));
    if (tr) {
        tr->fn = fn;
        tr->arg = arg;
        if (pthread_create(t, &attr, apu_tramp, tr) != 0) {
            free(tr);
        }
    } else {
        pthread_create(t, &attr, fn, arg);
    }
#else
    pthread_create(t, &attr, fn, arg);
#endif
    pthread_attr_destroy(&attr);
    if (!joinable) {
        pthread_detach(*t);
    }
}

/* ---- registros ---- */

/* v0.20.54: el aviso de la trampa (FETINTSTS) se pone una vez, donde el FE se
 * detiene (fe_method). Antes salía otra vez de FECTL cada que se miraba la
 * línea: con el juego recién confirmándolo (ISTS se confirma antes de soltar
 * el FE) o con el FE detenido por el juego. La segunda atención leía la misma
 * voz, ya soltada: Max Payne se paró en la intro leyendo de una voz NULL
 * (37EFE6), y cada trampa costaba dos interrupciones. */
static void update_irq(MCPXAPUState *d)
{
    pthread_mutex_lock(&d->irq_lock); /* v0.22.15: el aviso del juego (ISTS) ya no espera a g_mx */
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) & d->regs[NV_PAPU_IEN])) {
        __atomic_fetch_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS, __ATOMIC_SEQ_CST);
        nc_irq_set(MCPX_APU_IRQ, true);
    } else {
        __atomic_fetch_and(&d->regs[NV_PAPU_ISTS], ~(uint32_t)NV_PAPU_ISTS_GINTSTS, __ATOMIC_SEQ_CST);
        nc_irq_set(MCPX_APU_IRQ, false);
    }
    pthread_mutex_unlock(&d->irq_lock);
}

/* XGSCNT: el contador global de muestras a 48 kHz */
static uint32_t g_gscnt_ult;
static uint32_t gscnt_now(void)
{
    /* v0.20.67: con los cuadros de más, como las voces; y nunca hacia atrás */
    uint32_t v = (uint32_t)(nc_ke_now_ns() * 6 / 125000 + (uint64_t)__atomic_load_n(&g_extra, __ATOMIC_RELAXED) * 32u);
    uint32_t u = __atomic_load_n(&g_gscnt_ult, __ATOMIC_RELAXED);
    if (u - v - 1 < 4800u) {
        return u;
    }
    __atomic_store_n(&g_gscnt_ult, v, __ATOMIC_RELAXED);
    return v;
}

static uint64_t regs_read(void *opaque, uint32_t addr, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    if (addr == NV_PAPU_XGSCNT) {
        return gscnt_now() - d->regs[NV_PAPU_XGSCNT];
    }
    return addr < 0x20000 ? d->regs[addr] : 0;
}

static uint32_t g_fectl_seen; /* el FECTL que el juego leyó por última vez */

static void regs_write(void *opaque, uint32_t addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    switch (addr) {
    case NV_PAPU_ISTS: /* 1 borra */
        __atomic_fetch_and(&d->regs[NV_PAPU_ISTS], ~(uint32_t)val, __ATOMIC_SEQ_CST);
        d->ists_writes++;
        update_irq(d);
        break;
    case NV_PAPU_FECTL:
        if (mcpx_apu_vp_fectl_write(d, (uint32_t)val, g_fectl_seen)) {
            update_irq(d); /* un aviso que ya no vale */
        }
        break;
    case NV_PAPU_FEMEMDATA: /* la escritura "mágica": la notificación se escribe ya */
        apu_ram_st32(d->regs[NV_PAPU_FEMEMADDR], (uint32_t)val);
        d->regs[addr] = (uint32_t)val;
        break;
    case NV_PAPU_XGSCNT:
        d->regs[NV_PAPU_XGSCNT] = gscnt_now() - (uint32_t)val;
        break;
    case NV_PAPU_VPVADDR:
        d->regs[NV_PAPU_VPVADDR] = (uint32_t)val;
        mcpx_apu_vp_refresh_voice_cache(d, (uint32_t)val);
        break;
    case NV_PAPU_VPSSLADDR:
        d->regs[NV_PAPU_VPSSLADDR] = (uint32_t)val;
        mcpx_apu_vp_refresh_ssl_cache(d, (uint32_t)val);
        break;
    default:
        if (addr < 0x20000) {
            d->regs[addr] = (uint32_t)val;
        }
        break;
    }
}

typedef uint64_t (*ApuRead)(void *opaque, uint32_t addr, unsigned int size);
typedef void (*ApuWrite)(void *opaque, uint32_t addr, uint64_t val, unsigned int size);

/* la ventana: registros bajo 0x20000, métodos del VP en 0x20000, el GP en
 * 0x30000 y el EP en 0x50000 */
static void route(uint32_t *off, ApuRead *rd, ApuWrite *wr)
{
    if (*off - 0x20000 < 0x10000) {
        *off -= 0x20000;
        *rd = mcpx_apu_vp_read;
        *wr = mcpx_apu_vp_write;
    } else if (*off - 0x30000 < 0x10000) {
        *off -= 0x30000;
        *rd = mcpx_apu_gp_read;
        *wr = mcpx_apu_gp_write;
    } else if (*off - 0x50000 < 0x10000) {
        *off -= 0x50000;
        *rd = mcpx_apu_ep_read;
        *wr = mcpx_apu_ep_write;
    } else {
        *rd = regs_read;
        *wr = regs_write;
    }
}

/* Etapa 5: los registros y el VP se leen sin candado (una lectura de 32 bits
 * que el hilo de los cuadros puede estar cambiando: la de antes o la de
 * después). El juego (DirectSound) los lee sin parar y con candado esperaba
 * a que terminara el cuadro de audio en el otro núcleo. */
static volatile bool g_dsp_busy; /* el hilo de los cuadros corre el DSP sin g_mx */
static pthread_cond_t g_cv_dsp = PTHREAD_COND_INITIALIZER;
static volatile bool g_en_cuadro; /* v0.20.48: haciendo un cuadro (ya descontado de g_next_frame_ns) */
static volatile bool g_sleeping; /* el hilo de los cuadros espera (hay que avisarle) */
static volatile bool g_quit; /* al salir de la app: el hilo de los cuadros termina */

/* v0.22.17: DirectSound cambia un bit de este registro miles de veces por
 * segundo y aquí no hace nada (solo se guarda): sin candado */
#define REG_PLAIN 0x1510u

uint32_t apu_read(Kernel *k, uint32_t off, int size)
{
    {
        MCPXAPUState *d0 = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
        uint32_t o = off & ~3u;
        ApuRead rd0;
        ApuWrite wr0;
        route(&o, &rd0, &wr0);
        if (d0 && (rd0 == regs_read || rd0 == mcpx_apu_vp_read)) {
            g_k = k;
            if (rd0 == regs_read && o != NV_PAPU_ISTS && o != NV_PAPU_XGSCNT && o != REG_PLAIN) {
                q_drain(false); /* lo que una orden en la cola cambia, si ya se puede */
            }
            uint32_t v = (uint32_t)rd0(d0, o, 4);
            if (o == NV_PAPU_FECTL) {
                g_fectl_seen = v;
            }
            uint32_t sub = off & 3;
            return size == 4 ? v : (v >> (8 * sub)) & (size == 1 ? 0xFFu : 0xFFFFu);
        }
    }
    mx_lock();
    MCPXAPUState *d = g_state;
    if (!d) {
        mx_unlock();
        return 0;
    }
    g_k = k;
    ApuRead rd;
    ApuWrite wr;
    uint32_t sub = off & 3;
    off &= ~3u;
    route(&off, &rd, &wr);
    gq_drain(d);
    uint32_t v = (uint32_t)rd(d, off, 4);
    mx_unlock();
    return size == 4 ? v : (v >> (8 * sub)) & (size == 1 ? 0xFFu : 0xFFFFu);
}

void apu_write(Kernel *k, uint32_t off, int size, uint32_t v)
{
    if (g_thread_on && size == 4) {
        uint32_t m = off - 0x20000;
        MCPXAPUState *d0 = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
        if (d0 && (off == NV_PAPU_ISTS || off == REG_PLAIN || off == NV_PAPU_IEN || off == NV_PAPU_FEMEMADDR ||
                   off == NV_PAPU_FEMEMDATA || off == NV_PAPU_FECTL)) {
            g_k = k;
            if (off == NV_PAPU_FEMEMDATA) {
                q_drain(true); /* DirectSound espera con esto a que sus órdenes estén hechas */
            }
            regs_write(d0, off, v, 4);
            g_stats.writes++;
            return;
        }
        if (d0 && !(off & 3) && off - 0x30000 < 0x10000 && mcpx_apu_gp_is_mem(off - 0x30000)) {
            g_k = k;
            if (g_gqh - __atomic_load_n(&g_gqt, __ATOMIC_ACQUIRE) >= GQ_LEN) {
                gq_drain(d0); /* llena (el DSP parado): aquí mismo */
            }
            g_gq[g_gqh % GQ_LEN].off = off - 0x30000;
            g_gq[g_gqh % GQ_LEN].v = v;
            __atomic_store_n(&g_gqh, g_gqh + 1, __ATOMIC_RELEASE);
            g_stats.writes++;
            return;
        }
        /* encender y apagar una voz sí se esperan: el juego mira enseguida en
         * la memoria de la voz si está activa */
        if (d0 && m < 0x10000 && !(off & 3)) {
            g_k = k;
            if (g_qh - __atomic_load_n(&g_qt, __ATOMIC_ACQUIRE) >= Q_LEN) {
                q_drain(true);
            }
            g_q[g_qh % Q_LEN].off = m;
            g_q[g_qh % Q_LEN].v = v;
            __atomic_store_n(&g_qh, g_qh + 1, __ATOMIC_SEQ_CST);
            g_stats.writes++;
            _Static_assert(NV1BA0_PIO_VOICE_ON == 0x124 && NV1BA0_PIO_VOICE_OFF == 0x128 && NV1BA0_PIO_VOICE_RELEASE == 0x12C &&
                           NV1BA0_PIO_VOICE_PAUSE == 0x140 && NV1BA0_PIO_VOICE_LOCK == 0x2FC, "cpu_pio_now");
            q_drain(m == NV1BA0_PIO_VOICE_ON || m == NV1BA0_PIO_VOICE_OFF || m == NV1BA0_PIO_VOICE_RELEASE ||
                    m == NV1BA0_PIO_VOICE_PAUSE);
            pio_lim();
            return;
        }
    }
    mx_lock();
    MCPXAPUState *d = g_state;
    if (!d) {
        mx_unlock();
        return;
    }
    g_k = k;
    gq_drain(d);
    ApuRead rd;
    ApuWrite wr;
    if (size != 4) { /* lo que se escribe se combina con la palabra entera */
        uint32_t sub = off & 3, mask = (size == 1 ? 0xFFu : 0xFFFFu) << (8 * sub);
        uint32_t word = off & ~3u, o = word;
        route(&o, &rd, &wr);
        uint32_t cur = (uint32_t)rd(d, o, 4);
        v = (cur & ~mask) | ((v << (8 * sub)) & mask);
        off = word;
    }
    route(&off, &rd, &wr);
    wr(d, off, v, 4);
    g_stats.writes++;
    /* v0.22.12: sin despertar al hilo de los cuadros. Solo le importa la hora
     * (apu_tick ya le avisa); con cada escritura de DirectSound despertaba,
     * no tenía nada que hacer y se volvía a dormir, con el candado de paso. */
    mx_unlock();
}

/* ---- cuadros ---- */

/* Los cuadros se detienen por SECTL (XCNTMODE apagado) o FECTL (detenido),
 * no por una trampa del FE (hakuX frames_stopped). */
static bool frames_stopped(MCPXAPUState *d)
{
    uint32_t mode = d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE;
    return GET_MASK(d->regs[NV_PAPU_SECTL], NV_PAPU_SECTL_XCNTMODE) == NV_PAPU_SECTL_XCNTMODE_OFF ||
           (mode != NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING && mode != NV_PAPU_FECTL_FEMETHMODE_TRAPPED);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void se_frame_(MCPXAPUState *d);
static void se_frame(MCPXAPUState *d)
{
    uint64_t t0 = mono_ns();
    se_frame_(d);
    g_stats.ns_busy += mono_ns() - t0;
}

static void se_frame_(MCPXAPUState *d)
{
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    memset(mixbins, 0, sizeof(mixbins));
    uint64_t tv = mono_ns();
    mcpx_apu_vp_frame(d, mixbins);
    g_stats.ns_vp += mono_ns() - tv;
    if (g_thread_on) {
        /* el DSP (lo más pesado del cuadro) sin g_mx: el juego puede tocar
         * los registros mientras; sus ventanas del GP/EP toman d->lock */
        g_dsp_busy = true;
        mx_unlock();
        pthread_mutex_lock(&d->lock);
        gq_drain_locked(d);
        mcpx_apu_dsp_frame(d, mixbins);
        pthread_mutex_unlock(&d->lock);
        mx_lock();
        g_dsp_busy = false;
        g_en_cuadro = false;
        pthread_cond_broadcast(&g_cv_dsp);
    } else {
        mcpx_apu_dsp_frame(d, mixbins);
    }
    if ((d->ep_frame_div + 1) % 8 == 0) {
        if (g_out) {
            g_out(g_out_ctx, &d->monitor.frame_buf[0][0], 256);
        }
        memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));
        g_stats.ep_frames++;
    }
    d->ep_frame_div++;
    g_stats.frames++;
}

#define GP_FRAME_NS 666667ull /* 32 muestras a 48 kHz */
#define OFF_WAIT_FRAMES 64

#define TRAMPA_CUADROS 300 /* v0.20.54: 0.2 s */
static unsigned g_trampa_cuadros; /* la trampa, confirmada y sin soltar */
static unsigned g_off_frames; /* cuadros parados con VOICE_OFF esperando */

/* Un cuadro (con g_mx tomado); false: el FE está detenido y no se hizo. */
static bool un_cuadro(MCPXAPUState *d)
{
    if (d->set_irq) {
        d->set_irq = false;
        update_irq(d);
    }
    /* walk_spin: hasta que el recorrido de las listas termine (lo suelta
     * mcpx_apu_vp_frame), el juego que detiene el FE lo espera */
    apu_spin_lock(&d->vp.walk_spin);
    if (frames_stopped(d)) {
        apu_spin_unlock(&d->vp.walk_spin);
        g_en_cuadro = false;
        return false;
    }
    se_frame(d);
    return true;
}

/* v0.20.67: la salida se va a quedar sin sonido y al juego no le toca todavía:
 * un cuadro de más. false: no hizo falta (o el juego está detenido). */
static bool adelanta(MCPXAPUState *d)
{
    ApuRitmoFn falta = __atomic_load_n(&g_falta, __ATOMIC_ACQUIRE);
    uint64_t v = __atomic_load_n(&g_visto, __ATOMIC_RELAXED), t;
    if (!falta || !v || g_mudo) {
        return false;
    }
    t = mono_ns();
    if (v != g_visto_ant) {
        g_visto_ant = v;
        g_visto_t = t;
    }
    if (t - g_visto_t > VIVO_NS || falta() <= 0) {
        return false;
    }
    g_en_cuadro = true;
    if (!un_cuadro(d)) {
        return false;
    }
    g_en_cuadro = false;
    __atomic_fetch_add(&g_extra, 1, __ATOMIC_RELAXED);
    g_stats.de_mas++;
    return true;
}

/* El juego se pone al día y el cuadro que toca ya se hizo antes: se deja pasar,
 * si a la salida le sobra y nadie espera al chip. */
static bool ya_hecho(MCPXAPUState *d)
{
    ApuRitmoFn falta = __atomic_load_n(&g_falta, __ATOMIC_ACQUIRE);
    if (!falta || g_extra <= 0 || d->set_irq || __atomic_load_n(&d->gp_boost_frames, __ATOMIC_RELAXED) ||
        mcpx_apu_vp_off_pending() || frames_stopped(d) || falta() >= 0) {
        return false;
    }
    __atomic_fetch_sub(&g_extra, 1, __ATOMIC_RELAXED);
    g_stats.ya_hechos++;
    return true;
}

/* Los cuadros pendientes hasta now (con g_mx tomado). */
static void run_frames(MCPXAPUState *d, uint64_t now)
{
    /* más de 100 ms atrasado (un salto del reloj): no se recupera todo */
    if (now > g_next_frame_ns) {
        g_stats.lag_ns = now - g_next_frame_ns;
    }
    if (now > g_next_frame_ns && now - g_next_frame_ns > 100000000ull) {
        g_stats.skipped += (now - 100000000ull - g_next_frame_ns) / GP_FRAME_NS;
        __atomic_store_n(&g_next_frame_ns, now - 100000000ull, __ATOMIC_RELAXED);
    }
    while (g_next_frame_ns <= now && !g_quit && !g_mudo) {
        if (ya_hecho(d)) {
            __atomic_store_n(&g_next_frame_ns, g_next_frame_ns + GP_FRAME_NS, __ATOMIC_RELAXED);
            continue;
        }
        g_en_cuadro = g_thread_on;
        __atomic_store_n(&g_next_frame_ns, g_next_frame_ns + GP_FRAME_NS, __ATOMIC_RELAXED);
        uint32_t fectl = d->regs[NV_PAPU_FECTL];
        if (GET_MASK(d->regs[NV_PAPU_SECTL], NV_PAPU_SECTL_XCNTMODE) == NV_PAPU_SECTL_XCNTMODE_OFF ||
            (fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) || (fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED)) {
            d->set_irq = true;
        }
        /* una trampa confirmada que nadie soltó (el FE sigue en ella): se avisa
         * otra vez, o el sonido se quedaría detenido para siempre */
        if ((fectl & NV_PAPU_FECTL_FEMETHMODE) != NV_PAPU_FECTL_FEMETHMODE_TRAPPED ||
            (d->regs[NV_PAPU_ISTS] & NV_PAPU_ISTS_FETINTSTS)) {
            g_trampa_cuadros = 0;
        } else if (++g_trampa_cuadros >= TRAMPA_CUADROS) {
            g_trampa_cuadros = 0;
            mcpx_apu_vp_trampa_otra(d);
        }
        if (!un_cuadro(d)) {
            /* VOICE_OFF esperando cuadros que no vienen: avisados a los 64 */
            if (!mcpx_apu_vp_off_pending()) {
                g_off_frames = 0;
            } else if (++g_off_frames >= OFF_WAIT_FRAMES) {
                mcpx_apu_vp_off_notify_all(d);
                g_off_frames = 0;
            }
            continue;
        }
        g_off_frames = 0;
        if (g_thread_on && g_next_frame_ns <= __atomic_load_n(&g_target_ns, __ATOMIC_RELAXED)) {
            /* entre cuadro y cuadro, la CPU puede tocar los registros */
            mx_unlock();
            mx_lock();
            if (g_state != d) {
                return;
            }
        }
    }
}

static void *frame_thread(void *arg)
{
    (void)arg;
    mx_lock();
    for (;;) {
        if (g_quit) {
            break;
        }
        MCPXAPUState *d = g_state;
        uint64_t target = __atomic_load_n(&g_target_ns, __ATOMIC_RELAXED);
        if (!d || g_mudo || target < g_next_frame_ns) {
            if (d && adelanta(d)) {
                mx_unlock(); /* entre cuadro y cuadro, la CPU */
                mx_lock();
                continue;
            }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 2000000; /* a lo más 2 ms dormido (un aviso perdido) */
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_nsec -= 1000000000L;
                ts.tv_sec++;
            }
            g_sleeping = true;
            q_drain(true);
            pthread_cond_timedwait(&g_cv, &g_mx, &ts);
            g_sleeping = false;
            continue;
        }
        run_frames(d, target);
    }
    mx_unlock();
    return NULL;
}

#ifdef __SWITCH__
#include <switch.h>
static Thread g_thr;
static void frame_thread_nx(void *arg) { frame_thread(arg); }
#endif

static void start_thread(void)
{
    if (g_thread_on) {
        return;
    }
#ifdef __SWITCH__
    /* el núcleo 1 (el 0 es el del intérprete) */
    if (R_SUCCEEDED(threadCreate(&g_thr, frame_thread_nx, NULL, NULL, 0x20000, 0x2C, 1)) &&
        (svcSetThreadCoreMask(g_thr.handle, 1, 6), true) && /* v0.22.16: 1 o 2 */
        R_SUCCEEDED(threadStart(&g_thr))) {
        g_thread_on = true;
    }
#else
    pthread_t t;
    if (pthread_create(&t, NULL, frame_thread, NULL) == 0) {
        pthread_detach(t);
        g_thread_on = true;
    }
#endif
}

void apu_tick(Kernel *k)
{
    g_k = k;
    __atomic_store_n(&g_visto, k->now_ns, __ATOMIC_RELAXED);
    q_drain(false);
    if (!g_state || k->now_ns < __atomic_load_n(&g_next_frame_ns, __ATOMIC_RELAXED)) {
        return;
    }
    if (g_thread_on) {
        __atomic_store_n(&g_target_ns, k->now_ns, __ATOMIC_RELAXED);
        if (g_sleeping) {
            pthread_cond_signal(&g_cv);
        }
        return;
    }
    mx_lock();
    if (g_state) {
        run_frames(g_state, k->now_ns);
    }
    mx_unlock();
}

/* Las pruebas: los cuadros en el hilo de quien llama (deterministas). */
void apu_set_threaded(bool on)
{
    if (on) {
        start_thread();
    } else {
        g_thread_on = false;
        g_pio.lim = g_qh;
    }
}

/* Al salir de la app, antes de liberar la RAM del Xbox: el hilo de los
 * cuadros termina (si no, seguía leyendo las voces de una RAM ya liberada). */
void apu_exit(void)
{
    if (!g_thread_on) {
        return;
    }
    mx_lock();
    g_quit = true;
    mx_unlock();
    pthread_cond_broadcast(&g_cv);
#ifdef __SWITCH__
    threadWaitForExit(&g_thr);
    threadClose(&g_thr);
#endif
    g_thread_on = false;
    g_pio.lim = g_qh;
}

bool apu_next_frame(uint64_t *ns)
{
    if (!g_state) {
        return false;
    }
    *ns = __atomic_load_n(&g_next_frame_ns, __ATOMIC_RELAXED);
    return true;
}

void apu_diag(char *o, unsigned n)
{
    MCPXAPUState *d = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (!d) {
        snprintf(o, n, "sin chip de sonido");
        return;
    }
    int l = snprintf(o, n, "ISTS %X IEN %X FECTL %X FEDEC %X(%X) FETFORCE1 %X SECTL %X voces en %X · línea %d · cuadro %.1f ms, juego %.1f ms · en cola %u\n",
                     d->regs[NV_PAPU_ISTS], d->regs[NV_PAPU_IEN], d->regs[NV_PAPU_FECTL], d->regs[NV_PAPU_FEDECMETH],
                     d->regs[NV_PAPU_FEDECPARAM], d->regs[NV_PAPU_FETFORCE1], d->regs[NV_PAPU_SECTL], d->regs[NV_PAPU_VPVADDR],
                     g_irq, g_next_frame_ns / 1e6, nc_ke_now_ns() / 1e6, g_qh - g_qt);
    if (l > 0 && (unsigned)l < n) {
        mcpx_apu_vp_diag(d, o + l, n - (unsigned)l);
    }
}
unsigned apu_sueltas(const char **foto) { return mcpx_apu_vp_sueltas(foto); }

bool apu_irq(void) { return __atomic_load_n(&g_irq, __ATOMIC_RELAXED); }

/* v0.18.70: el hilo de los cuadros todavía tiene cuadros por hacer (un bucle
 * del juego que espera al APU no debe adelantar más el tiempo). */
bool apu_busy(void)
{
    return g_thread_on && g_state &&
           __atomic_load_n(&g_target_ns, __ATOMIC_RELAXED) >= __atomic_load_n(&g_next_frame_ns, __ATOMIC_RELAXED);
}

/* v0.20.48: el juego le dejó una orden al DSP de los efectos (el GP) y da vueltas
 * hasta que la lea: DirectSound hace eso en CommitEffectData. En un Xbox el DSP
 * termina su programa en cada cuadro (0,67 ms), pero aquí solo se le dan 1000
 * instrucciones, porque lo que calcula no se oye (se mezclan las voces
 * directas): con los efectos de Black tardaba unos 20 cuadros en leerla, y el
 * juego perdía ahí 26 ms de cada uno de los suyos. Si lo que mira (pa) está en
 * la memoria del GP, sus próximos cuadros van enteros. */
bool apu_gp_espera(uint32_t pa)
{
    MCPXAPUState *d = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    const uint32_t anda = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    if (!d || (d->gp.regs[NV_PAPU_GPRST] & anda) != anda) {
        return false;
    }
    uint32_t t = d->regs[NV_PAPU_GPSADDR], n = d->regs[NV_PAPU_GPSMAXSGE];
    for (uint32_t i = 0; i <= n && i < 64 && t + i * 8 + 4 <= d->ram_size && t + i * 8 >= t; i++) {
        uint32_t pag;
        memcpy(&pag, d->ram_ptr + t + i * 8, 4);
        if (((pag ^ pa) & ~0xFFFu) == 0) {
            __atomic_store_n(&d->gp_boost_frames, 3, __ATOMIC_RELEASE);
            return true;
        }
    }
    return false;
}

/* Espera de verdad, a lo sumo max, a que el hilo de los cuadros se ponga al
 * día; devuelve cuánto (0: no tenía nada que hacer). */
uint64_t apu_espera(uint64_t max)
{
    if (!g_thread_on || !(apu_busy() || g_en_cuadro)) {
        return 0;
    }
    uint64_t t0 = mono_ns(), t = 0;
    pthread_mutex_lock(&g_mx);
    while ((apu_busy() || g_en_cuadro) && !g_quit && t < max) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec + (max - t);
        ts.tv_sec += (time_t)(ns / 1000000000u);
        ts.tv_nsec = (long)(ns % 1000000000u);
        pthread_cond_timedwait(&g_cv_dsp, &g_mx, &ts);
        t = mono_ns() - t0;
    }
    pthread_mutex_unlock(&g_mx);
    return t;
}

void apu_set_dsp(bool on) { g_apu_config.use_dsp = on; }

const ApuStats *apu_stats(void)
{
    g_stats.gp_running = g_state && (g_state->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPDSPRST);
    g_stats.ep_running = g_state && (g_state->ep.regs[NV_PAPU_EPRST] & NV_PAPU_GPRST_GPDSPRST);
    return &g_stats;
}

void apu_picos(ApuPicos *p)
{
    extern uint32_t g_vp_lim_cuadros, g_vp_lim_pico, g_vp_held_skips, g_vp_held_waits;
    static uint32_t c, h, e;
    const uint32_t c1 = __atomic_load_n(&g_vp_lim_cuadros, __ATOMIC_RELAXED), h1 = __atomic_load_n(&g_vp_held_skips, __ATOMIC_RELAXED),
                   e1 = __atomic_load_n(&g_vp_held_waits, __ATOMIC_RELAXED);
    p->bajados = c1 - c, p->huecos = h1 - h, p->esperas = e1 - e;
    p->pico = __atomic_exchange_n(&g_vp_lim_pico, 0, __ATOMIC_RELAXED);
    c = c1, h = h1, e = e1;
}

void apu_set_ritmo(ApuRitmoFn fn) { __atomic_store_n(&g_falta, fn, __ATOMIC_RELEASE); }

/* v0.20.67: antes de soltar la RAM del juego (se abre otro): el hilo de los
 * cuadros termina el que tenga y no hace más hasta el próximo apu_init. */
void apu_calla(void)
{
    mx_lock();
    g_mudo = true;
    while (g_dsp_busy) {
        pthread_cond_wait(&g_cv_dsp, &g_mx);
    }
    mx_unlock();
}

void apu_set_output(ApuOutFn fn, void *ctx)
{
    g_out = fn;
    g_out_ctx = ctx;
}

static bool apu_init_locked(Kernel *k);

bool apu_init(Kernel *k)
{
    mx_lock();
    bool ok = apu_init_locked(k);
    __atomic_store_n(&g_target_ns, 0, __ATOMIC_RELAXED);
    mx_unlock();
    return ok;
}

static bool apu_init_locked(Kernel *k)
{
    g_qt = g_pio.lim = g_qh; /* las de antes no valen */
    __atomic_store_n(&g_gqt, g_gqh, __ATOMIC_RELEASE);
    g_fectl_seen = 0;
    while (g_dsp_busy) { /* que el hilo de los cuadros suelte el DSP */
        pthread_cond_wait(&g_cv_dsp, &g_mx);
    }
    if (g_state) { /* una ejecución nueva: todo desde cero */
        MCPXAPUState *old = g_state;
        g_state = NULL;
        mcpx_apu_vp_finalize(old);
        dsp_destroy(old->gp.dsp);
        dsp_destroy(old->ep.dsp);
        pthread_mutex_destroy(&old->lock);
        pthread_mutex_destroy(&old->irq_lock);
        pthread_cond_destroy(&old->cond);
        free(old);
    }
    MCPXAPUState *d = calloc(1, sizeof(*d));
    if (!d) {
        return false;
    }
    g_k = k;
    g_apu_ram = k->vm->ram;
    g_apu_ram_size = VM_RAM_SIZE;
    d->ram_ptr = g_apu_ram;
    d->ram_size = g_apu_ram_size;
    pthread_mutex_init(&d->lock, NULL);
    pthread_mutex_init(&d->irq_lock, NULL);
    apu_cond_init(&d->cond);
    mcpx_apu_dsp_init(d);
    d->gp.realtime = g_apu_config.use_dsp;
    d->ep.realtime = g_apu_config.use_dsp;
    d->monitor.point = g_apu_config.use_dsp ? MCPX_APU_DEBUG_MON_GP_OR_EP : MCPX_APU_DEBUG_MON_VP;
    d->monitor.device_buffer_bytes = 1;
    mcpx_apu_vp_init(d);
    memset(d->regs, 0, sizeof(d->regs));
    mcpx_apu_vp_reset(d);
    g_state = d;
    g_mudo = false;
    __atomic_store_n(&g_extra, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_visto, 0, __ATOMIC_RELAXED);
    g_gscnt_ult = 0;
    g_irq = false;
    g_next_frame_ns = GP_FRAME_NS;
    g_off_frames = 0;
    memset(&g_stats, 0, sizeof(g_stats));
    return true;
}
