/*
 * XboxNX — etapa 3h: el sonido del Xbox por la Switch.
 *
 * El APU (apu/apu.c) entrega, en su hilo, cuadros de 256 muestras estéreo
 * de 16 bits a 48 kHz (lo que sale del EP). Van a un anillo; un hilo propio
 * los pasa a audout en búferes de SND_FRAMES muestras. Si el juego va más
 * lento que un Xbox (todavía casi siempre), no alcanza para llenar los
 * búferes. Antes lo que faltaba iba en silencio (se oía cortado: 200 ms sí,
 * 300 ms no). v0.18.76: se estiraba con pedazos de 10 ms, todo el tiempo, y
 * las voces sonaban robóticas. v0.20.29: sale tal cual, y solo cuando falta se
 * repite un ciclo de la onda donde mejor empalma (estira.c). Si el juego se
 * para del todo, se apaga despacio en vez de cortar. v0.20.67: y ya casi nunca
 * falta: el chip hace lo que la salida necesita aunque el juego vaya lento.
 */
#include "sound.h"
#include "estira.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "apu/apu.h"

#define RING (48000u * 2u)      /* 2 s de estéreo (muestras por canal) */
static int16_t g_ring[RING][2];
static _Atomic uint32_t g_w, g_r; /* escritura / lectura (sin módulo) */
static _Atomic uint64_t g_in, g_drop, g_out, g_silence, g_rep, g_sal;
static _Atomic uint32_t g_emp, g_forz;
static atomic_bool g_on = true;

/* desde el hilo del APU */
static void apu_out(void *ctx, const int16_t *st, unsigned n)
{
    (void)ctx;
    if (!atomic_load(&g_on)) {
        return;
    }
    uint32_t w = atomic_load_explicit(&g_w, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&g_r, memory_order_acquire);
    if (w - r + n > RING) { /* lleno: se pierde lo nuevo */
        atomic_fetch_add(&g_drop, n);
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        g_ring[(w + i) % RING][0] = st[2 * i];
        g_ring[(w + i) % RING][1] = st[2 * i + 1];
    }
    atomic_store_explicit(&g_w, w + n, memory_order_release);
    atomic_fetch_add(&g_in, n);
}

/* hasta n muestras del anillo en out (estéreo); devuelve cuántas */
static unsigned ring_take(int16_t *out, unsigned n)
{
    uint32_t r = atomic_load_explicit(&g_r, memory_order_relaxed);
    uint32_t w = atomic_load_explicit(&g_w, memory_order_acquire);
    unsigned have = w - r < n ? w - r : n;
    for (unsigned i = 0; i < have; i++) {
        out[2 * i] = g_ring[(r + i) % RING][0];
        out[2 * i + 1] = g_ring[(r + i) % RING][1];
    }
    atomic_store_explicit(&g_r, r + have, memory_order_release);
    return have;
}

static _Atomic int64_t g_alarga; /* v0.20.50 */
/* v0.20.67: lo que queda por tocar, para que el chip sepa si tiene que hacer más
 * aunque el juego vaya atrasado (apu_set_ritmo). */
static _Atomic uint32_t g_tocado;     /* de lo que entró al anillo, cuánto ya salió */
static _Atomic int g_meta = 960;      /* lo que quiere tener guardado el estirado */
static atomic_bool g_propio = true;
#define MARGEN 768  /* sobre eso, lo que se lleva la consola de una vez (512) y lo que da el chip (256) */
#define HOLGURA 1200 /* lo que el juego puede adelantarse en un cuadro suyo sin que sobre */

static int falta(void)
{
    if (!atomic_load(&g_on) || !atomic_load(&g_propio)) {
        return 0;
    }
    int hay = (int)(atomic_load_explicit(&g_w, memory_order_relaxed) - atomic_load_explicit(&g_tocado, memory_order_acquire));
    int f = atomic_load(&g_meta) + MARGEN - hay;
    return f > 0 || f < -HOLGURA ? f : 0;
}

void sound_set_propio(bool on) { atomic_store(&g_propio, on); }
bool sound_propio(void) { return atomic_load(&g_propio); }
/* ---- v0.20.29: si el juego va lento, repetir un ciclo de vez en cuando (estira.c) ---- */
static Estira s_est;

/* n muestras estéreo (múltiplo de EST_TRAMO) para la salida */
static void sound_render(int16_t *out, unsigned n)
{
    static bool listo;
    if (!listo) {
        estira_nuevo(&s_est);
        listo = true;
    }
    for (unsigned k = 0; k + EST_TRAMO <= n; k += EST_TRAMO) {
        unsigned cabe = estira_cabe(&s_est);
        estira_puso(&s_est, cabe ? ring_take(estira_donde(&s_est), cabe) : 0);
        estira_saca(&s_est, out + 2 * k);
        atomic_fetch_add(s_est.espera ? &g_silence : &g_out, EST_TRAMO);
    }
    atomic_store(&g_meta, (int)s_est.meta);
    atomic_store_explicit(&g_tocado, atomic_load(&g_r) - estira_queda(&s_est), memory_order_release);
    atomic_store(&g_rep, s_est.repetidas), atomic_store(&g_sal, s_est.saltadas);
    atomic_store(&g_alarga, (int64_t)s_est.alarga);
    atomic_store(&g_emp, (uint32_t)s_est.empalmes), atomic_store(&g_forz, (uint32_t)s_est.forzados);
}

void sound_stats(SoundStats *s)
{
    s->salio = atomic_load(&g_out), s->callado = atomic_load(&g_silence), s->perdido = atomic_load(&g_drop);
    s->repetido = atomic_load(&g_rep), s->saltado = atomic_load(&g_sal);
    s->alargado = atomic_load(&g_alarga);
    s->empalmes = atomic_load(&g_emp), s->forzados = atomic_load(&g_forz);
}

#ifdef __SWITCH__
#include <malloc.h>
#include <switch.h>

#define SND_FRAMES 512u /* ~11 ms por búfer (v0.20.29: antes 21, y cuatro) */
#define SND_BUFS 6
#define SND_BYTES ((SND_FRAMES * 4u + 0xFFFu) & ~0xFFFu)

static AudioOutBuffer g_buf[SND_BUFS];
static void *g_mem[SND_BUFS];
static Thread g_thr;
static atomic_bool g_run;
static bool g_ready;
static char g_info[128] = "Sonido: sin iniciar";

static void fill(AudioOutBuffer *b)
{
    int16_t *p = b->buffer;
    if (atomic_load(&g_on)) {
        sound_render(p, SND_FRAMES);
    } else {
        memset(p, 0, SND_FRAMES * 4u);
        atomic_fetch_add(&g_silence, SND_FRAMES);
    }
    b->data_size = SND_FRAMES * 4u;
    b->data_offset = 0;
    armDCacheFlush(p, SND_BYTES);
}

static void snd_thread(void *arg)
{
    (void)arg;
    while (atomic_load(&g_run)) {
        AudioOutBuffer *rel = NULL;
        u32 n = 0;
        if (R_FAILED(audoutWaitPlayFinish(&rel, &n, 100000000ULL)) || !rel) {
            continue;
        }
        for (AudioOutBuffer *b = rel; b && n; n--) {
            AudioOutBuffer *next = b->next;
            fill(b);
            audoutAppendAudioOutBuffer(b);
            b = next;
        }
    }
}

bool sound_init(void)
{
    apu_set_output(apu_out, NULL);
    apu_set_ritmo(falta);
    if (R_FAILED(audoutInitialize())) {
        apu_set_ritmo(NULL);
        snprintf(g_info, sizeof(g_info), "Sonido: audout no disponible");
        return false;
    }
    if (R_FAILED(audoutStartAudioOut())) {
        audoutExit();
        apu_set_ritmo(NULL);
        snprintf(g_info, sizeof(g_info), "Sonido: no se pudo empezar");
        return false;
    }
    for (int i = 0; i < SND_BUFS; i++) {
        g_mem[i] = memalign(0x1000, SND_BYTES);
        if (!g_mem[i]) {
            snprintf(g_info, sizeof(g_info), "Sonido: sin memoria");
            return false;
        }
        memset(&g_buf[i], 0, sizeof(g_buf[i]));
        g_buf[i].buffer = g_mem[i];
        g_buf[i].buffer_size = SND_BYTES;
        memset(g_mem[i], 0, SND_BYTES);
        g_buf[i].data_size = SND_FRAMES * 4u;
        armDCacheFlush(g_mem[i], SND_BYTES);
        audoutAppendAudioOutBuffer(&g_buf[i]);
    }
    atomic_store(&g_run, true);
    if (R_FAILED(threadCreate(&g_thr, snd_thread, NULL, NULL, 0x4000, 0x2A, 2)) || R_FAILED(threadStart(&g_thr))) {
        snprintf(g_info, sizeof(g_info), "Sonido: sin hilo");
        return false;
    }
    g_ready = true;
    snprintf(g_info, sizeof(g_info), "Sonido: %u Hz, %u canales", (unsigned)audoutGetSampleRate(),
             (unsigned)audoutGetChannelCount());
    return true;
}

void sound_exit(void)
{
    if (!g_ready) {
        return;
    }
    atomic_store(&g_run, false);
    threadWaitForExit(&g_thr);
    threadClose(&g_thr);
    audoutStopAudioOut();
    audoutExit();
    for (int i = 0; i < SND_BUFS; i++) {
        free(g_mem[i]);
    }
    g_ready = false;
}

#else /* PC: sin salida (las pruebas leen el anillo) */

static char g_info[128] = "Sonido: PC";
bool sound_init(void)
{
    apu_set_output(apu_out, NULL);
    return true;
}
void sound_exit(void) {}
unsigned sound_take(int16_t *out, unsigned n) { return ring_take(out, n); }
void sound_render_test(int16_t *out, unsigned n) { sound_render(out, n); }
void sound_ritmo_test(void) { apu_set_ritmo(falta); }
void sound_push_test(const int16_t *st, unsigned n) { apu_out(NULL, st, n); }

#endif

void sound_set_on(bool on)
{
    atomic_store(&g_on, on);
    if (!on) { /* lo que quedaba, fuera */
        atomic_store(&g_r, atomic_load(&g_w));
    }
}

bool sound_on(void) { return atomic_load(&g_on); }

const char *sound_info(void)
{
    static char t[256];
    uint64_t in = atomic_load(&g_in), out = atomic_load(&g_out), sil = atomic_load(&g_silence);
    double ok = out + sil ? 100.0 * (double)out / (double)(out + sil) : 0.0;
    uint64_t st = atomic_load(&g_rep);
    snprintf(t, sizeof(t), "%s · %s · %.1f s del juego · %.0f%% del tiempo con sonido (%.1f%% repetido)%s", g_info,
             atomic_load(&g_on) ? "encendido (A)" : "apagado (A)", (double)in / 48000.0, ok,
             out ? 100.0 * (double)st / (double)out : 0.0, atomic_load(&g_drop) ? " · se perdió algo" : "");
    return t;
}
