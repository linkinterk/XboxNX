/*
 * XboxNX — dibujo con Vulkan (etapa 1).
 *
 * Usa el núcleo Vulkan de h2nx (source/vk/vkr.c: de SSX3NX y h2nx, GPL-3.0;
 * ver source/vk/PROVENANCE.md). Recibe los mismos GpuDraw que el dibujo con
 * OpenGL de gpu.c, con los vértices ya transformados por nv2a_sw.c, y:
 *   - las superficies que se muestran (las que llegan a gpu_flush_surface_async
 *     al hacer flip) se dibujan en el destino principal de vkr, que se lee a
 *     la RAM del Xbox para la pantalla;
 *   - las demás (sombras, reflejos, lo que el juego usa luego como textura)
 *     son destinos de vkr por dirección, y se usan directo como textura;
 *   - el Z se comparte por la dirección del zeta.
 * Solo con XBOXNX_VULKAN (XboxNX_vulkan.nro) y si existe
 * sdmc:/switch/XboxNX/vulkan_render.txt.
 *
 * Etapa 2 (v0.20.0), con vulkan_directo.txt: mientras se juega, el cuadro va
 * directo a la ventana con el swapchain de vkr. La ventana es de uno a la vez:
 * main.c cierra su framebuffer, gvk_direct(true), y al volver al menú o al
 * registro gvk_direct(false) y lo abre otra vez. El cuadro igual se copia a
 * la RAM (el juego lo puede usar como textura y la app lo muestra detrás del
 * menú), pero uno después, cuando la GPU ya lo terminó: nadie lo espera.
 * Con la escala 2x se dibuja al doble y a la RAM va reducido.
 */
#if defined(XBOXNX_VULKAN)

#include "resauto.h"
#include "gpu_vk.h"
#include "hash64.h"
#include "hd.h"
#include "vsh_spv.h"
#include "vsh_xform.h"
#include "gfx.h"
#include "vk/vk_log.h"
#include "vk/vkr.h"

#include <math.h>
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static VkrContext *V;
static uint8_t *g_ram;
static uint32_t g_ram_size;
static GpuStats *g_st;

/* las superficies que se mostraron alguna vez (van al destino principal) */
static uint32_t s_front[8];
static int s_nfront;
static uint32_t s_w, s_h, s_pitch; /* el destino principal */
static unsigned s_b16; /* v0.20.48: en el Xbox es de 16 bits (1: R5G6B5, 2: X1R5G5B5; 0: de 32). Aquí siempre de 32 */
static float s_zmax;
static uint32_t s_frame;
static uint8_t *s_pix;
static size_t s_pix_n;

/* v0.20.48: el ancho de la pantalla (AvSetDisplayMode), y las que aunque se
 * mostraron alguna vez no van al principal. Con antialiasing el juego dibuja en
 * una del doble de ancho y la reduce a la que se ve. En la 0.20.47 las dos iban al
 * principal, que crecía a la más grande y así se quedaba, también con los juegos
 * siguientes: después de Max Payne, todos salían en la mitad de la pantalla. */
static uint32_t s_disp_w;
static bool s_fuera[8];
static uint32_t s_exacta; /* el último cuadro (+ 1) en que se dibujó una del ancho de la pantalla */

static int front_i(uint32_t pa)
{
    for (int i = 0; i < s_nfront; i++) {
        if (s_front[i] == pa) {
            return i;
        }
    }
    return -1;
}

static bool is_front(uint32_t pa) { return front_i(pa) >= 0; }

/* ¿Está en el destino principal? */
static bool is_main(uint32_t pa)
{
    int i = front_i(pa);
    return i >= 0 && !s_fuera[i];
}

/* ¿Va al principal? Si se sabe el ancho de la pantalla, las de ese ancho; las más
 * anchas, solo si el juego no dibuja de las otras (muestra esa misma). */
static bool al_principal(uint32_t pa, uint32_t w)
{
    int i = front_i(pa);
    if (i < 0) {
        return false;
    }
    bool si = !s_disp_w || w == s_disp_w || (w > s_disp_w && (!s_exacta || s_frame + 1 > s_exacta + 4));
    if (s_disp_w && w == s_disp_w) {
        s_exacta = s_frame + 1;
    }
    s_fuera[i] = !si;
    return si;
}

static void note_front(uint32_t pa)
{
    if (is_front(pa)) {
        return;
    }
    if (s_nfront == 8) {
        memmove(s_front, s_front + 1, 7 * sizeof s_front[0]);
        memmove(s_fuera, s_fuera + 1, 7 * sizeof s_fuera[0]);
        s_nfront = 7;
    }
    s_fuera[s_nfront] = false;
    s_front[s_nfront++] = pa;
    vk_say("[VK] superficie de pantalla %08X\n", pa);
}

/* ------------------------------------------------- la pantalla directa */

static volatile int s_allow;  /* main.c soltó la ventana */
static volatile int s_lost;   /* vkr no pudo con ella: main.c la abre otra vez */
static volatile int s_live;   /* ya salió algún cuadro directo */
static volatile unsigned s_want_paso, s_win_w = 1280, s_win_h = 720; /* v0.20.51: el paso de resauto.h */
static volatile int s_fill;
static bool s_direct_on;      /* vulkan_directo.txt al abrir la app */
static int s_pend = -1;       /* el cuadro mandado que falta copiar a la RAM */
static uint32_t s_pend_pa, s_pend_pitch, s_pend_turno, s_pend_bytes;
static uint64_t s_pend_h; /* v0.20.57: cómo estaba esa RAM */
static uint64_t marca_hash(uint32_t pa, uint32_t n);
static unsigned s_pisado;
static unsigned s_pend_b16;
static unsigned a_w, a_h; /* lo que ya tiene vkr (a_w 0: nada) */
static float a_sx, a_sy;

/* el contador de FPS: main.c lo dibuja, el hilo de la GPU lo sube */
static uint32_t s_ov[2][GVK_OV_W * GVK_OV_H];
static volatile unsigned s_ov_serial, s_ov_cur;

int xbox_FramebufferPresentWanted(void) { return s_allow; }
int xbox_FramebufferHandOver(void) { return s_allow; }
void xbox_FramebufferTakeBack(void) { s_lost = 1; }
unsigned xbox_FramebufferOverlayPixels(uint32_t *rgba, int w, int h)
{
    if (rgba && w == GVK_OV_W && h == GVK_OV_H) {
        memcpy(rgba, s_ov[s_ov_cur & 1], sizeof s_ov[0]);
    }
    return s_ov_serial;
}
unsigned xbox_FramebufferGammaTexels(uint32_t *out256)
{
    const uint8_t *l = gfx_adjust_lut(NULL);
    for (unsigned i = 0; i < 256; i++) {
        uint32_t r = l ? l[i] : i, v = l ? l[256 + i] : i, a = l ? l[512 + i] : i;
        out256[i] = 0xFF000000u | r << 16 | v << 8 | a; /* B8G8R8A8 */
    }
    return 256;
}
unsigned xbox_FramebufferGammaSerial(void)
{
    unsigned n;
    (void)gfx_adjust_lut(&n);
    return n;
}
const uint8_t *xbox_FramebufferGammaLut(void) { return gfx_adjust_lut(NULL); }

/* rgba NULL: sin contador */
void gvk_overlay(const uint32_t *rgba)
{
    static unsigned n;
    if (!rgba) {
        s_ov_serial = 0;
        return;
    }
    unsigned k = (s_ov_cur + 1) & 1;
    memcpy(s_ov[k], rgba, sizeof s_ov[0]);
    s_ov_cur = k;
    if (!++n) {
        n = 1;
    }
    s_ov_serial = n;
}

static bool vk_option(const char *file, const char *env)
{
    char p[96];
    snprintf(p, sizeof p, "sdmc:/switch/XboxNX/%s", file);
    FILE *f = fopen(p, "r");
    if (!f) {
        return getenv(env) != NULL;
    }
    fclose(f);
    return true;
}

bool gvk_wanted(void) { return vk_option("vulkan_render.txt", "XBOXNX_VULKAN_RENDER"); }

static void vs_load(void);

static void to_ram(uint32_t pa, uint32_t pitch, unsigned b16, const uint8_t *px, uint32_t turno)
{
    uint32_t w = vkr_width(V), h = vkr_height(V);
    const uint32_t bpp = b16 ? 2 : 4;
    pitch = pitch ? pitch : w * bpp;
    uint32_t rw = w < s_w ? w : s_w, rh = h < s_h ? h : s_h;
    if (rw * bpp > pitch) {
        rw = pitch / bpp;
    }
    if ((uint64_t)pa + (uint64_t)pitch * rh > g_ram_size) {
        return;
    }
    /* v0.20.57: el juego ya soltó esa pantalla, y lo que hay ahora ahí es de otra
     * cosa. Max Payne, al terminar el video, abre el sonido justo en su lugar: las
     * voces quedaban en cero, y el juego se detenía (o el sonido se rompía). */
    if (!rh || !gpu_ram_entra(pa, pitch * (rh - 1) + rw * bpp, turno)) {
        return;
    }
    if (b16) { /* v0.20.48: Max Payne. Como de 32 bits, tapaba el doble: sus vértices, que están después */
        const unsigned sr = b16 == 1 ? 8 : 9, mr = b16 == 1 ? 0xF800 : 0x7C00, sg = b16 == 1 ? 5 : 6, mg = b16 == 1 ? 0x07E0 : 0x03E0;
        const uint32_t alfa = b16 == 1 ? 0 : 0x8000;
        for (uint32_t y = 0; y < rh; y++) {
            uint16_t *o = (uint16_t *)(void *)(g_ram + pa + (size_t)y * pitch);
            const uint32_t *in = (const uint32_t *)(const void *)(px + (size_t)y * w * 4);
            for (uint32_t x = 0; x < rw; x++) {
                const uint32_t v = in[x]; /* B8G8R8A8 */
                o[x] = (uint16_t)(alfa | (v >> sr & mr) | (v >> sg & mg) | (v >> 3 & 0x1F));
            }
        }
        gpu_ram_sale();
        return;
    }
    for (uint32_t y = 0; y < rh; y++) {
        memcpy(g_ram + pa + (size_t)y * pitch, px + (size_t)y * w * 4, (size_t)rw * 4);
    }
    gpu_ram_sale();
}

/* v0.20.48: el juego cambió de modo de video (Max Payne pasa de 32 a 16 bits):
 * las pantallas de antes ya no lo son, y donde iba el cuadro que falta copiar a
 * la RAM ahora hay otra cosa. Lo pide el hilo del juego; aquí se hace. */
static uint32_t s_modo_w;
static int s_modo_nuevo;
void gvk_display_mode(uint32_t w, bool otro)
{
    __atomic_store_n(&s_modo_w, w, __ATOMIC_RELAXED);
    __atomic_fetch_or(&s_modo_nuevo, otro ? 3 : 1, __ATOMIC_ACQ_REL);
}

static void modo_nuevo(void)
{
    if (__builtin_expect(__atomic_load_n(&s_modo_nuevo, __ATOMIC_ACQUIRE), 0) && V) {
        int que = __atomic_exchange_n(&s_modo_nuevo, 0, __ATOMIC_ACQ_REL);
        s_disp_w = __atomic_load_n(&s_modo_w, __ATOMIC_RELAXED);
        if (que & 2) {
            if (s_pend >= 0) {
                vkr_frame_release(V, s_pend);
                s_pend = -1;
            }
            s_nfront = 0;
            s_w = s_h = 0;
            s_exacta = 0;
        }
        vk_say("[VK] modo de video: %u de ancho%s\n", s_disp_w, que & 2 ? ", otro" : "");
    }
}

/* El cuadro que faltaba, a la RAM, y su lugar queda libre. Hay que llamarla
 * antes de rehacer el destino: vkr espera a que todos los lugares se suelten. */
static void collect(void)
{
    modo_nuevo();
    if (s_pend < 0) {
        return;
    }
    int slot = s_pend;
    s_pend = -1;
    const uint8_t *px = vkr_frame_pixels(V, slot);
    /* v0.20.57: y si el juego escribió ahí después de terminar el cuadro (algunos
     * reparten la memoria por su cuenta y no la sueltan), lo suyo es más nuevo */
    if (px && g_ram && marca_hash(s_pend_pa, s_pend_bytes) != s_pend_h) {
        s_pisado++;
    } else if (px && g_ram) {
        to_ram(s_pend_pa, s_pend_pitch, s_pend_b16, px, s_pend_turno);
        g_st->flushes++;
    }
    vkr_frame_release(V, slot);
}

static volatile int s_reviving; /* cerrada un momento (revive): que nadie más tome la ventana */
bool gvk_direct_ready(void) { return s_direct_on && (s_reviving || (V && vkr_present_possible(V))); }
bool gvk_direct_failed(void) { return s_lost != 0; }
bool gvk_direct_live(void) { return s_live != 0; }

/* En el hilo de la GPU (gpu.c la manda por la cola). */
void gvk_direct(bool on)
{
    if (!V) {
        return;
    }
    if (on) {
        s_lost = 0;
        a_w = 0; /* la app dejó la ventana en 1280x720 */
        s_allow = 1;
        return;
    }
    s_allow = 0;
    collect();
    vkr_present_release(V);
    s_live = 0;
}

void gvk_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h)
{
    s_want_paso = paso < RES_N ? paso : 0;
    s_fill = fill;
    s_win_w = win_w;
    s_win_h = win_h;
}

static volatile bool s_detalle = true;
unsigned gvk_pisado(void) { return s_pisado; }
void gvk_detalle(bool on) { s_detalle = on; }
static volatile unsigned s_filtro; /* v0.20.74 */
void gvk_filtro(unsigned n) { s_filtro = n; }

/* v0.20.51: lo que lleva trabajando la gráfica, y en cuántos cuadros (para resauto.c) */
void gvk_trabajo(uint64_t *ns, uint32_t *n)
{
    *ns = g_vkr_perf.gpu_ns;
    *n = g_vkr_perf.gpu_n;
}

bool gvk_init(GpuStats *st)
{
    g_st = st;
    s_direct_on = vk_option("vulkan_directo.txt", "XBOXNX_VULKAN_DIRECTO");
    /* sin vulkan_directo.txt no hay swapchain: la pantalla es el framebuffer de la app */
    setenv("RECOMP_VK_PRESENT", s_direct_on ? "1" : "0", 1);
    /* la caché de pipelines, en la carpeta de XboxNX (no en la de h2nx) */
    if (!getenv("H2NX_VK_PIPECACHE")) {
        setenv("H2NX_VK_PIPECACHE", "sdmc:/switch/XboxNX/vk_pipeline.cache", 1);
    }
    /* v0.22.2: sin MSAA (vkr trae 4x; h2nx también lo apaga al arrancar). Los
     * destinos aparte van a una muestra, y una profundidad solo se comparte
     * entre destinos con las mismas: con 4x en la pantalla, lo que Halo 2 dibuja
     * en dos pasadas (la luz aparte y el color con profundidad EQUAL) no salía:
     * el tranvía de Cairo Station, el cuerpo de los personajes. */
    setenv("RECOMP_MSAA", "1", 1);
    /* v0.22.7: preguntar a la gráfica por las pruebas de visibilidad (a lo sumo
     * cada 2 ms y solo si hay pendientes), sin esperar a que se muestre el cuadro */
    setenv("RECOMP_ZP_POLL", "1", 0);
#ifdef __SWITCH__
    /* v0.20.22: un cuadro de cada 300, cuánto tarda la gráfica en cada dibujo; si
     * pasó de 25 ms, los más caros a vulkan.txt */
    setenv("RECOMP_VKR_GPUPROF", "25", 0);
    setenv("RECOMP_VKR_GPUPROF_EVERY", "300", 0);
#endif
    V = vkr_create();
    if (!V) {
        return false;
    }
    vk_say("[VK] vkr listo\n");
    vs_load();
    return true;
}

/* v0.20.18: la gráfica se cayó (el controlador lo dice una vez y desde ahí no
 * dibuja nada más: pantalla negra con el juego andando). Se cierra y se abre otra
 * vez; las texturas y los programas salen de la RAM y de la SD. Lo que estaba
 * dibujado en superficies (sombras, mapas de luz) se pierde hasta que el juego
 * lo dibuje de nuevo. Cada caída deja en la Switch la memoria de la anterior sin
 * soltar (el controlador no sabe si el chip todavía la usa), así que si se cae
 * sin parar no se insiste: el dibujo pasa al procesador. */
#define CAIDAS_MAX 4
static void forget_all(void);
static void vs_again(void);
static uint64_t ns_now(void);
static uint64_t s_caida_t[CAIDAS_MAX];
static unsigned s_caidas;

static void revive(void)
{
    uint64_t t = ns_now();
    vkr_say_state(V, "se cayó");
    vk_say_error("[VK] la gráfica se cayó en el cuadro %u (van %u): se abre otra vez\n", (unsigned)s_frame, s_caidas + 1);
    bool stop = s_caidas >= CAIDAS_MAX && t - s_caida_t[s_caidas % CAIDAS_MAX] < 60000000000ull;
    s_caida_t[s_caidas++ % CAIDAS_MAX] = t;
    g_st->lost++;
    s_pend = -1; /* ese cuadro ya no sale */
    s_reviving = 1;
    __sync_synchronize();
    vkr_present_release(V);
    vkr_destroy(V);
    V = NULL;
    forget_all();
    if (!stop) {
        V = vkr_create();
    }
    if (!V) {
        s_live = 0;
        s_lost = 1; /* main.c muestra la RAM, que dibuja el procesador */
        s_reviving = 0;
        vk_say_error("[VK] %s: dibuja el procesador\n", stop ? "se cae sin parar" : "no abrió");
        return;
    }
    vs_again();
    s_reviving = 0;
    vk_say_error("[VK] lista otra vez en %u ms\n", (unsigned)((ns_now() - t) / 1000000u));
}

/* v0.20.9: al salir de la app. Antes no se cerraba nada: los hilos de vkr y la
 * memoria de la GPU quedaban vivos, y el menú homebrew caía al abrirse. */
void gvk_exit(void)
{
    if (!V) {
        return;
    }
    collect();
    vkr_say_state(V, "al salir");
    vkr_present_release(V);
    s_live = 0;
    vkr_destroy(V);
    V = NULL;
    vk_log_save(NULL);
}

void gvk_log_save(const char *path)
{
    if (V && !s_reviving) {
        vkr_say_state(V, "ahora");
    }
    vk_log_save(path);
}

void gvk_set_ram(uint8_t *ram, uint32_t size)
{
    g_ram = ram;
    g_ram_size = size;
}


/* v0.20.17: la RAM que hay debajo de cada superficie (al principio, solo con swizzle) que dibuja la
 * GPU. Lo dibujado no se copia a la RAM: si cambia, el juego soltó esa
 * superficie y puso ahí otra textura, y vale la RAM. */
typedef struct {
    uint32_t pa, bytes, frame;
    uint64_t h;
    bool lost; /* v0.20.18: se perdió con la gráfica (revive) y el juego no la ha dibujado otra vez */
} Marca;
static Marca s_marca[512];

static uint64_t marca_hash(uint32_t pa, uint32_t n)
{
    if (!g_ram || (uint64_t)pa + n > g_ram_size) {
        return 0;
    }
    if (n <= 8192) {
        return hash64(g_ram + pa, n, 1);
    }
    uint64_t h = 1;
    const uint32_t t = n < 262144 ? 64 : 256; /* trozos repartidos: en una pantalla, uno cada dos líneas */
    for (uint32_t i = 0; i < t; i++) {
        h = hash64(g_ram + pa + (uint32_t)((uint64_t)(n - 64) * i / (t - 1) & ~7ull), 64, h);
    }
    return h;
}

static Marca *marca(uint32_t pa, bool nueva)
{
    uint32_t k = (pa >> 7) * 2654435761u >> 23;
    for (uint32_t i = 0; i < 8; i++) {
        Marca *m = &s_marca[(k + i) & 511];
        if (m->pa == pa && m->bytes) {
            return m;
        }
        if (nueva && !m->bytes) {
            return m;
        }
    }
    return nueva ? &s_marca[k] : NULL;
}

/* ------------------------------------------------------------ destino */

/* cuántos dibujos van en un envío, a lo sumo (un cuadro normal no llega) */
static uint32_t part_size(void)
{
    static uint32_t n;
    if (!n) {
        const char *e = getenv("XBOXNX_VK_PARTE"); /* pruebas */
        n = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 6000;
    }
    return n;
}

/* v0.20.75: las superficies con swizzle donde el juego copia la pantalla para mezclarla
 * después con ella misma (GTA: San Andreas, sus efectos de cámara). Guardaban la imagen
 * a 640x480, y lo que se mezcla es el 40 %: a 1080p todo quedaba lavado y con los bordes
 * dobles. Van con los puntos de la pantalla. */
static struct {
    uint32_t pa, w, h;
} s_copia[8];
static unsigned s_ncopia;

static bool es_copia(uint32_t pa, uint32_t w, uint32_t h)
{
    for (unsigned i = 0; i < 8 && i < s_ncopia; i++) {
        if (s_copia[i].pa == pa && s_copia[i].w == w && s_copia[i].h == h) {
            return true;
        }
    }
    return false;
}

static uint32_t s_off_pa, s_off_frame; /* la última superficie puesta */
/* kind (v0.20.39): 0 de 32 bits (o de 16 con swizzle), 1 B8, 2 G8B8, 3 y 4 de 16 lineal (565, 555) */
static bool use_target(uint32_t pa, uint32_t pitch, bool swz, unsigned kind, int w, int h, uint32_t zeta, float zmax)
{
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        return false;
    }
    modo_nuevo();
    if (vkr_heavy(V, part_size())) { /* v0.20.20: un cuadro enorme (cargando un nivel), por partes */
        collect();
        vkr_split(V);
        if (g_st->splits++ % 500 == 0) {
            vk_say("[VK] cuadro %u: es demasiado para un envío, va por partes (van %u)\n", (unsigned)s_frame, g_st->splits);
        }
    }
    if (!swz && (!kind || kind >= 3) && w >= 320 && h >= 240 && al_principal(pa, (uint32_t)w)) {
        s_b16 = kind ? kind - 2 : 0;
        vkr_offscreen_done(V);
        if ((uint32_t)w > s_w || (uint32_t)h > s_h || (s_disp_w && (uint32_t)w != s_w)) {
            const bool ancho = s_disp_w && (uint32_t)w != s_w; /* de una de otro ancho: su medida, no la más grande */
            uint32_t nw = ancho || (uint32_t)w > s_w ? (uint32_t)w : s_w, nh = ancho || (uint32_t)h > s_h ? (uint32_t)h : s_h;
            collect(); /* con las medidas de antes, y para que vkr no espere su lugar */
            if (!vkr_set_target(V, nw, nh, zmax)) {
                return false;
            }
            s_w = nw;
            s_h = nh;
            g_st->main_w = nw, g_st->main_h = nh;
            s_zmax = zmax;
            vk_say("[VK] destino principal %ux%u\n", nw, nh);
        } else if (zmax != s_zmax) {
            vkr_set_main_zmax(V, zmax);
            s_zmax = zmax;
        }
        s_pitch = s_b16 ? pitch / 2 : pitch; /* el de la RAM */
    } else {
        uint32_t full_w = swz ? 0 : pitch / 4;
        if (full_w < (uint32_t)w || full_w > 4096) {
            full_w = 0;
        }
        const float fina = swz && s_ncopia && es_copia(pa, (uint32_t)w, (uint32_t)h) ? -1.0f : 1.0f;
        if (!vkr_offscreen_use(V, pa, (uint32_t)w, (uint32_t)h, full_w, fina, zmax)) {
            return false;
        }
        vkr_offscreen_b8(V, kind > 3 ? 3 : kind);
        if (s_off_pa != pa || s_off_frame != s_frame) {
            /* v0.20.51: también las de 32 bits lineales. Prince of Persia: The Two
             * Thrones pone sus cinemáticas en la memoria del resplandor del menú, y
             * se seguía viendo lo último que se dibujó ahí: negro. (Las que se
             * mostraron alguna vez, no: XboxNX mismo escribe en su RAM.) */
            const bool con = swz || kind || !is_front(pa);
            Marca *m = marca(pa, con);
            if (con) {
                m->pa = pa;
                m->bytes = (uint32_t)w * (uint32_t)h * (kind == 1 ? 1 : swz || kind ? 2 : 4); /* las hay de 16 bits */
                m->h = marca_hash(pa, m->bytes);
                m->frame = s_frame;
                m->lost = false;
            } else if (m) {
                m->bytes = 0;
            }
        }
        s_off_pa = pa;
        s_off_frame = s_frame;
    }
    vkr_use_zeta(V, zeta);
    return true;
}

/* ------------------------------------------------------------ texturas */

/* v0.20.59: para saber si una textura cambió se leía entera en cada cuadro: 10 MB
 * por cuadro en Halo 2, 300 MB por segundo. Eso pasa por la memoria caché de 2 MB
 * que comparten los cuatro núcleos y la vacía cinco veces por cuadro: el
 * procesador del juego volvía a pedir a la RAM su código y sus datos. Las
 * comprimidas y las de paleta (las que un juego no dibuja a mano) que llevan un
 * segundo sin cambiar se leen de a un pedazo por cuadro (de 16; las de paleta, que
 * pueden ser letras que se van agregando, de 8), más las muestras de quick_hash: un
 * cambio entero se ve en el momento, y uno chico, en esos cuadros como mucho. Si
 * una cambia, vuelve a leerse entera por un buen rato.
 * Y se vuelven a buscar por su clave aunque haya cambiado gen: con una textura
 * nueva, o al pasar a dibujar en otra parte, se leían enteras otra vez. */
#define TEX_PED 16u
#define TEX_PARTES(fmt) ((fmt) == 0x0B ? 8u : TEX_PED)
#define TEX_QUIETA 30
#define TEX_CAMBIA (-90) /* la que ya cambió una vez espera más */
#define TEX_GRANDE 16384u

typedef struct {
    uint32_t addr, fmt, w, h, bytes, frame, gen, epoch;
    bool cube;
    uint8_t sgn;
    uint32_t depth;
    uint64_t key, quick, pal; /* quick: unas muestras de sus bytes; pal: su paleta */
    VkrTex *vt;
    int32_t quieta;           /* v0.20.59: cuadros seguidos leída entera y sin cambios (o los que le faltan) */
    uint32_t turno;           /* el pedazo que toca */
    uint64_t ped[TEX_PED];    /* el hash de cada pedazo (con quieta en TEX_QUIETA) */
    uint64_t hd_key;          /* v0.20.74: cuál se viene usando, para pedirla más grande */
    uint16_t hd_n;
} TexMemo;
/* v0.20.23: grupos de 4. Eran 512 casillas elegidas con los bits bajos de
 * dirección x impar, que son cero igual que los de la dirección: las texturas
 * de un cuadro caían en unas pocas, se pisaban, y cada dibujo volvía a leerlas
 * enteras (en Conker, 80 de los 89 ms de cada cuadro). */
#define TEX_WAYS 4
#define TEX_MEMO 1024
static TexMemo s_memo[TEX_MEMO];
static unsigned s_epoch; /* GpuDraw.epoch, más los envíos partidos */

/* ¿Cambió la memoria de esta textura en medio del cuadro? Las chicas enteras; de
 * las demás, 32 trozos de 32 bytes repartidos, el final incluido. */
static uint64_t quick_hash(const uint8_t *p, uint32_t n)
{
    if (n <= 2048) {
        return hash64(p, n, 3);
    }
    uint64_t b[4], h = n;
    for (uint32_t i = 0; i < 32; i++) {
        memcpy(b, p + ((uint64_t)(n - 32) * i / 31 & ~7ull), 32);
        for (int k = 0; k < 4; k++) {
            h = (h ^ b[k]) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
    }
    return h;
}
/* El pedazo i de k. */
static uint64_t ped_hash(const uint8_t *p, uint32_t n, uint32_t i, uint32_t k)
{
    const uint32_t a = n / k * i & ~31u, b = i + 1 == k ? n : n / k * (i + 1) & ~31u;
    return hash64(p + a, b - a, i);
}

static uint32_t *s_texbuf;
static size_t s_texbuf_n;

static uint32_t *texbuf(size_t n)
{
    if (n > s_texbuf_n) {
        free(s_texbuf);
        s_texbuf = (uint32_t *)malloc(n * 4);
        s_texbuf_n = s_texbuf ? n : 0;
    }
    return s_texbuf;
}

/* v0.20.15: el destino que se está dibujando, leído por el mismo dibujo: una
 * copia (una por dibujo: varias etapas leen la misma) */
static struct {
    uint32_t pa;
    VkrTex *t;
} s_self;

/* Los componentes con signo, + 128: así el filtro mezcla números (h2nx, SBUMP). */
static void sgn_offset(uint32_t *px, size_t n, unsigned m)
{
    uint32_t x = (m & 1 ? 0x800000u : 0) | (m & 2 ? 0x8000u : 0) | (m & 4 ? 0x80u : 0) | (m & 8 ? 0x80000000u : 0);
    for (size_t i = 0; x && i < n; i++) {
        px[i] ^= x;
    }
}

/* ---- v0.20.74: texturas HD (hd.h) ---- */
#define HD_SAL 0x48445F58424F584Eull /* la clave de la grande: la de la textura ^ esto */
#define HD_ESPERA 20u                /* cuadros con la misma antes de pedirla (las que cambian seguido, no) */
static unsigned hd_espera(void)
{
    static int n = -1;
    if (n < 0) {
        n = getenv("XBOXNX_HD_YA") ? 1 : (int)HD_ESPERA; /* pruebas */
    }
    return (unsigned)n;
}
#define HD_TOPE (480ull << 20)       /* con más que esto en la gráfica, no se piden */
static uint64_t s_hd_bytes;
static HdTex s_hd_lista;             /* la que no cupo en lo de este cuadro */

/* la grande de esta clave, si ya está (y así vkr sabe que se usa; la original, no: la suelta) */
static VkrTex *hd_busca(uint64_t key) { return hd_modo_actual() ? vkr_tex_find(V, key ^ HD_SAL) : NULL; }

/* Se está usando la original: ¿se pide la grande? */
static void hd_pide(TexMemo *m, const GpuTex *t, uint64_t key)
{
    if (!hd_modo_actual() || t->linear || t->cube || t->depth || t->sgn || !t->data || !t->bytes || !t->decode || !t->bilinear ||
        t->w < 16 || t->h < 16 || t->w > 1024 || t->h > 1024) {
        return;
    }
    if (m->hd_key != key) {
        m->hd_key = key;
        m->hd_n = 0;
    }
    if (m->hd_n != hd_espera()) { /* 0..: esperando; más: ya pedida (si en 1200 cuadros no llegó, otra vez) */
        m->hd_n = m->hd_n >= 1200 ? 0 : (uint16_t)(m->hd_n + 1);
        return;
    }
    uint32_t *px = s_hd_bytes < HD_TOPE ? hd_hueco(t->w, t->h) : NULL;
    if (px) {
        t->decode(t->ctx, 0, px);
        hd_manda(key, t->w, t->h, px, (t->au == 1 ? 1u : 0u) | (t->av == 1 ? 2u : 0u) | (t->mip ? 0u : 4u));
        m->hd_n++;
    }
}

/* Una vez por cuadro: las que el hilo terminó, a la gráfica (pocas: no se atrasa el cuadro) */
static void hd_cuadro(void)
{
    uint32_t w, h, ms;
    size_t van = 0;
    vkr_info(V, &w, &h, &ms, &s_hd_bytes);
    while (van < (3u << 20) && (s_hd_lista.data || hd_lista(&s_hd_lista))) {
        HdTex *l = &s_hd_lista;
        if (hd_modo_actual() && !vkr_tex_find(V, l->key ^ HD_SAL) && vkr_has_bc7(V) &&
            !vkr_tex_create_bc7(V, l->key ^ HD_SAL, l->w, l->h, l->mips, l->data, l->size, 0)) {
            static unsigned veces;
            if (++veces % 120) {
                return; /* no cupo en este cuadro: en el que sigue */
            }
        }
        van += l->size;
        free(l->data);
        l->data = NULL;
    }
}

static bool s_tex_uno; /* v0.20.71: es algo dibujado y el formato que pide el juego no tiene alfa (vale 1) */
static uint32_t s_tex_w, s_tex_h; /* v0.20.39: la medida de lo que dio, si es algo dibujado (0: la del juego) */
static VkrTex *texture_for(const GpuTex *t)
{
    s_tex_w = s_tex_h = 0;
    s_tex_uno = false;
    if (!t->w || !t->h || t->w > 4096 || t->h > 4096) {
        return NULL;
    }
    bool lost = false;
    const bool sin_alfa = t->fmt == 0x03 || t->fmt == 0x05 || t->fmt == 0x07 || t->fmt == 0x11 || t->fmt == 0x1C || t->fmt == 0x1E;
    { /* v0.20.17: ¿sigue siendo la superficie que se dibujó? Una vez por cuadro */
        Marca *k = marca(t->addr, false);
        if (k && k->frame != s_frame) {
            k->frame = s_frame;
            if (marca_hash(k->pa, k->bytes) != k->h) {
                k->bytes = 0;
                vkr_offscreen_forget(V, t->addr);
            }
        }
        lost = k && k->bytes && k->lost;
    }
    /* v0.22.4: la pantalla misma como textura (el menú de Halo 2, el
     * resplandor): lo dibujado hasta ahora. Antes salía el primer cuadro de esa
     * dirección, de cuando todavía no se sabía que era la pantalla, congelado. */
    if (!t->cube && t->linear && is_main(t->addr) && s_w) {
        VkrTex *mt = vkr_main_tex(V);
        if (mt) {
            s_tex_uno = sin_alfa;
            g_st->swz_direct++;
            return mt;
        }
    }
    /* v0.20.21: la profundidad de la escena como textura (el desenfoque y el
     * resplandor de Conker). Está en la gráfica: en la RAM solo hay basura. */
    if (!t->cube && !t->depth && t->linear) {
        int o = t->fmt == 0x3F ? ZT_ABGR : t->fmt == 0x41 ? ZT_RGBA : t->fmt == 0x12 ? ZT_ARGB : t->fmt == 0x1E ? ZT_XRGB :
                t->fmt == 0x40 ? ZT_BGRA : -1;
        VkrTex *zt = o >= 0 ? vkr_zeta_tex(V, t->addr, t->w, t->h, o) : NULL;
        if (zt) {
            g_st->ztex++;
            return zt;
        }
    }
    /* v0.20.39: las de 8 bits (la sombra de cada personaje en Unreal Championship 2) */
    if (!t->cube && !t->depth && t->linear) {
        int o = t->fmt == 0x13 ? 0 : t->fmt == 0x1B ? 1 : t->fmt == 0x1F ? 2 : t->fmt == 0x17 ? 3 : t->fmt == 0x20 ? 4 :
                t->fmt == 0x10 || t->fmt == 0x11 || t->fmt == 0x1C ? 5 : -1; /* 5: 16 bits (el resplandor de Mortal Kombat) */
        VkrTex *ot = o >= 0 ? vkr_offscreen_tex8(V, t->addr, o) : NULL;
        if (ot) {
            vkr_offscreen_size(V, t->addr, &s_tex_w, &s_tex_h);
            g_st->swz_direct++;
            return ot;
        }
    }
    /* una superficie dibujada por la GPU: su imagen directo. DXT, con paleta o
     * YUV no puede serlo: el juego reusó esa memoria para otra cosa. */
    {
        uint32_t ow, oh;
        bool other = t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F || t->fmt == 0x0B || t->fmt == 0x24 ||
                     t->fmt == 0x25;
        /* de 16 bits: solo si es la misma superficie (v0.20.15) */
        bool b16 = t->fmt == 0x02 || t->fmt == 0x03 || t->fmt == 0x05 || t->fmt == 0x10 || t->fmt == 0x11 || t->fmt == 0x1C;
        if (!t->cube && !t->depth && !other && vkr_offscreen_size(V, t->addr, &ow, &oh) && (!b16 || (ow == t->w && oh == t->h))) {
            VkrTex *ot = vkr_offscreen_tex(V, t->addr);
            if (!ot && b16) {
                if (!s_self.t || s_self.pa != t->addr) {
                    s_self.pa = t->addr;
                    s_self.t = vkr_offscreen_self(V, t->addr);
                }
                ot = s_self.t;
            }
            if (ot) {
                s_tex_w = ow, s_tex_h = oh;
                s_tex_uno = sin_alfa;
                g_st->swz_direct++;
                return ot;
            }
        }
    }
    /* v0.20.49: un cubo con las caras dibujadas: lo que se refleja en la pintura de
     * los carros de Need for Speed: Underground. Se leía de la RAM, donde solo hay
     * basura, y los carros salían planos y descoloridos. */
    if (t->cube && !t->linear && !t->sgn && t->w == t->h && t->bytes && (t->fmt == 0x06 || t->fmt == 0x07 || t->fmt == 0x3A || t->fmt == 0x3B || t->fmt == 0x3C)) {
        uint32_t cara[6];
        for (uint32_t f = 0; f < 6; f++) {
            cara[f] = t->addr + t->bytes / 6 * f;
            Marca *k = f ? marca(cara[f], false) : NULL; /* la primera ya se miró */
            if (k && k->frame != s_frame) {
                k->frame = s_frame;
                if (marca_hash(k->pa, k->bytes) != k->h) {
                    k->bytes = 0;
                    vkr_offscreen_forget(V, cara[f]);
                }
            }
        }
        VkrTex *ct = vkr_offscreen_cube(V, cara, t->w);
        if (ct) {
            g_st->swz_direct++;
            return ct;
        }
    }
    if (lost && !t->cube && !t->depth) { /* en la RAM solo hay basura: gris hasta que lo dibuje */
        static const uint32_t gris = 0xFF808080u;
        const uint64_t key = 0x677269730001ull;
        VkrTex *g = vkr_tex_find(V, key);
        return g ? g : vkr_tex_create_ex(V, key, 1, 1, &gris, 0);
    }
    uint32_t gen = vkr_tex_gen(V);
    /* la paleta es parte de cuál es: la misma textura sale con varias en un cuadro */
    uint64_t pal = t->pal && t->pal_bytes ? hash64(t->pal, t->pal_bytes, 5) : 0;
    uint64_t mix = (pal ^ (uint64_t)t->addr << 24 ^ (uint64_t)t->fmt << 56 ^ (uint64_t)t->w << 12 ^ t->h ^ (uint64_t)t->sgn << 52) * 0x9E3779B97F4A7C15ull;
    TexMemo *set = &s_memo[(mix >> 40) % (TEX_MEMO / TEX_WAYS) * TEX_WAYS], *m = NULL;
    bool es = false; /* v0.20.59: la misma, aunque su puntero ya no valga (gen: cambia al hacer o soltar cualquier textura) */
    for (int i = 0; i < TEX_WAYS && !es; i++) {
        TexMemo *e = &set[i];
        es = e->vt && e->addr == t->addr && e->fmt == t->fmt && e->w == t->w && e->h == t->h && e->cube == t->cube &&
             e->sgn == t->sgn && e->depth == t->depth && e->bytes == t->bytes && e->pal == pal;
        /* si no está: la libre, o la que hace más que no se usa */
        if (es || !m || (m->vt && (!e->vt || s_frame - e->frame > s_frame - m->frame))) {
            m = e;
        }
    }
    const bool same_id = es && m->gen == gen;
    uint64_t quick = 0;
    bool data = t->data && t->bytes;
    if (same_id && m->frame == s_frame) { /* ya se miró en este cuadro */
        if (m->epoch == s_epoch) {
            return m->vt;
        }
        if (!data || (quick = quick_hash(t->data, t->bytes)) == m->quick) {
            m->epoch = s_epoch;
            return m->vt;
        }
    }
    if (data && !quick) {
        quick = quick_hash(t->data, t->bytes);
    }
    const bool puede = data && t->bytes >= TEX_GRANDE && (t->fmt == 0x0C || t->fmt == 0x0E || t->fmt == 0x0F || t->fmt == 0x0B);
    /* v0.20.59 (arriba): ya mirada en este cuadro, o quieta. La quieta, solo si se usó
     * también en el cuadro anterior: si dejó de usarse, el juego pudo poner otra cosa */
    if (es && puede && quick == m->quick && (m->frame == s_frame || (m->quieta >= TEX_QUIETA && s_frame - m->frame == 1))) {
        bool igual = m->frame == s_frame;
        if (!igual) {
            const uint32_t k = TEX_PARTES(t->fmt), i = m->turno++ % k;
            g_st->tex_checks++;
            g_st->tex_check_bytes += t->bytes / k;
            igual = ped_hash(t->data, t->bytes, i, k) == m->ped[i];
        }
        VkrTex *vt = igual ? hd_busca(m->key) : NULL;
        if (igual && vt) {
            m->hd_n = 0;
        } else if (igual && (vt = vkr_tex_find(V, m->key)) != NULL) { /* por su clave: ¿sigue en la gráfica? */
            hd_pide(m, t, m->key);
        }
        if (vt) {
            m->vt = vt;
            m->gen = gen;
            m->frame = s_frame;
            m->epoch = s_epoch;
            return vt;
        }
    }
    if (es && puede && m->quieta == TEX_QUIETA - 1) {
        /* antes de leerla entera: si el juego la cambia mientras, sale distinta y
         * vuelve a empezar (al revés, el cambio quedaría dado por bueno) */
        for (uint32_t i = 0, k = TEX_PARTES(t->fmt); i < k; i++) {
            m->ped[i] = ped_hash(t->data, t->bytes, i, k);
        }
        m->turno = m->addr >> 12; /* que no toque el mismo a todas */
    }
    uint64_t key = 0xC0FFEEull ^ (uint64_t)t->fmt << 40 ^ (uint64_t)t->w << 20 ^ t->h ^ (uint64_t)t->cube << 63 ^ (uint64_t)t->sgn << 58 ^ (uint64_t)t->depth << 48;
    if (data) {
        key = hash64(t->data, t->bytes, key);
        g_st->tex_checks++;
        g_st->tex_check_bytes += t->bytes;
    }
    if (pal) {
        key = hash64((const uint8_t *)&pal, 8, key);
    }
    VkrTex *vt = hd_busca(key);
    const bool hd = vt != NULL;
    vt = hd ? vt : vkr_tex_find(V, key); /* (así vkr sabe que se usa: si no, a los minutos la soltaba y se subía otra vez) */
    if (!vt && t->decode) {
        size_t texels = (size_t)t->w * t->h;
        if (t->cube) {
            uint32_t *px = texbuf(texels * 6);
            if (!px || t->w != t->h) {
                return NULL;
            }
            for (int f = 0; f < 6; f++) {
                t->decode(t->ctx, f, px + texels * f);
            }
            sgn_offset(px, texels * 6, t->sgn);
            vt = vkr_tex_create_cube(V, key, t->w, px);
        } else if (t->depth) { /* v0.20.15: 3D */
            uint32_t *px = texels * t->depth <= (16u << 20) ? texbuf(texels * t->depth) : NULL;
            if (!px) {
                return NULL;
            }
            for (uint32_t z = 0; z < t->depth; z++) {
                t->decode(t->ctx, (int)z, px + texels * z);
            }
            sgn_offset(px, texels * t->depth, t->sgn);
            vt = vkr_tex_create_3d(V, key, t->w, t->h, t->depth, px, t->mip != 0);
        } else {
            uint32_t *px = texbuf(texels);
            if (!px) {
                return NULL;
            }
            t->decode(t->ctx, 0, px);
            sgn_offset(px, texels, t->sgn);
            vt = vkr_tex_create_ex(V, key, t->w, t->h, px, t->mip != 0);
        }
        g_st->uploads++;
        g_st->upload_bytes += texels * 4 * (t->cube ? 6 : t->depth ? t->depth : 1);
        gen = vkr_tex_gen(V);
    }
    if (!es) {
        m->quieta = 0;
    } else if (m->key != key) {
        m->quieta = TEX_CAMBIA;
    } else if (m->quieta < TEX_QUIETA && puede && m->frame != s_frame) {
        m->quieta++;
    }
    m->addr = t->addr;
    m->fmt = t->fmt;
    m->sgn = t->sgn;
    m->depth = t->depth;
    m->w = t->w;
    m->h = t->h;
    m->cube = t->cube;
    m->bytes = t->bytes;
    m->frame = s_frame;
    m->epoch = s_epoch;
    m->quick = quick;
    m->pal = pal;
    m->gen = gen;
    m->key = key;
    m->vt = vt;
    if (hd) {
        m->hd_n = 0;
    } else if (vt) {
        hd_pide(m, t, key);
    }
    return vt;
}

/* ------------------------------------------------------------ dibujo */

static float b8(uint32_t v, int sh) { return (float)((v >> sh) & 0xFF) / 255.0f; }

static VkrVertex *s_v;
static uint32_t s_vn;
static uint32_t *s_idx;
static uint32_t s_idxn;

static bool grow(void **p, uint32_t *have, uint32_t need, size_t sz)
{
    if (need <= *have) {
        return true;
    }
    uint32_t n = need + need / 2 + 64;
    void *q = realloc(*p, (size_t)n * sz);
    if (!q) {
        return false;
    }
    *p = q;
    *have = n;
    return true;
}

/* los índices de cada primitiva del NV2A como lista (triángulos, líneas o puntos) */
static uint32_t make_indices(unsigned prim, uint32_t n, uint32_t *topo)
{
    uint32_t k = 0, i;
    if (!grow((void **)&s_idx, &s_idxn, n * 3 + 6, 4)) {
        return 0;
    }
    switch (prim) {
    case 1: /* puntos */
        *topo = VKR_TOPO_POINTS;
        for (i = 0; i < n; i++) s_idx[k++] = i;
        break;
    case 2: /* líneas */
        *topo = VKR_TOPO_LINES;
        for (i = 0; i + 1 < n; i += 2) { s_idx[k++] = i; s_idx[k++] = i + 1; }
        break;
    case 3: /* lazo */
    case 4: /* tira de líneas */
        *topo = VKR_TOPO_LINES;
        for (i = 0; i + 1 < n; i++) { s_idx[k++] = i; s_idx[k++] = i + 1; }
        if (prim == 3 && n > 2) { s_idx[k++] = n - 1; s_idx[k++] = 0; }
        break;
    case 5: /* triángulos */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i += 3) { s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2; }
        break;
    case 6: /* tira */
    case 9: /* tira de quads (es una tira con los mismos vértices) */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) { s_idx[k++] = i + 1; s_idx[k++] = i; s_idx[k++] = i + 2; }
            else { s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2; }
        }
        break;
    case 7:  /* abanico */
    case 10: /* polígono */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 1; i + 1 < n; i++) { s_idx[k++] = 0; s_idx[k++] = i; s_idx[k++] = i + 1; }
        break;
    case 8: /* quads */
        *topo = VKR_TOPO_TRIANGLES;
        for (i = 0; i + 3 < n; i += 4) {
            s_idx[k++] = i; s_idx[k++] = i + 1; s_idx[k++] = i + 2;
            s_idx[k++] = i; s_idx[k++] = i + 2; s_idx[k++] = i + 3;
        }
        break;
    default:
        return 0;
    }
    return k;
}

static void fill_state(VkrDrawState *st, const GpuDraw *d)
{
    memset(st, 0, sizeof *st);
    s_self.t = NULL;
    st->depth_test = d->dtest && d->zfmt;
    st->aa_x = (float)d->ax, st->aa_y = (float)d->ay; /* v0.20.61 */
    /* v0.22.6: Halo 2 pide w-buffer y deja la z de la pantalla en el último
     * 0,05 % del rango: por z, las pasadas EQUAL y lo que está cerca de otra
     * cosa se peleaban (puntos en las paredes y el suelo). Como h2nx. */
    st->w_buffer = d->wbuf;
    st->wclip_min = d->wbuf && isfinite(d->clip_min) ? d->clip_min : 0.0f;
    st->depth_write = d->dmask && d->zfmt;
    st->depth_func = d->dfunc >= 0x200 && d->dfunc <= 0x207 ? d->dfunc : 0x207;
    if (d->cull && (d->cull_face == 0x404 || d->cull_face == 0x405 || d->cull_face == 0x408)) {
        st->cull = d->cull_face == 0x404 ? 1 : d->cull_face == 0x408 ? 3 : 2;
    }
    st->front_ccw = d->front_face == 0x901;
    if (d->poff && d->zfmt && isfinite(d->poff_factor) && isfinite(d->poff_bias) &&
        (d->poff_factor != 0.0f || d->poff_bias != 0.0f)) {
        st->zbias = 1;
        st->zbias_slope = d->poff_factor;
        st->zbias_units = d->poff_bias * (16777216.0f / (d->zmax + 1.0f));
    }
    st->blend_enable = d->blend;
    st->blend_src = d->sfac;
    st->blend_dst = d->dfac;
    st->blend_eq = d->beq ? d->beq : 0x8006;
    st->blend_color[0] = b8(d->bcolor, 16);
    st->blend_color[1] = b8(d->bcolor, 8);
    st->blend_color[2] = b8(d->bcolor, 0);
    st->blend_color[3] = b8(d->bcolor, 24);
    st->write_mask = ((d->cmask & 0x00FF0000u) ? 1u : 0u) | ((d->cmask & 0x0000FF00u) ? 2u : 0u) |
                     ((d->cmask & 0x000000FFu) ? 4u : 0u) | ((d->cmask & 0xFF000000u) ? 8u : 0u);
    st->alpha_func = d->atest ? d->afunc : 0;
    st->alpha_ref = d->aref & 0xFF;
    if (d->stest && d->zfmt == 2) {
        st->stencil_test = 1;
        st->stencil_func = d->sfunc;
        st->stencil_ref = d->sref;
        st->stencil_read_mask = d->sfmask;
        st->stencil_write_mask = d->swrite ? d->smask : 0;
        st->stencil_fail = d->sop_fail;
        st->stencil_zfail = d->sop_zfail;
        st->stencil_zpass = d->sop_zpass;
    }
    st->point_size = d->psize > 0 ? d->psize : 1.0f;
    st->point_params = d->psize < 0;
    st->point_sprite = d->prim == 1 && d->psprite;

    VkrUniforms *u = &st->u;
    memcpy(u->color_icw, d->c_icw, sizeof u->color_icw);
    memcpy(u->alpha_icw, d->a_icw, sizeof u->alpha_icw);
    memcpy(u->color_ocw, d->c_ocw, sizeof u->color_ocw);
    memcpy(u->alpha_ocw, d->a_ocw, sizeof u->alpha_ocw);
    memcpy(u->factor0, d->factor0, sizeof u->factor0);
    memcpy(u->factor1, d->factor1, sizeof u->factor1);
    u->final0 = d->fcw0;
    u->final1 = d->fcw1;
    u->final_c0 = d->fc0;
    u->final_c1 = d->fc1;
    u->control = d->cctl;
    u->rc_seen = 1;
    u->fog_enable = d->fog;
    u->fog_color[0] = b8(d->fog_color, 16); /* como argb_vec de gpu.c */
    u->fog_color[1] = b8(d->fog_color, 8);
    u->fog_color[2] = b8(d->fog_color, 0);
    u->fog_color[3] = 1.0f;
    u->fog_param[0] = d->fog_p[0];
    u->fog_param[1] = d->fog_p[1];
    u->fog_param[2] = d->fog ? (float)d->fog_mode : 0.0f;
    uint32_t prog = 0;
    for (int k = 0; k < 4; k++) {
        const GpuTex *t = &d->tex[k];
        u->tex_scale[k][0] = u->tex_scale[k][1] = 1.0f;
        st->addr_u[k] = st->addr_v[k] = 3;
        if (!t->on || !t->mode) {
            continue;
        }
        prog |= (t->mode & 31u) << (5 * k);
        if (t->akill) {
            u->alpha_kill |= 1u << k;
        }
        if (t->mode == 4 || t->mode == 5 || t->mode == 0x0A || t->mode == 0x11) {
            continue; /* sin textura: pasa las coordenadas, o un producto punto para la que sigue */
        }
        if (d->sgn_val) {
            u->tex_sgn |= (uint32_t)t->sgn << (4 * k);
        } else {
            st->sbump |= t->sgn != 0;
        }
        VkrTex *vt = texture_for(t);
        st->tex[k] = vt;
        st->tex_one[k] = s_tex_uno;
        st->addr_u[k] = t->au ? t->au : 1;
        st->addr_v[k] = t->av ? t->av : 1;
        st->addr_w[k] = t->aw ? t->aw : 1;
        st->border[k] = t->border;
        st->linear[k] = !t->bilinear ? 0 : (t->mip || t->cube) ? 1 : 2;
        if (t->linear && !t->cube) {
            uint32_t tw = t->w, th = t->h;
            if (is_main(t->addr) && s_w) {
                tw = s_w, th = s_h; /* el destino puede ser más grande que lo que pide */
            } else if (s_tex_w && s_tex_h) { /* v0.20.39: también las demás superficies */
                tw = s_tex_w, th = s_tex_h;
            }
            u->tex_scale[k][0] = 1.0f / (float)tw;
            u->tex_scale[k][1] = 1.0f / (float)th;
        }
        u->tex_scale[k][2] = t->cube && vt ? ((vkr_tex_flags(vt) & VKR_TEX_CUBE) ? 2.0f : 1.0f) : 0.0f;
        if (vt && (vkr_tex_flags(vt) & VKR_TEX_3D)) {
            u->tex_scale[k][2] = 3.0f;
            st->vol = 1;
        }
        u->tex_scale[k][3] = (float)t->h;
    }
    u->stage_program = prog;
    /* v0.20.51 (como h2nx): un combinador que elige por un umbral (mux) lee una
     * máscara, no un dibujo. Las balas del contador de Halo 2 son una textura de
     * 98x20 que se dibuja 1:1; a más resolución, el filtro inventaba valores entre
     * una bala y la de al lado, y las gastadas salían como contornos rotos. */
    if (a_sy > 1.0f) {
        bool mux = false;
        for (unsigned i = 0; i < (d->cctl & 15u) && i < 8; i++) {
            mux |= ((d->c_ocw[i] | d->a_ocw[i]) & 0x4000u) != 0;
        }
        for (int k = 0; mux && k < 4; k++) {
            if (d->tex[k].on && d->tex[k].linear && !d->tex[k].cube) {
                st->linear[k] = 0;
            }
        }
    }
    /* v0.20.14: relieve y reflejos (xbox.frag, stage_fetch) */
    u->other_input = d->other_input;
    if (!st->vol && (d->sgn_val || (d->tex[3].on && d->tex[3].mode == 0x12))) {
        st->vol = 2;
    }
    for (int k = 1; k < 4; k++) {
        memcpy(u->bump_mat[k], d->bump[k], sizeof u->bump_mat[k]);
        u->bump_so[k][0] = d->bump[k][4];
        u->bump_so[k][1] = d->bump[k][5];
        u->bump_so[k][2] = d->eye[k - 1];
    }
}

/* ------------------------------------------- los vertex programs (v0.21.0)
 *
 * Cada programa del juego se pasa a SPIR-V una vez (vsh_spv.c) y vkr hace sus
 * pipelines en otro hilo. Mientras uno se compila, ese dibujo lo transforma la
 * CPU aquí mismo: se ve igual y el juego no se para. Las palabras de cada
 * programa quedan en la SD (vk_programas.bin): la próxima vez, vkr compila sus
 * pipelines al arrancar, antes de que hagan falta. */
typedef struct {
    uint64_t key;
    Nv2aVshProgram prog;
    uint16_t mask;
    int idx; /* el de vkr; -1: no se pudo */
} VsProg;
#define VS_MAX 8192 /* v0.20.59: eran 1024 entre todos los juegos, y con diez ya van 812: los de más los hacía la CPU */
#define VS_INS 320 /* v0.20.51: los de la función fija pasan de las 136 del NV2A */
#define VS_HASH 32768
static VsProg s_vs[VS_MAX];
static unsigned s_nvs;
static uint16_t s_vsh[VS_HASH]; /* índice + 1 en s_vs */
static bool s_vs_off;
static float s_vsc[192 * 4];
static uint32_t s_vsc_gen;
#define VS_FILE_MAGIC 0x31505658u /* "XVP1" */

static VsProg *vs_find(uint64_t key)
{
    for (unsigned i = (unsigned)(key >> 1) % VS_HASH; s_vsh[i]; i = (i + 1) % VS_HASH) {
        if (s_vs[s_vsh[i] - 1].key == key) {
            return &s_vs[s_vsh[i] - 1];
        }
    }
    return NULL;
}

/* la misma cuenta que run_program de nv2a_sw.c */
static uint64_t vs_key_of(const uint32_t *w, unsigned n)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < n * 4; i++) {
        h = (h ^ w[i]) * 1099511628211ull;
    }
    return h | 1;
}

static void vs_register(VsProg *p)
{
    size_t len = 0;
    unsigned consts = 0;
    uint32_t *spv = vsh_spv(&p->prog, &len, &p->mask, &consts);
    if (spv) {
        p->idx = vkr_vsh_register(V, (uint32_t)(p->key ^ p->key >> 32), spv, len, consts);
        free(spv);
    }
}

/* los que ya se conocían, en la gráfica recién abierta */
static void vs_again(void)
{
    for (unsigned i = 0; i < s_nvs; i++) {
        if (s_vs[i].idx >= 0) {
            s_vs[i].idx = -1;
            vs_register(&s_vs[i]);
        }
    }
}

static VsProg *vs_add(uint64_t key, const uint32_t *w, unsigned n)
{
    if (s_nvs >= VS_MAX) {
        return NULL;
    }
    VsProg *p = &s_vs[s_nvs++];
    memset(p, 0, sizeof *p);
    p->key = key;
    p->idx = -1;
    unsigned i = (unsigned)(key >> 1) % VS_HASH;
    while (s_vsh[i]) {
        i = (i + 1) % VS_HASH;
    }
    s_vsh[i] = (uint16_t)s_nvs;
    if (nv2a_vsh_parse_program(&p->prog, w, n) == NV2AVPR_SUCCESS) {
        vs_register(p);
    }
    if (p->idx >= 0) {
        g_st->vs_progs++;
    } else {
        g_st->vs_bad++;
    }
    return p;
}

static const char *vs_file(void)
{
    const char *e = getenv("XBOXNX_VK_PROGRAMAS");
    return e ? e : "sdmc:/switch/XboxNX/vk_programas.bin";
}

static void vs_load(void)
{
    s_vs_off = vk_option("sin_vertices_gpu.txt", "XBOXNX_SIN_VERTICES_GPU");
    FILE *f = s_vs_off ? NULL : fopen(vs_file(), "rb");
    if (!f) {
        return;
    }
    uint32_t n, w[VS_INS * 4];
    bool ok = fread(&n, 4, 1, f) == 1 && n == VS_FILE_MAGIC;
    while (ok && fread(&n, 4, 1, f) == 1) {
        ok = n && n <= VS_INS && fread(w, 16, n, f) == n;
        if (ok) {
            uint64_t key = vs_key_of(w, n);
            if (!vs_find(key)) {
                vs_add(key, w, n);
            }
        }
    }
    fclose(f);
    g_st->vs_known = s_nvs;
    if (!ok) { /* cortado a medias: se empieza otra vez */
        remove(vs_file());
    }
    vk_say("[VK] %u vertex programs guardados\n", s_nvs);
}

static void vs_save(const uint32_t *w, uint32_t n)
{
    FILE *f = fopen(vs_file(), "ab");
    if (!f) {
        return;
    }
    fseek(f, 0, SEEK_END);
    if (ftell(f) == 0) {
        uint32_t m = VS_FILE_MAGIC;
        fwrite(&m, 4, 1, f);
    }
    uint32_t rec[1 + VS_INS * 4];
    rec[0] = n;
    memcpy(rec + 1, w, (size_t)n * 16);
    fwrite(rec, 4 + (size_t)n * 16, 1, f);
    fclose(f);
}

int gvk_vs_state(uint64_t key)
{
    if ((!V && !s_reviving) || s_vs_off) {
        return 2;
    }
    VsProg *p = vs_find(key);
    return !p ? 0 : p->idx >= 0 ? 1 : 2;
}

bool gvk_vs_prepare(uint64_t key, const char *src)
{
    if (!V || s_vs_off) {
        return false;
    }
    VsProg *p = vs_find(key);
    if (!p && src) {
        uint32_t w[VS_INS * 4];
        size_t l = strlen(src);
        if (!l || l % 32 || l > VS_INS * 32) {
            return false;
        }
        for (size_t i = 0; i < l / 8; i++) {
            char t[9] = {0};
            memcpy(t, src + i * 8, 8);
            w[i] = (uint32_t)strtoul(t, NULL, 16);
        }
        p = vs_add(key, w, (unsigned)(l / 32));
        if (p && p->idx >= 0) {
            vs_save(w, (uint32_t)(l / 32));
        }
    }
    return p && p->idx >= 0;
}

static float *s_pk;
static uint32_t s_pkn;

/* El dibujo (índices en s_idx) con su programa en la GPU. 0: su pipeline no
 * está todavía, que lo transforme la CPU (vs_cpu). */
static int vs_draw(const GpuDraw *d, const VsProg *p, VkrDrawState *st, const float *pk, uint32_t nv, uint32_t nidx)
{
    if (memcmp(s_vsc, d->vs_consts, sizeof s_vsc)) {
        memcpy(s_vsc, d->vs_consts, sizeof s_vsc);
        s_vsc_gen++;
    }
    st->vs_id = d->vs_pk ? d->vs_pk_id : 0;
    st->vs_keep = d->vs_pk && d->vs_fijo;
    g_st->vk_reused = vkr_vsh_kept(V);
    st->vs_flags = !d->spec ? 1 : d->spec_a1 ? 2 : 0;
    uint32_t k = (uint32_t)__builtin_popcount(p->mask);
    return vkr_draw_vsh(V, pk, nv, k ? k : 1, NULL, 0, (uint32_t)p->idx, (const float (*)[4])(const void *)s_vsc,
                        s_vsc_gen, s_idx, nidx, st);
}

/* pk: los vértices con las entradas de mask juntas. s_tv: ya transformados. */
static float *s_tv;
static uint32_t s_tvn;

static uint64_t ns_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* v0.20.27: transformar vértices aquí es lento (el programa del juego, paso por
 * paso), y el pipeline de mientras interpreta también los colores: de 5 a 10 ms
 * de la gráfica cada uno. Al empezar una parte nueva, con 200 modelos cuyo
 * pipeline se está compilando, un cuadro tardaba casi un segundo, y eran cuatro
 * segundos así. Pasado este tiempo en un cuadro, los modelos que falten no se
 * dibujan en ese cuadro: aparecen en cuanto su pipeline está. Los dibujos chicos
 * (rectángulos: el fondo, las letras) y los que miden visibilidad, siempre. */
#define CPUV_TOPE_NS 12000000u
#define CPUV_CHICO 48u
static uint64_t s_cpuv_ns;

static bool vs_cpu(const GpuDraw *d, const VsProg *p, const float *pk, uint32_t nv)
{
    if (!grow((void **)&s_tv, &s_tvn, nv, GPU_VERT_FLOATS * sizeof(float))) {
        return false;
    }
    float in[16][4];
    memset(in, 0, sizeof in);
    for (uint32_t i = 0; i < nv; i++) {
        for (unsigned m = p->mask; m; m &= m - 1) {
            memcpy(in[__builtin_ctz(m)], pk, 16);
            pk += 4;
        }
        if (!p->mask) {
            pk += 4;
        }
        float *o = s_tv + (size_t)i * GPU_VERT_FLOATS;
        vsh_xform(&p->prog, (float *)(uintptr_t)d->vs_consts, (const float (*)[4])in, o);
        if (!(fabsf(o[3]) < 1e30f) || o[3] == 0) {
            o[3] = 1.0f; /* v0.20.48: como en vsh_spv.c y nv2a_sw.c (ya en pantalla). Faltaba aquí: en Burnout Revenge, sin letreros ni la imagen final mientras se preparaban sus efectos */
        }
    }
    return true;
}

/* v0.20.77: ver rafaga() */
#ifndef RAFAGA
#define RAFAGA 2000u
#define RAFAGA_CADA 300u /* cuadros, entre una y otra */
#endif
static uint32_t s_raf_base, s_raf_ant = ~0u, s_raf_fin;
static uint64_t s_raf_t; /* 0: no */

/* v0.20.25: un cuadro con cientos de dibujos que leen lo que están dibujando
 * (Conker, al empezar un nivel): qué son, para vulkan.txt. Unos pocos seguidos,
 * tres veces por sesión. */
static void se_lee_log(const GpuDraw *d, const VsProg *p, const float *pk, uint32_t n)
{
    static unsigned cual, van, veces, antes;
    if (cual != s_frame) {
        cual = s_frame, antes = g_vkr_perf.live, van = 0;
    }
    static unsigned raf_van;
    const uint32_t rn = (uint32_t)g_st->draws - s_raf_base;
    const bool raf = raf_van < 30 && s_raf_ant < 300 && rn > RAFAGA / 2 && rn % 41 == 0 && !(p && !pk); /* v0.20.77: una muestra */
    if (!raf && (veces >= 3 || van >= 14 || g_vkr_perf.live - antes < 100 || (p && !pk))) {
        return;
    }
    if (raf) {
        if (!raf_van++) {
            vk_say("[VK] cuadro %u: más de %u dibujos de golpe; algunos:\n", (unsigned)s_frame, RAFAGA / 2);
        }
    } else if (!van) {
        vk_say("[VK] cuadro %u: muchos dibujos leen su propio destino; algunos seguidos:\n", (unsigned)s_frame);
    }
    const float *v = p ? (n <= 256 && vs_cpu(d, p, pk, n) ? s_tv : NULL) : d->verts;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (uint32_t i = 0; v && i < n; i++) {
        const float *o = v + (size_t)i * GPU_VERT_FLOATS;
        x0 = fminf(x0, o[0]), x1 = fmaxf(x1, o[0]), y0 = fminf(y0, o[1]), y1 = fmaxf(y1, o[1]);
    }
    char t[200];
    int k = 0;
    t[0] = 0;
    for (int i = 0; i < 4; i++) {
        const GpuTex *x = &d->tex[i];
        if (x->on && k < 150) {
            k += snprintf(t + k, sizeof t - (size_t)k, " t%d %08X f%02X %ux%u", i, x->addr, x->fmt, x->w, x->h);
        }
    }
    vk_say("[VK]   en %08X %dx%d prim %u, %u vértices, %.0f,%.0f a %.0f,%.0f, mezcla %d %X/%X, z %d%d, programa %016llX,%s\n", d->color_pa, d->w, d->h,
           d->prim, n, x0, y0, x1, y1, d->blend, d->sfac, d->dfac, d->dtest, d->dmask, (unsigned long long)d->vs_key, t);
    if (!raf) {
        veces += ++van == 14; /* y ya está, en este cuadro */
    }
}

/* v0.20.71: el NV2A pinta el punto donde empieza cada línea; aquí, en una esquina,
 * ninguna de las dos llega. El marco negro de la sombra de GTA: San Andreas quedaba
 * abierto en una, y ese punto, estirado, tapaba un pedazo entero del suelo. Deja st y
 * s_idx para dibujar esos puntos; 0: no hace falta. */
static uint32_t puntas(VkrDrawState *st, const GpuDraw *d, uint32_t nidx)
{
    if (st->topology != VKR_TOPO_LINES || (d->prim != 3 && d->prim != 4) || nidx > 128 || d->blend || d->stest || d->query) {
        return 0;
    }
    for (uint32_t i = 0; i < nidx / 2; i++) {
        s_idx[i] = s_idx[2 * i];
    }
    st->topology = VKR_TOPO_POINTS;
    st->point_size = 1.0f;
    st->point_params = 0;
    st->point_sprite = 0;
    return nidx / 2;
}

/* v0.20.75: dos efectos de cámara de GTA: San Andreas, hechos con la pantalla copiada, que
 * en una tele a 480 líneas casi no se notaban y aquí se ven como vapor o un reflejo
 * alrededor de la gente y de los árboles (g_gpu_sin_aire, aire_caliente en ajustes.txt):
 *   - el aire caliente (a mediodía, en Los Santos y en el desierto): 180 pedacitos de la
 *     imagen, corridos y a medio transparentar, encima de todo;
 *   - el suavizado: la misma imagen dos veces más, corrida 1,6 y 3,2 puntos, al 23 %.
 * El de la velocidad (corre mucho más la imagen) se queda. */
static bool aire_caliente(const GpuDraw *d)
{
    const GpuTex *t = &d->tex[0];
    if (!g_gpu_sin_aire || !s_ncopia || !d->blend || d->dtest || d->swz || d->sfac != 0x302 || d->dfac != 0x303 || !t->on || t->linear ||
        t->cube || !es_copia(t->addr, t->w, t->h)) {
        return false;
    }
    if (d->prim == 5) {
        return (d->vs_idx ? d->vs_nidx : d->nverts) >= 240;
    }
    const float *v = d->vs_pk ? d->vs_pk : d->vs_in; /* posición, color y coordenada, de 4 en 4 */
    const unsigned paso = d->vs_pk ? 12 : 64;
    if (d->vs_mask != 7 || d->vs_idx || d->nverts != 4 || (d->vs_pk && d->vs_pk_n != 4) || !v) {
        return false;
    }
    float ancho = 0, alto = 0;
    for (unsigned i = 0; i < 4; i++, v += paso) {
        if (fabsf(v[8] * (float)t->w - v[0]) > 5.0f || fabsf(v[9] * (float)t->h - v[1]) > 5.0f) {
            return false;
        }
        ancho = fmaxf(ancho, v[0]), alto = fmaxf(alto, v[1]);
    }
    return ancho >= (float)s_w && alto >= (float)s_h;
}

bool gvk_draw(const GpuDraw *d)
{
    if (!V || !g_ram || d->fmt < 4 || d->fmt > 8 || d->w <= 0 || d->h <= 0) {
        g_st->fallbacks++;
        return false;
    }
    bool vs = d->vs_in || d->vs_pk;
    const VsProg *p = vs ? vs_find(d->vs_key) : NULL;
    if (vs ? !p || p->idx < 0 || p->mask != d->vs_mask || !d->vs_consts : !d->verts) {
        g_st->fallbacks++;
        return false;
    }
    if (d->prim < 1 || d->prim > 10 || !(d->vs_pk ? d->vs_pk_n : d->nverts)) {
        return true;
    }
    s_epoch = d->epoch + (g_st->splits << 20);
    int w = d->w, h = d->swz ? d->swz_h : d->h;
    const GpuTex *t0 = &d->tex[0];
    if (d->swz && t0->on && t0->linear && !t0->cube && !d->b8 && !d->blend && s_w && w >= (int)s_w && h >= (int)s_h && is_main(t0->addr) &&
        !es_copia(d->color_pa, (uint32_t)w, (uint32_t)h)) {
        s_copia[s_ncopia % 8].pa = d->color_pa;
        s_copia[s_ncopia % 8].w = (uint32_t)w;
        s_copia[s_ncopia++ % 8].h = (uint32_t)h;
    }
    if (aire_caliente(d)) {
        g_st->aire++;
        return true;
    }
    if (!use_target(d->color_pa, d->pitch, d->swz, d->b8, w, h, d->zfmt ? d->zeta_pa : 0, d->zmax > 0 ? d->zmax : 16777215.0f)) {
        g_st->fallbacks++;
        return false;
    }
    int x0 = d->x0 < 0 ? 0 : d->x0, y0 = d->y0 < 0 ? 0 : d->y0;
    int x1 = d->x1 > w ? w : d->x1, y1 = d->y1 > h ? h : d->y1;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));

    VkrDrawState st;
    fill_state(&st, d);
    /* los índices primero: el dibujo con el programa en la GPU también los usa */
    unsigned prim = d->prim;
    uint32_t n = vs && d->vs_pk ? d->vs_pk_n : d->nverts, topo = 0, nidx;
    if (vs && d->vs_idx) {
        if (prim == 8 || prim == 9) {
            prim = 5; /* nv2a_sw ya los pasó a triángulos */
        }
        nidx = make_indices(prim, d->vs_nidx, &topo);
        for (uint32_t i = 0; i < nidx; i++) {
            s_idx[i] = d->vs_idx[s_idx[i]];
        }
    } else {
        nidx = make_indices(prim, n, &topo);
    }
    if (!nidx) {
        return true;
    }
    st.topology = topo;
    const float *verts = d->verts;
    if (vs) {
        const float *pk = d->vs_pk;
        if (!pk) { /* las 16 entradas de cada vértice: solo las que usa */
            uint32_t k = (uint32_t)__builtin_popcount(p->mask);
            if (!grow((void **)&s_pk, &s_pkn, n * (k ? k : 1), 16)) {
                return false;
            }
            float *o = s_pk;
            for (uint32_t i = 0; i < n; i++) {
                const float *in = d->vs_in + (size_t)i * 64;
                for (unsigned m = p->mask; m; m &= m - 1, o += 4) {
                    memcpy(o, in + __builtin_ctz(m) * 4, 16);
                }
                o += k ? 0 : 4;
            }
            pk = s_pk;
        }
        se_lee_log(d, p, pk, n);
        if (d->query) {
            vkr_zpass(V, 1);
        }
        int ok = vs_draw(d, p, &st, pk, n, nidx);
        if (d->query) {
            vkr_zpass(V, 0);
        }
        if (ok) {
            g_st->draws++;
            g_st->vs_draws++;
            uint32_t np = puntas(&st, d, nidx);
            if (np) {
                (void)vs_draw(d, p, &st, pk, n, np);
            }
            return true;
        }
        g_st->vs_wait++; /* su pipeline se está compilando */
        st.no_spec = vkr_vsh_pending(V); /* (si falló, no: ese se queda así) */
        if (st.no_spec && s_cpuv_ns > CPUV_TOPE_NS && n > CPUV_CHICO && !d->query) {
            g_st->vs_skip++;
            return true;
        }
        uint64_t t0 = ns_now();
        if (!vs_cpu(d, p, pk, n)) {
            return false;
        }
        s_cpuv_ns += ns_now() - t0;
        verts = s_tv;
    } else {
        se_lee_log(d, NULL, NULL, n);
    }
    if (!grow((void **)&s_v, &s_vn, n, sizeof(VkrVertex))) {
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        const float *s = verts + (size_t)i * GPU_VERT_FLOATS;
        VkrVertex *v = &s_v[i];
        memcpy(v->pos, s, 4 * sizeof(float));
        memcpy(v->d0, s + 4, 4 * sizeof(float));
        if (d->spec) {
            memcpy(v->d1, s + 8, 4 * sizeof(float));
            if (d->spec_a1) {
                v->d1[3] = 1.0f;
            }
        } else {
            memset(v->d1, 0, sizeof v->d1);
        }
        memcpy(v->tex, s + 12, 16 * sizeof(float));
        v->fog[0] = s[28];
        v->fog[1] = v->fog[2] = 0.0f;
        v->fog[3] = 1.0f;
    }
    if (d->query) {
        vkr_zpass(V, 1);
    }
    int ok = vkr_draw(V, s_v, n, s_idx, nidx, &st);
    uint32_t np = ok ? puntas(&st, d, nidx) : 0;
    if (np) {
        (void)vkr_draw(V, s_v, n, s_idx, np, &st);
    }
    if (d->query) {
        vkr_zpass(V, 0);
    }
    if (ok) {
        g_st->draws++;
    } else {
        g_st->fallbacks++;
    }
    return ok != 0;
}

/* ------------------------------------------------------------ borrados */

bool gvk_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask)
{
    if (!V || pitch < 4 || h <= 0) {
        return false;
    }
    gvk_query_poll(); /* de paso, varias veces por cuadro */
    bool swz = (mask & 0x10u) != 0;
    if (swz) {
        h = 1 << ((mask >> 8) & 0xF);
    }
    const unsigned b8k = mask >> 5 & 7; /* v0.20.39: de 8 bits (y de 16) */
    mask &= 0xF;
    int w = (int)(pitch / 4);
    if (swz) {
        w = (int)pitch / 4;
    }
    if (!use_target(pa, pitch, swz, b8k, w, h, 0, s_zmax > 0 ? s_zmax : 16777215.0f)) {
        return false;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    float rgba[4] = {b8(argb, 16), b8(argb, 8), b8(argb, 0), b8(argb, 24)};
    if (mask == 0xF) {
        vkr_clear(V, rgba, 0, 0.0f);
    } else if (mask) {
        /* solo algunos canales: un rectángulo con esa máscara */
        VkrDrawState st;
        VkrVertex q[4];
        static const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        memset(&st, 0, sizeof st);
        memset(q, 0, sizeof q);
        st.depth_func = 0x207;
        st.write_mask = ((mask & 4) ? 1u : 0u) | ((mask & 2) ? 2u : 0u) | ((mask & 1) ? 4u : 0u) | ((mask & 8) ? 8u : 0u);
        st.topology = VKR_TOPO_TRIANGLES;
        st.point_size = 1.0f;
        for (int k = 0; k < 4; k++) {
            st.u.tex_scale[k][0] = st.u.tex_scale[k][1] = 1.0f;
            st.addr_u[k] = st.addr_v[k] = 3;
        }
        float xs[4] = {(float)x0, (float)x1, (float)x1, (float)x0}, ys[4] = {(float)y0, (float)y0, (float)y1, (float)y1};
        for (int i = 0; i < 4; i++) {
            q[i].pos[0] = xs[i];
            q[i].pos[1] = ys[i];
            q[i].pos[3] = 1.0f;
            memcpy(q[i].d0, rgba, sizeof rgba);
            q[i].fog[3] = 1.0f;
        }
        vkr_draw(V, q, 4, idx, 6, &st);
    }
    g_st->clears_c++;
    return true;
}

bool gvk_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d)
{
    (void)zpitch;
    if (!V || h <= 0 || !zfmt) {
        return false;
    }
    /* v0.20.50: con su superficie de color. Se borraba la del último dibujo: si el
     * juego cambia de destino y lo primero que hace es borrar solo la profundidad
     * (Burnout Revenge, después de los reflejos de 128x128), se borraba otra, chica,
     * y la de la escena nunca. Quedaba lo más cercano que se dibujó alguna vez: el
     * carro encima de la cámara al empezar la carrera, y nada de la pista. */
    if (!d || d->w <= 0 || !use_target(d->pa, d->pitch, d->swz, d->b8, d->w, d->h, pa, zfmt == 1 ? 65535.0f : 16777215.0f)) {
        if (!vkr_use_zeta(V, pa)) { /* sobre el destino actual, con este Z */
            return false;
        }
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 <= x0 || y1 <= y0) {
        return true;
    }
    vkr_set_scissor(V, (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    float dz = zfmt == 2 ? (float)(value >> 8) / 16777215.0f : (float)(value & 0xFFFF) / 65535.0f;
    vkr_clear_ds(V, (flags & 1) != 0, dz, (flags & 2) != 0 && zfmt == 2, value & 0xFF);
    g_st->clears_z++;
    return true;
}

/* ------------------------------------------------------------ a la RAM */

static void read_main(uint32_t pa, uint32_t turno)
{
    vkr_offscreen_done(V); /* v0.20.48: con otra superficie puesta, las medidas eran las de esa, y si era más chica se escribía fuera de s_pix */
    uint32_t w = vkr_width(V), h = vkr_height(V);
    size_t n = (size_t)w * h * 4;
    if (!w || !h) {
        return;
    }
    collect();
    if (n > s_pix_n) {
        free(s_pix);
        s_pix = (uint8_t *)malloc(n);
        s_pix_n = s_pix ? n : 0;
        if (!s_pix) {
            return;
        }
    }
    vkr_set_hold(V, 1); /* leerlo no es mostrarlo */
    int ok = vkr_read_back(V, s_pix);
    vkr_set_hold(V, 0);
    if (!ok) {
        return;
    }
    g_st->flushes++;
    to_ram(pa, s_pitch, s_b16, s_pix, turno);
}

/* v0.20.77: de casi nada a miles de dibujos por cuadro: el juego prepara sus materiales
 * dibujándolos todos. Doom 3, al pulsar Start y en cada nivel: 11000 dibujos en cuatro
 * cuadros, encimados, que a 1080p eran 3 segundos de gráfica. Los que siguen al primero
 * van a la resolución del Xbox, 7 veces menos puntos, hasta que se calma o pasan 4 s. */
static void rafaga(void)
{
    const uint32_t d = (uint32_t)g_st->draws, n = d - s_raf_base;
    s_raf_base = d;
    if (!s_raf_t && n > RAFAGA && s_raf_ant < 300 && s_frame - s_raf_fin >= RAFAGA_CADA) {
        s_raf_t = ns_now();
        vk_say("[VK] cuadro %u: %u dibujos de golpe: por un rato, a 640x480\n", (unsigned)s_frame, n);
    } else if (s_raf_t && (n < 1000 || ns_now() - s_raf_t > 4000000000ull)) {
        s_raf_t = 0;
        s_raf_fin = s_frame;
    }
    s_raf_ant = n;
}

/* Entre cuadros: la resolución y el tamaño de la ventana (rehace el destino, con lo que tenía). */
static void cambia_medida(void)
{
    float sx, sy;
    res_escala(s_raf_t ? 0 : (int)s_want_paso, s_fill, &sx, &sy);
    if (a_w == s_win_w && a_h == s_win_h && a_sx == sx && a_sy == sy) {
        return;
    }
    a_w = s_win_w, a_h = s_win_h, a_sx = sx, a_sy = sy;
    collect();
    uint64_t t0 = ns_now();
    if (vkr_set_display_xy(V, a_w, a_h, sx, sy)) {
        vk_say("[VK] se dibuja a %.0fx%.0f, ventana %ux%u (%.1f ms)\n", 640 * sx, 480 * sy, a_w, a_h, (double)(ns_now() - t0) / 1e6);
    }
}

/* El cuadro terminado, a la ventana; el anterior, a la RAM. */
static void show_main(uint32_t pa, uint32_t turno)
{
    vkr_set_present_fill(V, s_fill);
    int slot = vkr_flip_submit(V);
    collect();
    if (slot < 0) {
        return;
    }
    s_pend = slot;
    s_pend_pa = pa;
    s_pend_pitch = s_pitch;
    s_pend_b16 = s_b16;
    s_pend_turno = turno;
    s_pend_bytes = s_pitch * s_h;
    s_pend_h = marca_hash(pa, s_pend_bytes);
    if (!vkr_presenting(V)) {
        return;
    }
    if (!s_live) {
        s_live = 1;
        vk_say("[VK] pantalla directa\n");
    }
    /* entre cuadros: la escala y el tamaño de la ventana (rehace el destino) */
    rafaga();
    cambia_medida();
    vkr_set_aniso(V, s_detalle); /* v0.20.56 */
    {
        static const float f[3][4] = {{0, 0, 0, 0}, {0.4f, 0, 0.12f, 0.75f}, {0.75f, 0, 0.28f, 1.0f}}; /* nitidez, nada, color, bordes */
        vkr_set_filter(V, f[s_filtro < 3 ? s_filtro : 1]);
    }
}

void gvk_flush_surface(uint32_t pa)
{
    modo_nuevo();
    if (V && is_front(pa) && s_w) {
        read_main(pa, gpu_ram_turno()); /* lo está esperando */
    }
}

void gvk_flush_surface_async(uint32_t pa, uint32_t turno)
{
    if (!V) {
        return;
    }
    modo_nuevo();
    if (!is_front(pa)) {
        note_front(pa); /* desde el cuadro siguiente se dibuja en el principal */
        return;
    }
    if (s_w) {
        if (s_allow && !s_lost) {
            show_main(pa, turno);
        } else {
            read_main(pa, turno);
#ifndef __SWITCH__
            rafaga();
            cambia_medida(); /* pruebas en la PC (tools/replay.c, PASO) */
#endif
        }
    }
}

/* v0.22.4: un informe listo: a la RAM, como el NV2A (hora, cuenta y al final
 * la marca de hecho; mientras, D3D lo ve pendiente y usa el anterior) */
static uint64_t s_rep_t[256]; /* cuándo se pidió cada uno (por su dirección) */
static uint32_t s_rep_turno[256];
static void report_write(uint32_t pa, uint64_t stamp, uint32_t count)
{
    const uint32_t turno = s_rep_turno[(pa >> 4) & 255];
    uint64_t dt = ns_now() - s_rep_t[(pa >> 4) & 255];
    g_st->zp_reports++;
    g_st->zp_zero += count == 0;
    g_st->zp_blind += count == 0x10000;
    g_st->zp_ns += dt;
    pa &= g_ram_size - 1;
    if (!g_ram || pa + 16 > g_ram_size) {
        return;
    }
    if (!gpu_ram_entra(pa, 16, turno)) {
        return;
    }
    uint8_t *p = g_ram + pa;
    memcpy(p, &stamp, 8);
    memcpy(p + 8, &count, 4);
    __atomic_store_n((uint32_t *)(void *)(p + 12), 0u, __ATOMIC_RELEASE);
    gpu_ram_sale();
}

void gvk_query_reset(void)
{
    if (V) {
        vkr_zpass(V, 2);
    }
}

bool gvk_query_report(uint32_t pa, uint64_t stamp, uint32_t turno)
{
    s_rep_t[(pa >> 4) & 255] = ns_now();
    s_rep_turno[(pa >> 4) & 255] = turno;
    if (!V || !vkr_zpass_report(V, pa, stamp)) {
        report_write(pa, stamp, 0x10000); /* sin dónde anotarla: visible */
    }
    return true;
}

/* v0.22.7: Halo 2 lee cada prueba justo dos cuadros después, y si no está lista
 * la tira: hay que escribirla apenas la gráfica termina su cuadro. Hasta ahora
 * se miraba solo al final del cuadro siguiente, y llegaba tarde: las luces de
 * la prueba de la mirada (y los destellos) nunca brillaban. */
void gvk_query_poll(void)
{
    if (V) {
        vkr_zpass_poll(V, report_write);
    }
}

/* todo lo que se recordaba de la gráfica que ya no está */
static void forget_all(void)
{
    s_w = s_h = s_pitch = 0;
    s_zmax = 0;
    s_off_pa = s_off_frame = 0;
    a_w = a_h = 0;
    for (unsigned i = 0; i < 512; i++) {
        s_marca[i].lost = s_marca[i].bytes != 0;
    }
    memset(s_memo, 0, sizeof s_memo);
    memset(&s_self, 0, sizeof s_self);
    s_vsc_gen++;
}

/* v0.20.22: lo que tarda la gráfica misma y en qué se va el tiempo de su hilo
 * (contadores de vkr.c, sin candado: es para mirar). */
void gvk_perf_text(char *out, size_t n)
{
    static VkrPerf p;
    static uint64_t p_t;
    static unsigned p_frame, p_draws, p_splits;
    VkrPerf a = g_vkr_perf;
    g_vkr_perf.gpu_max_us = 0;
    uint64_t t = ns_now();
    unsigned f = s_frame - p_frame, d = g_st->draws - p_draws, s = g_st->splits - p_splits;
    double dt = p_t ? (double)(t - p_t) : 0, fr = f ? f : 1;
    if (dt > 0 && a.gpu_n != p.gpu_n) {
        snprintf(out, n, "La gráfica: %.1f ms por cuadro (el peor %.1f) · su hilo: esperándola %.0f%%, mandándole %.0f%%, pantalla %.0f%% · "
                         "por cuadro: %.0f dibujos, %.1f pases, %.1f cambios de uso, %.1f copias de lo dibujado (y %u leídas sin copiar) · %u partes de más · %u dibujos con el pipeline sin hacer (%u dejados para después)",
                 (double)(a.gpu_ns - p.gpu_ns) / 1e6 / (a.gpu_n - p.gpu_n), a.gpu_max_us / 1e3, 100.0 * (double)(a.wait_ns - p.wait_ns) / dt,
                 100.0 * (double)(a.submit_ns - p.submit_ns) / dt, 100.0 * (double)(a.screen_ns - p.screen_ns) / dt, d / fr,
                 (a.passes - p.passes) / fr, (a.barriers - p.barriers) / fr, (a.copies - p.copies) / fr, a.live - p.live, s, a.interp - p.interp, a.dejados - p.dejados);
    }
    p = a, p_t = t, p_frame = s_frame, p_draws = g_st->draws, p_splits = g_st->splits;
}

void gvk_end_frame(void)
{
    const char *e = getenv("XBOXNX_VK_CAERSE"); /* pruebas: se cae en ese cuadro */
    if (V && e && (unsigned)atoi(e) == s_frame) {
        vkr_test_lose();
    }
    if (V && vkr_lost()) {
        revive();
    }
    s_frame++;
    s_cpuv_ns = 0;
    gvk_query_poll();
    if (V && hd_modo_actual()) { /* v0.20.74 */
        hd_cuadro();
    }
}

uint32_t gvk_query_collect(void)
{
    return 0x10000; /* al momento no se sabe: visible (las de verdad, gvk_query_report) */
}

void gvk_reset(void)
{
    if (V) {
        collect();
        vkr_tex_purge(V);
        vkr_offscreen_done(V);
        s_ncopia = 0;
        memset(s_copia, 0, sizeof s_copia);
        vkr_offscreen_forget(V, 0xFFFFFFFFu); /* v0.20.51: ni lo que dibujó en sus superficies: esa memoria ya es de otra cosa */
    }
    memset(s_marca, 0, sizeof s_marca);
    s_off_pa = 0, s_off_frame = 0;
    /* v0.20.48: nada de la pantalla del juego anterior */
    __atomic_store_n(&s_modo_nuevo, 0, __ATOMIC_RELEASE);
    s_nfront = 0;
    s_w = s_h = s_disp_w = s_exacta = 0;
    memset(s_memo, 0, sizeof s_memo);
}

#endif /* XBOXNX_VULKAN */
