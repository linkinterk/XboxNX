/* XboxNX — etapa 4c: el dibujo del NV2A con OpenGL (ver gpu.h). */
#include "gpu.h"
#include "gpu_vk.h"
#include <stdio.h>

/* v0.20.57: ver gpu.h */
#include <pthread.h>
#define RT_PAG 4096u
#define RT_N (0x4000000u / RT_PAG)
static uint32_t rt_pag[RT_N]; /* en qué turno se soltó cada página, la última vez */
static uint32_t rt_turno;
static unsigned rt_tarde;
static pthread_mutex_t rt_mx = PTHREAD_MUTEX_INITIALIZER;
uint32_t gpu_ram_turno(void) { return __atomic_load_n(&rt_turno, __ATOMIC_ACQUIRE); }
void gpu_ram_suelta(uint32_t pa, uint32_t len)
{
    pthread_mutex_lock(&rt_mx);
    const uint32_t t = __atomic_add_fetch(&rt_turno, 1, __ATOMIC_ACQ_REL);
    const uint64_t fin = (uint64_t)pa + len;
    for (uint32_t p = pa / RT_PAG; p < RT_N && (uint64_t)p * RT_PAG < fin; p++) {
        rt_pag[p] = t;
    }
    pthread_mutex_unlock(&rt_mx);
}
bool gpu_ram_entra(uint32_t pa, uint32_t len, uint32_t turno)
{
    pthread_mutex_lock(&rt_mx);
    const uint64_t fin = (uint64_t)pa + len;
    for (uint32_t p = pa / RT_PAG; p < RT_N && (uint64_t)p * RT_PAG < fin; p++) {
        if ((int32_t)(rt_pag[p] - turno) > 0) {
            rt_tarde++;
            pthread_mutex_unlock(&rt_mx);
            return false;
        }
    }
    return true;
}
void gpu_ram_sale(void) { pthread_mutex_unlock(&rt_mx); }
unsigned gpu_ram_tarde(void)
{
#if defined(XBOXNX_VULKAN) && !defined(XBOXNX_NO_GL)
    return __atomic_load_n(&rt_tarde, __ATOMIC_RELAXED) + gvk_pisado();
#else
    return __atomic_load_n(&rt_tarde, __ATOMIC_RELAXED);
#endif
}

#ifndef XBOXNX_NO_GL /* las pruebas en la PC compilan sin GL: ver el final */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "gl_min.h"
#include "prof.h"

#ifdef __SWITCH__
#include <switch.h>
#else
#include <pthread.h>
#endif

/* Etapa 5: con la GPU en su propio hilo, las zonas de ese hilo van a otra
 * variable (g_zone es la del hilo principal: la que mira el muestreo). */
static volatile int g_zone_gpu;
static __thread bool t_gpu_thread;
static inline volatile int *zone_ptr(void) { return t_gpu_thread ? &g_zone_gpu : &g_zone; }
#define g_zone (*zone_ptr())

/* Qué vertex shaders tiene listos el hilo de la GPU, para que el hilo
 * principal decida sin preguntarle (0 no, 1 pedido, 2 listo, 3 no compila).
 * La escribe el hilo de la GPU (y el principal al pedir); se lee sin candado. */
#define VT_N 8192
static struct {
    uint64_t key;
    int st;
} VT[VT_N];
static int g_vt_lock;

static int vt_get(uint64_t key)
{
    for (unsigned i = (unsigned)(key >> 1) & (VT_N - 1), n = 0; n < 64; n++, i = (i + 1) & (VT_N - 1)) {
        uint64_t k = __atomic_load_n(&VT[i].key, __ATOMIC_ACQUIRE);
        if (k == key) {
            return __atomic_load_n(&VT[i].st, __ATOMIC_ACQUIRE);
        }
        if (!k) {
            return 0;
        }
    }
    return 0;
}

static void vt_set(uint64_t key, int st)
{
    if (!key) {
        return;
    }
    while (__atomic_exchange_n(&g_vt_lock, 1, __ATOMIC_ACQUIRE)) {
    }
    for (unsigned i = (unsigned)(key >> 1) & (VT_N - 1), n = 0; n < 64; n++, i = (i + 1) & (VT_N - 1)) {
        uint64_t k = VT[i].key;
        if (k == key || !k) {
            __atomic_store_n(&VT[i].st, st, __ATOMIC_RELEASE);
            if (!k) {
                __atomic_store_n(&VT[i].key, key, __ATOMIC_RELEASE);
            }
            break;
        }
    }
    __atomic_store_n(&g_vt_lock, 0, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------ cargador */

#define GL_DEF(name, ret, args) ret(*name) args;
GL_FUNCS(GL_DEF)
#undef GL_DEF

int gl_load(void *(*getproc)(const char *), const char **missing)
{
#define GL_GET(name, ret, args)                     \
    *(void **)&name = getproc(#name);               \
    if (!name) {                                    \
        *missing = #name;                           \
        return 0;                                   \
    }
    GL_FUNCS(GL_GET)
#undef GL_GET
    return 1;
}

static void *egl_proc(const char *n) { return (void *)eglGetProcAddress(n); }

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* Opcionales: los binarios de los programas (la caché de shaders en la SD). */
static void (*p_glGetProgramBinary)(GLuint, GLsizei, GLsizei *, GLenum *, void *);
static void (*p_glProgramBinary)(GLuint, GLenum, const void *, GLsizei);
static void (*p_glProgramParameteri)(GLuint, GLenum, GLint);
static void (*p_glGetIntegerv)(GLenum, GLint *);
/* v0.18.70, opcionales (si falta alguna, esa mejora no se usa): mipmaps y
 * anisotropía, esténcil y desplazamiento de profundidad */
static void (*p_glGenerateMipmap)(GLenum);
static void (*p_glTexParameterf)(GLenum, GLenum, GLfloat);
static const GLubyte *(*p_glGetStringi)(GLenum, GLuint);
static void (*p_glGetFloatv)(GLenum, GLfloat *);
static void (*p_glStencilFunc)(GLenum, GLint, GLuint);
static void (*p_glStencilOp)(GLenum, GLenum, GLenum);
static void (*p_glStencilMask)(GLuint);
static void (*p_glPolygonOffset)(GLfloat, GLfloat);
/* Opcionales (GL 4.1): programas por etapa. El fragment shader (los combiners
 * interpretados, grande) se compila UNA vez y cada vertex program del juego
 * es un programa aparte que se junta con él en un "pipeline". Sin esto, cada
 * vertex program nuevo recompilaba también el fragment shader entero: 0,6 s
 * por programa en la Switch (el juego se congelaba al entrar a un nivel). */
static void (*p_glGenProgramPipelines)(GLsizei, GLuint *);
static void (*p_glDeleteProgramPipelines)(GLsizei, const GLuint *);
static void (*p_glBindProgramPipeline)(GLuint);
static void (*p_glUseProgramStages)(GLuint, GLbitfield, GLuint);
static void (*p_glProgramUniform1i)(GLuint, GLint, GLint);
static void (*p_glProgramUniform1ui)(GLuint, GLint, GLuint);
static void (*p_glProgramUniform1f)(GLuint, GLint, GLfloat);
static void (*p_glProgramUniform1iv)(GLuint, GLint, GLsizei, const GLint *);
static void (*p_glProgramUniform1uiv)(GLuint, GLint, GLsizei, const GLuint *);
static void (*p_glProgramUniform2fv)(GLuint, GLint, GLsizei, const GLfloat *);
static void (*p_glProgramUniform4fv)(GLuint, GLint, GLsizei, const GLfloat *);
/* Opcionales (GL 4.3): leer el cuadro terminado con un compute shader. */
static void (*p_glDispatchCompute)(GLuint, GLuint, GLuint);
static void (*p_glMemoryBarrier)(GLbitfield);
static void (*p_glBindBufferBase)(GLenum, GLuint, GLuint);
#define GL_COMPUTE_SHADER 0x91B9
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_BUFFER_UPDATE_BARRIER_BIT 0x00000200
#define GL_PROGRAM_SEPARABLE 0x8258
#define GL_VERTEX_SHADER_BIT 0x00000001
#define GL_FRAGMENT_SHADER_BIT 0x00000002
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 1099511628211ull;
    }
    return h;
}


#define GL_RGB8 0x8051

/* ------------------------------------------------------------ estado */

#define MAX_SURF 48 /* v0.18.68: antes 24 (Halo 2 echaba superficies y las leía a la RAM esperando) */
#define MAX_ZETA 16
#define MAX_FBO 64
#define MAX_TEX 384
#define RING_SIZE (16u << 20) /* el anillo de los vértices (vbo2) */
#define IRING_SIZE (4u << 20) /* el de los índices */

static uint32_t g_flip_turno; /* v0.20.57: el turno del último cuadro terminado (lo dibujado después es de ahí en adelante) */
typedef struct Surf {
    uint32_t pa, pitch;
    int w, h;
    unsigned fmt;
    GLuint tex, fbo;   /* fbo: solo color (para leerla) */
    bool dirty;        /* la GPU tiene datos que la RAM no */
    uint32_t turno;    /* v0.20.57: ver gpu_ram_entra */
    unsigned used;     /* cuadro en que se usó */
    uint8_t params;    /* filtro y repetición puestos al usarla de textura (1 + clave) */
    bool swz;          /* v0.18.65: en la RAM va con swizzle (en la GPU, textura normal) */
    bool alias;        /* v0.18.70: hay otra superficie en la misma dirección (otro tamaño o tipo) */
    uint32_t seq;      /* v0.18.70: cuándo se dibujó en ella por última vez (la más nueva manda) */
} Surf;

static uint32_t g_surf_seq;

/* v0.18.76: cuánto tarda el chip de la GPU (no el hilo) con cada destino,
 * con marcas de tiempo de la GPU (GL_TIMESTAMP) cada vez que cambia el
 * destino. Lo de "leer cuadros" del resumen era casi todo esperar a la GPU:
 * esto dice en qué se va ese tiempo. */
#define GL_TIMESTAMP_ 0x8E28
#define GL_QUERY_RESULT_AVAILABLE_ 0x8867
static void (*p_glQueryCounter)(GLuint, GLenum);
static void (*p_glGetQueryObjectui64v)(GLuint, GLenum, uint64_t *);
#define GP_N 1024
#define GP_TOP 24
enum { GP_DRAW = 0, GP_SWZ = 1, GP_READ = 2, GP_IDLE = 3 };
static struct {
    bool on;
    GLuint q[GP_N];
    uint32_t pa[GP_N], wh[GP_N];
    uint8_t kind[GP_N];
    unsigned head, tail; /* marcas puestas [tail, head) */
    bool have_tail;
    uint64_t ts_tail;
    uint32_t cur_pa, cur_wh;
    int cur_kind;
    bool marked; /* este cuadro tuvo trabajo */
    struct { uint32_t pa, wh; uint8_t kind; uint64_t ns; } top[GP_TOP];
    uint64_t busy_ns, idle_ns, frames;
    char text[480];
    int want; /* 1 la interfaz pide, 2 listo en text */
} GP;

static void gp_mark(uint32_t pa, int w, int h, int kind)
{
    if (!GP.on) {
        return;
    }
    uint32_t wh = (uint32_t)w << 16 | (uint32_t)(h & 0xFFFF);
    if (kind == GP.cur_kind && pa == GP.cur_pa && wh == GP.cur_wh) {
        return;
    }
    if (GP.head - GP.tail >= GP_N) {
        return; /* la GPU va muy atrasada: no se mide este cambio */
    }
    unsigned k = GP.head % GP_N;
    p_glQueryCounter(GP.q[k], GL_TIMESTAMP_);
    GP.pa[k] = pa, GP.wh[k] = wh, GP.kind[k] = (uint8_t)kind;
    GP.head++;
    GP.cur_pa = pa, GP.cur_wh = wh, GP.cur_kind = kind;
    if (kind != GP_IDLE) {
        GP.marked = true;
    }
}

static void gp_add(uint32_t pa, uint32_t wh, uint8_t kind, uint64_t ns)
{
    if (kind == GP_IDLE) {
        GP.idle_ns += ns;
        return;
    }
    GP.busy_ns += ns;
    int lo = 0;
    for (int i = 0; i < GP_TOP; i++) {
        if (GP.top[i].ns && GP.top[i].pa == pa && GP.top[i].wh == wh && GP.top[i].kind == kind) {
            GP.top[i].ns += ns;
            return;
        }
        if (GP.top[i].ns < GP.top[lo].ns) {
            lo = i;
        }
    }
    GP.top[lo].pa = pa, GP.top[lo].wh = wh, GP.top[lo].kind = kind, GP.top[lo].ns = ns;
}

/* Al final de cada cuadro: la marca de fin, y lo que la GPU ya terminó. */
static void gp_frame(void)
{
    if (!GP.on) {
        return;
    }
    if (GP.marked) {
        GP.frames++;
        GP.marked = false;
    }
    gp_mark(0, 0, 0, GP_IDLE);
    while (GP.head - GP.tail >= 2) {
        unsigned a = GP.tail % GP_N, b = (GP.tail + 1) % GP_N;
        GLuint avail = 0;
        glGetQueryObjectuiv(GP.q[b], GL_QUERY_RESULT_AVAILABLE_, &avail);
        if (!avail) {
            break;
        }
        if (!GP.have_tail) {
            p_glGetQueryObjectui64v(GP.q[a], GL_QUERY_RESULT, &GP.ts_tail);
        }
        uint64_t t1 = 0;
        p_glGetQueryObjectui64v(GP.q[b], GL_QUERY_RESULT, &t1);
        if (t1 > GP.ts_tail && t1 - GP.ts_tail < 2000000000ull) {
            gp_add(GP.pa[a], GP.wh[a], GP.kind[a], t1 - GP.ts_tail);
        }
        GP.ts_tail = t1;
        GP.have_tail = true;
        GP.tail++;
    }
    if (__atomic_load_n(&GP.want, __ATOMIC_ACQUIRE) == 1) {
        char *o = GP.text;
        size_t n = sizeof(GP.text), u = 0;
        double fr = GP.frames ? (double)GP.frames : 1.0;
        uint64_t all = GP.busy_ns + GP.idle_ns;
        u += (size_t)snprintf(o + u, n - u, "chip de la GPU: %.1f ms por cuadro dibujado, ocupado %.0f%%",
                              GP.busy_ns / 1e6 / fr, all ? 100.0 * (double)GP.busy_ns / (double)all : 0.0);
        for (int r = 0; r < 6 && u < n; r++) {
            int best = -1;
            for (int i = 0; i < GP_TOP; i++) {
                if (GP.top[i].ns && (best < 0 || GP.top[i].ns > GP.top[best].ns)) {
                    best = i;
                }
            }
            if (best < 0) {
                break;
            }
            u += (size_t)snprintf(o + u, n - u, " · %s%08X %ux%u%s %.1f ms", GP.top[best].kind == GP_READ ? "leer " : "",
                                  GP.top[best].pa, GP.top[best].wh >> 16, GP.top[best].wh & 0xFFFF,
                                  GP.top[best].kind == GP_SWZ ? " swizzle" : "", GP.top[best].ns / 1e6 / fr);
            GP.top[best].ns = 0;
        }
        memset(GP.top, 0, sizeof(GP.top));
        GP.busy_ns = GP.idle_ns = GP.frames = 0;
        __atomic_store_n(&GP.want, 2, __ATOMIC_RELEASE);
    }
}

/* Para el resumen: el texto de la ventana anterior (vacío la primera vez). */
void gpu_prof_text(char *out, size_t n)
{
    out[0] = 0;
    int w = __atomic_load_n(&GP.want, __ATOMIC_ACQUIRE);
    if (w == 2) {
        snprintf(out, n, "%s", GP.text);
    }
    if (w != 1) {
        __atomic_store_n(&GP.want, 1, __ATOMIC_RELEASE);
    }
}

/* v0.18.65: swizzle de las superficies (como las texturas del NV2A: los
 * bits de x e y intercalados; el lado mayor pone los que sobran arriba). */
static struct {
    uint32_t *x, *y;
    int w, h;
} g_sz;

static bool sz_tables(int w, int h)
{
    if (g_sz.x && g_sz.w == w && g_sz.h == h) {
        return true;
    }
    free(g_sz.x);
    free(g_sz.y);
    g_sz.x = malloc((size_t)w * 4);
    g_sz.y = malloc((size_t)h * 4);
    if (!g_sz.x || !g_sz.y) {
        free(g_sz.x);
        free(g_sz.y);
        g_sz.x = g_sz.y = NULL;
        return false;
    }
    g_sz.w = w, g_sz.h = h;
    uint32_t mx = 0, my = 0;
    for (uint32_t i = 1, bit = 1; i < (uint32_t)w || i < (uint32_t)h; i <<= 1) {
        if (i < (uint32_t)w) {
            mx |= bit;
            bit <<= 1;
        }
        if (i < (uint32_t)h) {
            my |= bit;
            bit <<= 1;
        }
    }
    for (int x = 0; x < w; x++) {
        uint32_t r = 0;
        for (uint32_t b = 1, sh = 0; b <= mx; b <<= 1) {
            if (mx & b) {
                r |= (((uint32_t)x >> sh++) & 1) ? b : 0;
            }
        }
        g_sz.x[x] = r;
    }
    for (int y = 0; y < h; y++) {
        uint32_t r = 0;
        for (uint32_t b = 1, sh = 0; b <= my; b <<= 1) {
            if (my & b) {
                r |= (((uint32_t)y >> sh++) & 1) ? b : 0;
            }
        }
        g_sz.y[y] = r;
    }
    return true;
}

/* lineal (w x h, 4 bytes) <-> swizzle; to_swz: de lin a swz */
static bool sz_copy(uint32_t *swz, uint32_t *lin, int w, int h, bool to_swz)
{
    if (!sz_tables(w, h)) {
        return false;
    }
    for (int y = 0; y < h; y++) {
        uint32_t ym = g_sz.y[y];
        uint32_t *row = lin + (size_t)y * (size_t)w;
        if (to_swz) {
            for (int x = 0; x < w; x++) {
                swz[g_sz.x[x] | ym] = row[x];
            }
        } else {
            for (int x = 0; x < w; x++) {
                row[x] = swz[g_sz.x[x] | ym];
            }
        }
    }
    return true;
}

static uint32_t *g_sz_tmp; /* lo lineal de una superficie con swizzle */
static size_t g_sz_cap;

static uint32_t *sz_tmp(size_t bytes)
{
    if (bytes > g_sz_cap) {
        uint32_t *n = realloc(g_sz_tmp, bytes);
        if (!n) {
            return NULL;
        }
        g_sz_tmp = n;
        g_sz_cap = bytes;
    }
    return g_sz_tmp;
}

typedef struct Zeta {
    uint32_t pa, zpitch;
    int w, h;
    GLuint rb;
    unsigned used;
    bool pend;        /* borrarlo al ponerle su primer FBO */
    double pend_z;
    int pend_s;
} Zeta;

typedef struct Fbo {
    int surf, zeta;    /* índices; zeta -1 sin Z */
    GLuint fbo;
} Fbo;

typedef struct TexEnt {
    uint32_t addr, fmt, w, h;
    bool cube;
    uint64_t hash;
    GLuint tex;
    unsigned checked, used;
    bool valid;
    bool mips;       /* v0.18.70: ya tiene sus niveles reducidos (glGenerateMipmap) */
    uint8_t dyn;     /* v0.18.74: veces que cambió poco después de subirla (videos, efectos) */
    unsigned up_frame; /* el cuadro en que se subió */
    uint16_t params; /* filtro y repetición puestos (1 + clave; 0: ninguno) */
} TexEnt;

/* v0.18.70: la anisotropía que da el driver (1: ninguna) */
static float g_aniso_max = 1.0f;
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

/* Un programa de GL: el de siempre (vértices ya transformados por la CPU) o
 * uno por cada vertex program del juego (4c, el vertex shader en el GPU).
 * Cada uno guarda sus uniforms (los valores son de cada programa). */
#define U_SLOTS 20
#define MAX_PROG 192
typedef struct Prog {
    GLuint prog;
    GLuint pipe;    /* por etapas: el pipeline (este vertex shader + el fragment shader común) */
    uint64_t key;   /* el hash del vertex program (0: el de siempre) */
    bool bad;       /* no compiló: lo hace la CPU */
    unsigned used;
    GLint u_fogp, u_fc, u_misc;
    GLint u_vp, u_tmode, u_tcube, u_tscale, u_cctl, u_fcw0, u_fcw1, u_icw, u_ocw, u_aicw, u_aocw, u_f0, u_f1, u_fog,
        u_atest, u_afunc, u_aref, u_s2d[4], u_scb[4], u_c;
    uint8_t ulen[U_SLOTS];
    uint8_t u[U_SLOTS][128];
    float c[192 * 4];
    bool c_ok;
    int c_n;        /* cuántas constantes c[] tiene de verdad el programa (el driver recorta las que no usa) */
    bool c_seq;     /* sus posiciones son seguidas (u_c + k) */
} Prog;

static struct {
    bool ready, on;
    EGLDisplay dpy;
    EGLSurface win;
    EGLContext ctx;
    char info[160];
    uint8_t *ram;
    uint32_t ram_size;
    GLuint vao, vbo, ibo;
    GLuint ui_prog, ui_tex, ui_vao;
    int ui_w, ui_h;
    Prog progs[MAX_PROG]; /* [0]: el de siempre */
    uint8_t pfast[256];   /* clave -> ranura probable (prog_find) */
    bool sso;             /* programas por etapa (GL 4.1) */
    Prog fsp;             /* por etapas: el fragment shader común y sus uniforms */
    unsigned link_frame;  /* el cuadro de los últimos programas compilados... */
    uint64_t link_ns;     /* ...y cuánto llevan (para repartir los nuevos entre cuadros) */
    bool bin_ok;          /* el driver da binarios de programas (caché en la SD) */
    uint64_t drv_hash;    /* el hash del driver y del fragment shader (parte de la clave) */
    /* el vertex shader en el GPU: sus entradas empaquetadas */
    GLuint vao2, vbo2;
    uint16_t vao2_mask;
    size_t ring_pos;      /* etapa 5: vbo2 es un anillo; se escribe sin sincronizar */
    GLuint iring;         /* y otro para los índices */
    size_t iring_pos;
    GLint draw_first;     /* el primer vértice de este dibujo en el anillo */
    GLuint qibo[2];       /* índices fijos de quads y de tiras de quads */
    uint32_t qibo_n[2];   /* para cuántos vértices alcanzan */
    float *vsbuf;
    size_t vsbuf_n;
    Surf surf[MAX_SURF];
    Zeta zeta[MAX_ZETA];
    Fbo fbo[MAX_FBO];
    TexEnt tex[MAX_TEX];
    unsigned frame;
    uint32_t *scratch;  /* decodificar texturas */
    size_t scratch_n;
    uint32_t *idx;
    size_t idx_n;
    GpuStats st;
} G;

const GpuStats *gpu_stats(void) { return &G.st; }
bool gpu_ready(void) { return G.ready; }
/* XboxNX_vulkan.nro con vulkan_render.txt: el dibujo lo hace gpu_vk.c (vkr) */
static bool g_vk;
static bool g_pre_on;
static void impl_enable(bool on) { G.on = on && G.ready; }
bool gpu_enabled(void) { return G.on; }
const char *gpu_info(void) { return G.info; }
void gpu_set_info(const char *t) { snprintf(G.info, sizeof(G.info), "%s", t); }

static void impl_set_ram(uint8_t *ram, uint32_t size)
{
#if defined(XBOXNX_VULKAN)
    gvk_set_ram(ram, size);
#endif
    G.ram = ram;
    G.ram_size = size;
}

/* ------------------------------------------------------------ shaders */

static const char *k_vs =
    "#version 330 core\n"
    "layout(location=0) in vec4 a_pos;\n"
    "layout(location=1) in vec4 a_c0;\n"
    "layout(location=2) in vec4 a_c1;\n"
    "layout(location=3) in vec4 a_t0;\n"
    "layout(location=4) in vec4 a_t1;\n"
    "layout(location=5) in vec4 a_t2;\n"
    "layout(location=6) in vec4 a_t3;\n"
    "layout(location=7) in float a_fog;\n"
    "uniform vec4 u_vp;\n" /* 2/W, 2/H, 2/zmax */
    "LOC(0) out vec4 v_c0; LOC(1) out vec4 v_c1; LOC(2) out vec4 v_t0; LOC(3) out vec4 v_t1;\n"
    "LOC(4) out vec4 v_t2; LOC(5) out vec4 v_t3; LOC(6) out float v_fog;\n"
    "void main() {\n"
    "  float w = a_pos.w;\n"
    "  if (!(abs(w) > 1e-20) || isinf(w)) w = 1.0;\n"
    "  vec3 n = vec3(a_pos.x * u_vp.x - 1.0, a_pos.y * u_vp.y - 1.0, a_pos.z * u_vp.z - 1.0);\n"
    "  gl_Position = vec4(n * w, w);\n"
    "  gl_PointSize = max(abs(u_vp.w), 1.0);\n" /* v0.18.70: los puntos */
    "  v_c0 = a_c0; v_c1 = a_c1; v_t0 = a_t0; v_t1 = a_t1; v_t2 = a_t2; v_t3 = a_t3; v_fog = a_fog;\n"
    "}\n";

/* Los register combiners interpretados (lo mismo que combine() de nv2a_sw.c). */
static const char *k_fs =
    "#version 330 core\n"
    "LOC(0) in vec4 v_c0; LOC(1) in vec4 v_c1; LOC(2) in vec4 v_t0; LOC(3) in vec4 v_t1;\n"
    "LOC(4) in vec4 v_t2; LOC(5) in vec4 v_t3; LOC(6) in float v_fog;\n"
    "out vec4 o_color;\n"
    "uniform sampler2D s2d0; uniform sampler2D s2d1; uniform sampler2D s2d2; uniform sampler2D s2d3;\n"
    "uniform samplerCube scb0; uniform samplerCube scb1; uniform samplerCube scb2; uniform samplerCube scb3;\n"
    "uniform int u_tmode[4];\n"
    "uniform int u_tcube[4];\n"
    "uniform vec2 u_tscale[4];\n"
    "uniform uint u_cctl; uniform uint u_fcw0; uniform uint u_fcw1;\n"
    "uniform uint u_icw[8]; uniform uint u_ocw[8]; uniform uint u_aicw[8]; uniform uint u_aocw[8];\n"
    "uniform vec4 u_f0[8]; uniform vec4 u_f1[8];\n"
    "uniform vec4 u_fog;\n"
    "uniform vec4 u_fogp;\n" /* v0.18.70: parámetros de la niebla y su modo (0: sin niebla) */
    "uniform vec4 u_fc[2];\n" /* las constantes del combinador final */
    "uniform int u_misc[3];\n" /* v0.18.70: x: especular (0 apagado, 1 sí, 2 sí con alfa 1); y: sprite de puntos; z (v0.18.85): ALPHAKILLEN por etapa */
    "uniform int u_atest; uniform uint u_afunc; uniform float u_aref;\n"
    "vec4 R[16];\n"
    "float map_in(float x, uint m) {\n"
    "  if (m == 0u) return max(x, 0.0);\n"
    "  if (m == 1u) return 1.0 - clamp(x, 0.0, 1.0);\n"
    "  if (m == 2u) return 2.0 * max(x, 0.0) - 1.0;\n"
    "  if (m == 3u) return -2.0 * max(x, 0.0) + 1.0;\n"
    "  if (m == 4u) return max(x, 0.0) - 0.5;\n"
    "  if (m == 5u) return -max(x, 0.0) + 0.5;\n"
    "  if (m == 6u) return x;\n"
    "  return -x;\n"
    "}\n"
    "vec3 in3(uint sel) {\n"
    "  vec4 r = R[int(sel & 15u)]; uint m = (sel >> 5) & 7u;\n"
    "  vec3 s = ((sel >> 4) & 1u) != 0u ? vec3(r.a) : r.rgb;\n"
    "  return vec3(map_in(s.r, m), map_in(s.g, m), map_in(s.b, m));\n"
    "}\n"
    "float in1(uint sel) {\n"
    "  vec4 r = R[int(sel & 15u)];\n"
    "  return map_in(((sel >> 4) & 1u) != 0u ? r.a : r.b, (sel >> 5) & 7u);\n"
    "}\n"
    "float op(float x, uint o) {\n"
    "  if (o == 1u) x -= 0.5; else if (o == 2u) x *= 2.0; else if (o == 3u) x = (x - 0.5) * 2.0;\n"
    "  else if (o == 4u) x *= 4.0; else if (o == 6u) x *= 0.5;\n"
    "  return clamp(x, -1.0, 1.0);\n"
    "}\n"
    "vec3 op3(vec3 x, uint o) { return vec3(op(x.r, o), op(x.g, o), op(x.b, o)); }\n"
    "bool cmpf(uint f, float a, float b) {\n"
    "  if (f == 0x200u) return false; if (f == 0x201u) return a < b; if (f == 0x202u) return a == b;\n"
    "  if (f == 0x203u) return a <= b; if (f == 0x204u) return a > b; if (f == 0x205u) return a != b;\n"
    "  if (f == 0x206u) return a >= b; return true;\n"
    "}\n"
    "vec4 stage(int md, int cube, vec2 sc, vec4 tc, sampler2D s2, samplerCube scb) {\n"
    "  if (md == 4) return clamp(tc, 0.0, 1.0);\n"
    "  if (md == 3 && cube != 0) return texture(scb, tc.xyz);\n"
    "  vec2 uv = tc.xy; if (md == 1 && tc.w != 0.0 && tc.w != 1.0) uv /= tc.w;\n"
    "  return texture(s2, uv * sc);\n"
    "}\n"
    "void main() {\n"
    "  for (int i = 0; i < 16; i++) R[i] = vec4(0.0);\n"
    "  R[4] = clamp(v_c0, 0.0, 1.0); R[5] = clamp(v_c1, 0.0, 1.0);\n"
    "  if (u_misc[0] == 0) R[5] = vec4(0.0, 0.0, 0.0, 1.0); else if (u_misc[0] == 2) R[5].a = 1.0;\n"
    "  float fg = 1.0;\n"
    "  if (u_fogp.w != 0.0) {\n"
    /* v0.18.89 (de la 0.18.86.4): con FOG_GEN_MODE en SPEC_ALPHA (z >= 2) el
     * factor sale de la alfa del especular */
    "    float fd = u_fogp.z >= 1.5 ? clamp(v_c1.a, 0.0, 1.0) : v_fog;\n"
    "    fd = isinf(fd) || isnan(fd) ? 0.0 : fd;\n"
    "    if (u_fogp.w < 1.5) fg = u_fogp.x + fd * u_fogp.y - 1.0;\n"
    "    else if (u_fogp.w < 2.5) fg = u_fogp.x + exp2(fd * u_fogp.y * 16.0) - 1.5;\n"
    "    else fg = u_fogp.x + exp2(-fd * fd * u_fogp.y * u_fogp.y * 32.0) - 1.5;\n"
    "    if (fract(u_fogp.z * 0.5) != 0.0) fg = abs(fg);\n"
    "    fg = clamp(fg, 0.0, 1.0);\n"
    "  }\n"
    "  R[3] = vec4(u_fog.rgb, fg);\n"
    "  if (u_tmode[0] != 0) R[8] = stage(u_tmode[0], u_tcube[0], u_tscale[0], v_t0, s2d0, scb0);\n"
    "  if (u_tmode[1] != 0) R[9] = stage(u_tmode[1], u_tcube[1], u_tscale[1], v_t1, s2d1, scb1);\n"
    "  if (u_tmode[2] != 0) R[10] = stage(u_tmode[2], u_tcube[2], u_tscale[2], v_t2, s2d2, scb2);\n"
    "  if (u_tmode[3] != 0) R[11] = stage(u_tmode[3], u_tcube[3], u_tscale[3], u_misc[1] != 0 ? vec4(gl_PointCoord, 1.0, 1.0) : v_t3, s2d3, scb3);\n"
    "  if (u_misc[2] != 0 && (((u_misc[2] & 1) != 0 && R[8].a == 0.0) || ((u_misc[2] & 2) != 0 && R[9].a == 0.0) ||\n"
    "      ((u_misc[2] & 4) != 0 && R[10].a == 0.0) || ((u_misc[2] & 8) != 0 && R[11].a == 0.0))) discard;\n"
    "  R[12].a = R[8].a;\n"
    "  vec4 c;\n"
    "  uint n = u_cctl & 0xFFu;\n"
    "  if (n != 0u) {\n"
    "    if (n > 8u) n = 8u;\n"
    "    bool per = ((u_cctl >> 12) & 1u) != 0u; bool msb = ((u_cctl >> 8) & 1u) != 0u;\n"
    "    for (uint s = 0u; s < n; s++) {\n"
    "      uint k = per ? s : 0u;\n"
    "      R[1] = u_f0[k]; R[2] = u_f1[k];\n"
    "      uint icw = u_icw[s], ocw = u_ocw[s];\n"
    "      vec3 a = in3(icw >> 24), b = in3((icw >> 16) & 0xFFu), cc = in3((icw >> 8) & 0xFFu), d = in3(icw & 0xFFu);\n"
    "      bool abdot = ((ocw >> 13) & 1u) != 0u, cddot = ((ocw >> 12) & 1u) != 0u, mux = ((ocw >> 14) & 1u) != 0u;\n"
    "      uint o = (ocw >> 15) & 7u;\n"
    "      float r0a = R[12].a;\n"
    "      bool sel_cd = msb ? r0a >= 0.5 : ((int(r0a * 255.0) & 1) != 0);\n"
    "      vec3 pab = abdot ? vec3(dot(a, b)) : a * b; vec3 pcd = cddot ? vec3(dot(cc, d)) : cc * d;\n"
    "      vec3 ab = op3(pab, o), cd = op3(pcd, o);\n"
    "      vec3 sum = op3(mux ? (sel_cd ? pcd : pab) : pab + pcd, o);\n"
    "      uint aicw = u_aicw[s], aocw = u_aocw[s];\n"
    "      float aa = in1(aicw >> 24), ba = in1((aicw >> 16) & 0xFFu), ca = in1((aicw >> 8) & 0xFFu), da = in1(aicw & 0xFFu);\n"
    "      uint ao = (aocw >> 15) & 7u;\n"
    "      float aab = op(aa * ba, ao), acd = op(ca * da, ao);\n"
    "      float asum = op(((aocw >> 14) & 1u) != 0u ? (sel_cd ? ca * da : aa * ba) : aa * ba + ca * da, ao);\n"
    "      uint dcd_r = ocw & 15u, dab_r = (ocw >> 4) & 15u, dsum_r = (ocw >> 8) & 15u;\n"
    "      if (dcd_r != 0u) { R[dcd_r].rgb = cd; if (((ocw >> 19) & 1u) != 0u) R[dcd_r].a = cd.b; }\n"
    "      if (dab_r != 0u) { R[dab_r].rgb = ab; if (((ocw >> 18) & 1u) != 0u) R[dab_r].a = ab.b; }\n"
    "      if (dsum_r != 0u) R[dsum_r].rgb = sum;\n"
    "      uint acd_r = aocw & 15u, aab_r = (aocw >> 4) & 15u, asum_r = (aocw >> 8) & 15u;\n"
    "      if (acd_r != 0u) R[acd_r].a = acd;\n"
    "      if (aab_r != 0u) R[aab_r].a = aab;\n"
    "      if (asum_r != 0u) R[asum_r].a = asum;\n"
    "    }\n"
    "    R[1] = u_fc[0]; R[2] = u_fc[1];\n"
    "    vec3 sv1 = clamp(R[5].rgb, 0.0, 1.0), sr0 = clamp(R[12].rgb, 0.0, 1.0);\n"
    "    if ((u_fcw1 & 0x40u) != 0u) sv1 = vec3(1.0) - sv1;\n"
    "    if ((u_fcw1 & 0x20u) != 0u) sr0 = vec3(1.0) - sr0;\n"
    "    R[14].rgb = sv1 + sr0;\n"
    "    vec3 e = in3(u_fcw1 >> 24), f = in3((u_fcw1 >> 16) & 0xFFu);\n"
    "    R[15].rgb = e * f;\n"
    "    vec3 A = clamp(in3((u_fcw0 >> 24) & 0x3Fu), 0.0, 1.0);\n"
    "    vec3 B = clamp(in3((u_fcw0 >> 16) & 0x3Fu), 0.0, 1.0);\n"
    "    vec3 C = clamp(in3((u_fcw0 >> 8) & 0x3Fu), 0.0, 1.0);\n"
    "    vec3 D = clamp(in3(u_fcw0 & 0x3Fu), 0.0, 1.0);\n"
    "    float G = in1((u_fcw1 >> 8) & 0x3Fu);\n"
    "    c = vec4(clamp(A * B + (vec3(1.0) - A) * C + D, 0.0, 1.0), clamp(G, 0.0, 1.0));\n"
    "  } else {\n"
    "    c = u_tmode[0] != 0 ? R[8] * R[4] : R[4];\n"
    "  }\n"
    "  if (u_atest != 0 && !cmpf(u_afunc, floor(c.a * 255.0 + 0.5), u_aref)) discard;\n"
    "  o_color = c;\n"
    "}\n";

static const char *k_ui_vs =
    "#version 330 core\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexID & 1) != 0 ? 1.0 : -1.0, (gl_VertexID & 2) != 0 ? 1.0 : -1.0);\n"
    "  v_uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";
static const char *k_ui_fs =
    "#version 330 core\n"
    "in vec2 v_uv; out vec4 o; uniform sampler2D t;\n"
    "void main() { o = vec4(texture(t, v_uv).rgb, 1.0); }\n";

/* Los shaders empiezan con "#version 330 core": aquí se cambia esa línea por
 * la cabecera que toca. Por etapas, las variables entre el vertex y el
 * fragment shader llevan posición fija (LOC), que es como se emparejan dos
 * programas compilados por separado. */
static GLuint compile(GLenum type, const char *src)
{
    static const char ver[] = "#version 330 core\n";
    if (!strncmp(src, ver, sizeof(ver) - 1)) {
        src += sizeof(ver) - 1;
    }
    const char *parts[3] = {
        G.sso ? "#version 330 core\n#extension GL_ARB_separate_shader_objects : enable\n"
                "#define LOC(n) layout(location = n)\n"
              : "#version 330 core\n#define LOC(n)\n",
        G.sso && type == GL_VERTEX_SHADER ? "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };\n" : "", src};
    GLuint s = glCreateShader(type);
    glShaderSource(s, 3, parts, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[600];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        snprintf(G.info, sizeof(G.info), "shader: %.150s", log);
        fprintf(stderr, "XboxNX GL shader:\n%s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link2(const char *vs, const char *fs, bool keep_bin)
{
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) {
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    if (keep_bin && G.bin_ok) {
        p_glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(v);
    glDeleteShader(f);
    if (!ok) {
        char log[600];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        snprintf(G.info, sizeof(G.info), "link: %.150s", log);
        fprintf(stderr, "XboxNX GL link:\n%s\n", log);
        return 0;
    }
    return p;
}

static GLuint enlaza(const char *vs, const char *fs) { return link2(vs, fs, false); }
static GLuint link_vs(const char *vs) { return link2(vs, k_fs, true); }

/* Por etapas: un programa con un solo shader. */
static GLuint stage_prog(GLenum type, const char *src, bool keep_bin)
{
    GLuint sh = compile(type, src);
    if (!sh) {
        return 0;
    }
    GLuint p = glCreateProgram();
    p_glProgramParameteri(p, GL_PROGRAM_SEPARABLE, GL_TRUE);
    if (keep_bin && G.bin_ok) {
        p_glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    glAttachShader(p, sh);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(sh);
    if (!ok) {
        char log[600];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        snprintf(G.info, sizeof(G.info), "link: %.150s", log);
        fprintf(stderr, "XboxNX GL link (etapa):\n%s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

/* Los uniforms: por etapas van directo al programa p (glProgramUniform); si
 * no, al programa puesto con glUseProgram, que es p. */
static void pu1i(GLuint p, GLint l, GLint v) { if (G.sso) p_glProgramUniform1i(p, l, v); else glUniform1i(l, v); }
static void pu1ui(GLuint p, GLint l, GLuint v) { if (G.sso) p_glProgramUniform1ui(p, l, v); else glUniform1ui(l, v); }
static void pu1f(GLuint p, GLint l, GLfloat v) { if (G.sso) p_glProgramUniform1f(p, l, v); else glUniform1f(l, v); }
static void pu1iv(GLuint p, GLint l, GLsizei n, const GLint *v) { if (G.sso) p_glProgramUniform1iv(p, l, n, v); else glUniform1iv(l, n, v); }
static void pu1uiv(GLuint p, GLint l, GLsizei n, const GLuint *v) { if (G.sso) p_glProgramUniform1uiv(p, l, n, v); else glUniform1uiv(l, n, v); }
static void pu2fv(GLuint p, GLint l, GLsizei n, const GLfloat *v) { if (G.sso) p_glProgramUniform2fv(p, l, n, v); else glUniform2fv(l, n, v); }
static void pu4fv(GLuint p, GLint l, GLsizei n, const GLfloat *v) { if (G.sso) p_glProgramUniform4fv(p, l, n, v); else glUniform4fv(l, n, v); }

/* Los uniforms del fragment shader del programa prog, en F. */
static void fs_locs(Prog *F, GLuint prog)
{
#define U(f) F->f = glGetUniformLocation(prog, #f)
    U(u_tmode); U(u_tcube); U(u_tscale); U(u_cctl); U(u_fcw0); U(u_fcw1); U(u_icw); U(u_ocw);
    U(u_aicw); U(u_aocw); U(u_f0); U(u_f1); U(u_fog); U(u_atest); U(u_afunc); U(u_aref);
    U(u_fogp); U(u_fc); U(u_misc);
#undef U
    static const char *s2[4] = {"s2d0", "s2d1", "s2d2", "s2d3"}, *sc[4] = {"scb0", "scb1", "scb2", "scb3"};
    for (int i = 0; i < 4; i++) {
        F->u_s2d[i] = glGetUniformLocation(prog, s2[i]);
        F->u_scb[i] = glGetUniformLocation(prog, sc[i]);
        pu1i(prog, F->u_s2d[i], i);
        pu1i(prog, F->u_scb[i], 4 + i);
    }
}

/* Las posiciones de los uniforms de un programa y sus samplers fijos. */
static void prog_locs(Prog *P)
{
    P->u_vp = glGetUniformLocation(P->prog, "u_vp");
    P->u_c = glGetUniformLocation(P->prog, "c");
    /* Cuántas c[] quedaron: el driver puede recortar el arreglo a las que el
     * programa usa, y entonces u_c + k (k fuera) sería OTRO uniform. */
    P->c_n = 0;
    P->c_seq = true;
    if (P->u_c >= 0) {
        int lo = 0, hi = 191;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            char nm[16];
            snprintf(nm, sizeof(nm), "c[%d]", mid);
            if (glGetUniformLocation(P->prog, nm) >= 0) {
                lo = mid;
            } else {
                hi = mid - 1;
            }
        }
        P->c_n = lo + 1;
        char nm[16];
        snprintf(nm, sizeof(nm), "c[%d]", lo);
        P->c_seq = glGetUniformLocation(P->prog, nm) == P->u_c + lo;
    }
    if (!G.sso) {
        glUseProgram(P->prog);
        fs_locs(P, P->prog);
    }
    memset(P->ulen, 0, sizeof(P->ulen));
    P->c_ok = false;
}

/* Por etapas: el pipeline de P (su vertex shader + el fragment shader común). */
static bool pipe_make(Prog *P)
{
    p_glGenProgramPipelines(1, &P->pipe);
    p_glUseProgramStages(P->pipe, GL_VERTEX_SHADER_BIT, P->prog);
    p_glUseProgramStages(P->pipe, GL_FRAGMENT_SHADER_BIT, G.fsp.prog);
    if (glGetError() != GL_NO_ERROR) {
        while (glGetError() != GL_NO_ERROR) {
        }
        p_glDeleteProgramPipelines(1, &P->pipe);
        P->pipe = 0;
        return false;
    }
    return true;
}

/* Soltar el programa de P (y su pipeline). */
static void pipes_drop_vs(GLuint vs);
static void prog_free(Prog *P)
{
    if (G.sso && P->prog) {
        pipes_drop_vs(P->prog);
    }
    if (P->pipe) {
        p_glDeleteProgramPipelines(1, &P->pipe);
    }
    if (P->prog) {
        glDeleteProgram(P->prog);
    }
    P->pipe = 0;
    P->prog = 0;
}

/* ------------------------------------------------------------ EGL */

void (*gpu_log)(const char *paso);
#define PASO(t) (gpu_log ? gpu_log(t) : (void)0)

static bool init_inner(void *nwin);

/* Si algo falla a medias, se suelta todo: la ventana queda libre para el
 * framebuffer de siempre. */
static void teardown(void)
{
    if (G.dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(G.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (G.ctx != EGL_NO_CONTEXT) {
            eglDestroyContext(G.dpy, G.ctx);
        }
        if (G.win != EGL_NO_SURFACE) {
            eglDestroySurface(G.dpy, G.win);
        }
        eglTerminate(G.dpy);
    }
    G.dpy = EGL_NO_DISPLAY;
    G.ctx = EGL_NO_CONTEXT;
    G.win = EGL_NO_SURFACE;
    G.ready = G.on = false;
}

/* Al salir de la app: soltar el contexto y la memoria del driver. */
static void impl_exit(void)
{
    if (g_vk) {
#if defined(XBOXNX_VULKAN)
        gvk_exit();
#endif
        G.ready = G.on = false;
        return;
    }
    if (G.dpy == EGL_NO_DISPLAY) {
        return;
    }
    if (G.ready) {
        glFinish(); /* que no quede nada en curso (lecturas de cuadros, consultas) */
    }
    teardown();
}

/* v0.18.90: juntar dibujos (XBOXNX_SIN_JUNTAR=1 o sin_juntar.txt lo apaga) */
static bool g_merge_on = true;
void gpu_set_merge(bool on) { g_merge_on = on; }

bool gpu_init(void *nwin)
{
    if (getenv("XBOXNX_SIN_JUNTAR") && *getenv("XBOXNX_SIN_JUNTAR")) {
        g_merge_on = false; /* v0.18.90 */
    }
    if (G.ready) {
        return true;
    }
#if defined(XBOXNX_VULKAN)
    if (gvk_wanted()) {
        PASO("Vulkan (vkr)");
        G.dpy = EGL_NO_DISPLAY;
        G.ctx = EGL_NO_CONTEXT;
        G.win = EGL_NO_SURFACE;
        if (gvk_init(&G.st)) {
            g_vk = true;
            g_merge_on = false;
            g_pre_on = false;
            G.ready = true;
            G.on = true;
            snprintf(G.info, sizeof(G.info), "Vulkan (vkr de h2nx)");
            return true;
        }
        PASO("Vulkan falló: OpenGL");
    }
#endif
    G.dpy = EGL_NO_DISPLAY;
    G.ctx = EGL_NO_CONTEXT;
    G.win = EGL_NO_SURFACE;
    if (init_inner(nwin)) {
        return true;
    }
    PASO("falló, se suelta EGL");
    teardown();
    return false;
}

static bool init_inner(void *nwin)
{
    PASO("eglGetDisplay");
#ifdef __SWITCH__
    G.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
#else
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    G.dpy = gpd ? gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
#endif
    PASO("eglInitialize");
    if (G.dpy == EGL_NO_DISPLAY || !eglInitialize(G.dpy, NULL, NULL)) {
        snprintf(G.info, sizeof(G.info), "EGL: sin pantalla");
        return false;
    }
    PASO("eglBindAPI");
    if (!eglBindAPI(EGL_OPENGL_API)) {
        snprintf(G.info, sizeof(G.info), "EGL: sin OpenGL");
        return false;
    }
    /* Sin ventana (la pantalla es del framebuffer de la app): se dibuja solo
     * en FBOs y se copia a la RAM del Xbox. Contexto sin superficie
     * (EGL_KHR_surfaceless_context) o, si no, un pbuffer pequeño. */
    EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                         EGL_ALPHA_SIZE, 8, EGL_SURFACE_TYPE, nwin ? EGL_WINDOW_BIT : 0, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    PASO("eglChooseConfig");
    if (!eglChooseConfig(G.dpy, cfg_attr, &cfg, 1, &n) || n < 1) {
        snprintf(G.info, sizeof(G.info), "EGL: sin configuración");
        return false;
    }
    G.win = EGL_NO_SURFACE;
    if (nwin) {
        PASO("eglCreateWindowSurface");
        G.win = eglCreateWindowSurface(G.dpy, cfg, (EGLNativeWindowType)nwin, NULL);
        if (G.win == EGL_NO_SURFACE) {
            snprintf(G.info, sizeof(G.info), "EGL: sin superficie (0x%X)", (unsigned)eglGetError());
            return false;
        }
    }
    EGLint ctx_attr[] = {EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
                         EGL_CONTEXT_MAJOR_VERSION_KHR, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 3, EGL_NONE};
    PASO("eglCreateContext 3.3");
    G.ctx = eglCreateContext(G.dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (G.ctx == EGL_NO_CONTEXT) {
        snprintf(G.info, sizeof(G.info), "EGL: sin contexto 3.3 (0x%X)", (unsigned)eglGetError());
        return false;
    }
    PASO("eglMakeCurrent");
    if (!eglMakeCurrent(G.dpy, G.win, G.win, G.ctx)) {
        if (nwin) {
            snprintf(G.info, sizeof(G.info), "EGL: no se pudo activar (0x%X)", (unsigned)eglGetError());
            return false;
        }
        PASO("pbuffer");
        EGLint pcfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                              EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
        EGLConfig pcfg;
        EGLint pn = 0, pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        if (eglChooseConfig(G.dpy, pcfg_attr, &pcfg, 1, &pn) && pn > 0) {
            G.win = eglCreatePbufferSurface(G.dpy, pcfg, pb_attr);
        }
        if (G.win == EGL_NO_SURFACE || !eglMakeCurrent(G.dpy, G.win, G.win, G.ctx)) {
            snprintf(G.info, sizeof(G.info), "EGL: no se pudo activar sin ventana (0x%X)", (unsigned)eglGetError());
            return false;
        }
    }
    const char *miss = "?";
    PASO("cargar funciones GL");
    if (!gl_load(egl_proc, &miss)) {
        snprintf(G.info, sizeof(G.info), "GL: falta %s", miss);
        return false;
    }
    if (nwin) {
        eglSwapInterval(G.dpy, 0);
    }
    *(void **)&p_glGetProgramBinary = egl_proc("glGetProgramBinary");
    *(void **)&p_glProgramBinary = egl_proc("glProgramBinary");
    *(void **)&p_glProgramParameteri = egl_proc("glProgramParameteri");
    *(void **)&p_glGetIntegerv = egl_proc("glGetIntegerv");
    *(void **)&p_glGenerateMipmap = egl_proc("glGenerateMipmap");
    *(void **)&p_glQueryCounter = egl_proc("glQueryCounter");
    *(void **)&p_glGetQueryObjectui64v = egl_proc("glGetQueryObjectui64v");
    *(void **)&p_glTexParameterf = egl_proc("glTexParameterf");
    *(void **)&p_glGetStringi = egl_proc("glGetStringi");
    *(void **)&p_glGetFloatv = egl_proc("glGetFloatv");
    *(void **)&p_glStencilFunc = egl_proc("glStencilFunc");
    *(void **)&p_glStencilOp = egl_proc("glStencilOp");
    *(void **)&p_glStencilMask = egl_proc("glStencilMask");
    *(void **)&p_glPolygonOffset = egl_proc("glPolygonOffset");
    *(void **)&p_glGenProgramPipelines = egl_proc("glGenProgramPipelines");
    *(void **)&p_glDeleteProgramPipelines = egl_proc("glDeleteProgramPipelines");
    *(void **)&p_glBindProgramPipeline = egl_proc("glBindProgramPipeline");
    *(void **)&p_glUseProgramStages = egl_proc("glUseProgramStages");
    *(void **)&p_glProgramUniform1i = egl_proc("glProgramUniform1i");
    *(void **)&p_glProgramUniform1ui = egl_proc("glProgramUniform1ui");
    *(void **)&p_glProgramUniform1f = egl_proc("glProgramUniform1f");
    *(void **)&p_glProgramUniform1iv = egl_proc("glProgramUniform1iv");
    *(void **)&p_glProgramUniform1uiv = egl_proc("glProgramUniform1uiv");
    *(void **)&p_glProgramUniform2fv = egl_proc("glProgramUniform2fv");
    *(void **)&p_glProgramUniform4fv = egl_proc("glProgramUniform4fv");
    *(void **)&p_glDispatchCompute = egl_proc("glDispatchCompute");
    *(void **)&p_glMemoryBarrier = egl_proc("glMemoryBarrier");
    *(void **)&p_glBindBufferBase = egl_proc("glBindBufferBase");
    G.sso = p_glGenProgramPipelines && p_glDeleteProgramPipelines && p_glBindProgramPipeline &&
            p_glUseProgramStages && p_glProgramParameteri && p_glProgramUniform1i && p_glProgramUniform1ui &&
            p_glProgramUniform1f && p_glProgramUniform1iv && p_glProgramUniform1uiv && p_glProgramUniform2fv &&
            p_glProgramUniform4fv;
#ifndef __SWITCH__
    if (getenv("XBOXNX_NO_SSO")) { /* la PC (replay): comparar con los programas enteros */
        G.sso = false;
    }
#endif
    {
        GLint nf = 0;
        if (p_glGetIntegerv) {
            p_glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nf);
        }
        G.bin_ok = nf > 0 && p_glGetProgramBinary && p_glProgramBinary && p_glProgramParameteri;
        G.st.bin_ok = G.bin_ok;
        const char *r = (const char *)glGetString(GL_RENDERER), *v = (const char *)glGetString(GL_VERSION);
        uint64_t h = 1469598103934665603ull;
        h = fnv(h, r ? r : "", r ? strlen(r) : 0);
        h = fnv(h, v ? v : "", v ? strlen(v) : 0);
        h = fnv(h, k_fs, strlen(k_fs));
        h = fnv(h, "vsh3", 4); /* subir si cambia vsh_glsl (v0.18.70: niebla y puntos) */
        G.drv_hash = h;
    }
    PASO("shaders");
    if (G.sso) {
        /* el fragment shader común y el vertex shader de siempre, cada uno su programa */
        while (glGetError() != GL_NO_ERROR) {
        }
        G.fsp.prog = stage_prog(GL_FRAGMENT_SHADER, k_fs, false);
        G.progs[0].prog = G.fsp.prog ? stage_prog(GL_VERTEX_SHADER, k_vs, false) : 0;
        if (G.progs[0].prog && !pipe_make(&G.progs[0])) {
            glDeleteProgram(G.progs[0].prog);
            G.progs[0].prog = 0;
        }
        if (!G.progs[0].prog) { /* este driver no puede: como antes */
            PASO("sin programas por etapa");
            if (G.fsp.prog) {
                glDeleteProgram(G.fsp.prog);
            }
            memset(&G.fsp, 0, sizeof(G.fsp));
            G.sso = false;
        } else {
            fs_locs(&G.fsp, G.fsp.prog);
            PASO("programas por etapa");
        }
    }
    G.drv_hash = fnv(G.drv_hash, G.sso ? "sso" : "uno", 3);
    G.st.sso = G.sso;
    if (!G.sso) {
        G.progs[0].prog = enlaza(k_vs, k_fs);
    }
    {
        bool sso = G.sso;
        G.sso = false; /* el de la pantalla, entero (se usa con glUseProgram) */
        G.ui_prog = enlaza(k_ui_vs, k_ui_fs);
        G.sso = sso;
    }
    if (!G.progs[0].prog || !G.ui_prog) {
        return false;
    }
    prog_locs(&G.progs[0]);
    glUseProgram(G.ui_prog);
    glUniform1i(glGetUniformLocation(G.ui_prog, "t"), 0);
    PASO("buffers");
    glGenVertexArrays(1, &G.vao);
    glGenVertexArrays(1, &G.ui_vao);
    glGenBuffers(1, &G.vbo);
    glGenBuffers(1, &G.ibo);
    glBindVertexArray(G.vao);
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.ibo);
    const GLsizei stride = GPU_VERT_FLOATS * 4;
    static const int off[7] = {0, 4, 8, 12, 16, 20, 24};
    for (int i = 0; i < 7; i++) {
        glEnableVertexAttribArray((GLuint)i);
        glVertexAttribPointer((GLuint)i, 4, GL_FLOAT, GL_FALSE, stride, (const void *)(uintptr_t)(off[i] * 4));
    }
    glEnable(0x8642); /* v0.18.70: GL_PROGRAM_POINT_SIZE (el tamaño de los puntos lo da el vertex shader) */
    while (glGetError() != GL_NO_ERROR) {
    }
    glEnableVertexAttribArray(7); /* v0.18.70: la niebla (el float 28) */
    glVertexAttribPointer(7, 1, GL_FLOAT, GL_FALSE, stride, (const void *)(uintptr_t)(28 * 4));
    glBindVertexArray(0);
    glGenVertexArrays(1, &G.vao2);
    glGenBuffers(1, &G.vbo2);
    G.vao2_mask = 0;
    snprintf(G.info, sizeof(G.info), "%s · %s", (const char *)glGetString(GL_RENDERER),
             (const char *)glGetString(GL_VERSION));
    {
        /* v0.18.70: ¿hay filtro anisotrópico? */
        GLint ne = 0;
        g_aniso_max = 1.0f;
        if (p_glGetIntegerv && p_glGetStringi && p_glGetFloatv && p_glTexParameterf) {
            p_glGetIntegerv(GL_NUM_EXTENSIONS, &ne);
        }
        for (GLint i = 0; i < ne; i++) {
            const char *x = (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (x && (!strcmp(x, "GL_EXT_texture_filter_anisotropic") || !strcmp(x, "GL_ARB_texture_filter_anisotropic"))) {
                GLfloat m = 1.0f;
                p_glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &m);
                g_aniso_max = m > 1.0f ? m : 1.0f;
                break;
            }
        }
        G.st.aniso_max = (unsigned)g_aniso_max;
    }
    G.ready = true;
    if (p_glQueryCounter && p_glGetQueryObjectui64v && !getenv("XBOXNX_SIN_PERFIL_GPU")) {
        glGenQueries(GP_N, GP.q);
        while (glGetError() != GL_NO_ERROR) {
        }
        p_glQueryCounter(GP.q[0], GL_TIMESTAMP_); /* ¿el driver lo tiene? (si no, que no ensucie glGetError) */
        GP.on = glGetError() == GL_NO_ERROR;
        while (glGetError() != GL_NO_ERROR) {
        }
        GP.cur_kind = -1;
    }
    G.on = true;
    return true;
}

/* ------------------------------------------------------------ superficies */

/* ---- caché de estado de impl_draw: en la Switch cada llamada a mesa cuesta,
 * así que solo se manda lo que cambió desde el dibujo anterior. Cualquier
 * otra función que toque el estado pone SC.valid = false. ---- */
static struct {
    bool valid;
    GLuint fbo, prog, vao;
    bool nouse; /* por etapas: ya se hizo glUseProgram(0) */
    int vp[4], sc[4];
    int caps; /* bits: 1 scissor, 2 depth clamp, 4 depth test, 8 cull, 16 blend */
    int known_caps;
    GLenum dfunc, cullf, frontf, bsrc, bdst, beq;
    int dmask;
    unsigned cmask;
    float bcol[4];
    /* v0.18.70 (caps: 32 desplazamiento de profundidad, 64 esténcil) */
    float poff[2];
    uint32_t st[7]; /* función, referencia, máscara de la prueba, máscara de escritura, 3 operaciones */
    bool st_ok;
} SC;

static void sc_check(void)
{
    if (!SC.valid) {
        memset(&SC, 0, sizeof(SC));
        SC.fbo = SC.prog = SC.vao = 0xFFFFFFFFu;
        SC.dfunc = SC.cullf = SC.frontf = SC.bsrc = SC.bdst = SC.beq = 0xFFFFFFFFu;
        SC.dmask = -1;
        SC.cmask = 0xFFFFFFFFu;
        SC.vp[2] = SC.sc[2] = -1;
        SC.bcol[0] = -1;
        SC.poff[0] = SC.poff[1] = -1e30f;
        SC.st_ok = false;
        SC.valid = true;
    }
}
static void sc_cap(GLenum cap, int bit, bool on)
{
    if ((SC.known_caps & bit) && ((SC.caps & bit) != 0) == on) {
        return;
    }
    if (on) {
        glEnable(cap);
        SC.caps |= bit;
    } else {
        glDisable(cap);
        SC.caps &= ~bit;
    }
    SC.known_caps |= bit;
}
/* Poner el programa de P para dibujar. */
static void prog_use(Prog *P)
{
    if (G.sso) {
        if (!SC.nouse) {
            glUseProgram(0); /* con un programa puesto, el pipeline no cuenta */
            SC.nouse = true;
        }
        p_glBindProgramPipeline(P->pipe);
    } else {
        glUseProgram(P->prog);
    }
    SC.prog = P->prog;
}
/* true: hay que mandar el uniform (y se guarda) */
static bool sc_u(Prog *P, int slot, const void *v, size_t n)
{
    if (P->ulen[slot] == n && !memcmp(P->u[slot], v, n)) {
        return false;
    }
    memcpy(P->u[slot], v, n);
    P->ulen[slot] = (uint8_t)n;
    return true;
}

/* ---- la caché de shaders en la SD: un archivo por programa, con el binario
 * que da el driver. La clave incluye el driver y el fragment shader, así que
 * si cambian (otra versión) los archivos viejos simplemente no se usan. */
#ifdef __SWITCH__
#define SHADER_DIR "sdmc:/switch/XboxNX/shaders"
#endif

static const char *shader_dir(void)
{
#ifdef SHADER_DIR
    return SHADER_DIR;
#else
    return getenv("XBOXNX_SHADERS"); /* en la PC (replay): opcional */
#endif
}

static void cache_path(char *o, size_t n, uint64_t key)
{
    snprintf(o, n, "%s/%016llx.bin", shader_dir(), (unsigned long long)(key ^ G.drv_hash));
}

static GLuint cache_load(uint64_t key)
{
    if (!G.bin_ok || !shader_dir()) {
        return 0;
    }
    char path[300];
    cache_path(path, sizeof(path), key);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return 0;
    }
    uint32_t hdr[2]; /* formato, tamaño */
    GLuint p = 0;
    if (fread(hdr, 4, 2, f) == 2 && hdr[1] > 0 && hdr[1] < (8u << 20)) {
        void *buf = malloc(hdr[1]);
        if (buf && fread(buf, 1, hdr[1], f) == hdr[1]) {
            p = glCreateProgram();
            p_glProgramBinary(p, hdr[0], buf, (GLsizei)hdr[1]);
            GLint ok = 0;
            glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (!ok) {
                glDeleteProgram(p);
                p = 0;
            }
        }
        free(buf);
    }
    fclose(f);
    return p;
}

static void cache_save(uint64_t key, GLuint p)
{
    if (!G.bin_ok || !shader_dir()) {
        return;
    }
    GLint len = 0;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0 || len >= (8 << 20)) {
        return;
    }
    void *buf = malloc((size_t)len);
    if (!buf) {
        return;
    }
    GLenum fmt = 0;
    GLsizei got = 0;
    p_glGetProgramBinary(p, len, &got, &fmt, buf);
    if (got > 0) {
        mkdir(shader_dir(), 0777);
        char path[300];
        cache_path(path, sizeof(path), key);
        FILE *f = fopen(path, "wb");
        if (f) {
            uint32_t hdr[2] = {fmt, (uint32_t)got};
            fwrite(hdr, 4, 2, f);
            fwrite(buf, 1, (size_t)got, f);
            fclose(f);
            G.st.vs_saved++;
        }
    }
    free(buf);
}

/* ------------------------------------------------------------ fragment shaders a la medida */
/* v0.18.76: el fragment shader común interpreta los register combiners con
 * un arreglo R[16] leído con índices que salen de uniforms: la GPU de la
 * Switch lo pone en memoria local (lenta) y cada píxel hace ~70 lecturas.
 * Para cada combinación de combiners que use el juego se escribe uno con
 * todo fijo (como xemu): cada píxel hace solo sus cuentas. Mientras se
 * compila, se usa el común (se ve igual). */
#define MAX_FSX 768
typedef struct FsX {
    uint64_t key;
    Prog p;
    bool bad;
} FsX;
static FsX *g_fsx;
static unsigned g_fsx_n, g_fsx_frame, g_fsx_built; /* compilados en este cuadro */
static bool g_fsx_off;
static int g_fsx_limit = -1; /* nuevos por cuadro (-1: aún sin decidir) */

/* Para las pruebas: 0 solo el común, 1 normal, 2 todos ya. */
void gpu_fsx_set(int mode)
{
    g_fsx_off = mode == 0;
    g_fsx_limit = mode == 2 ? 1 << 30 : 1;
}
typedef struct { GLuint vs, fs, pipe; } PipeEnt;
#define PIPE_N 4096
static PipeEnt *g_pipes;
static unsigned g_pipes_n;

typedef struct { char *b; size_t n, cap; } Sb;
static void sbp(Sb *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sbp(Sb *o, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        size_t room = o->cap - o->n;
        int k = vsnprintf(o->b ? o->b + o->n : NULL, o->b ? room : 0, fmt, ap);
        va_end(ap);
        if (k < 0) {
            return;
        }
        if (o->b && (size_t)k < room) {
            o->n += (size_t)k;
            return;
        }
        size_t nc = (o->cap + (size_t)k + 1) * 2;
        char *nb = realloc(o->b, nc);
        if (!nb) {
            return;
        }
        o->b = nb, o->cap = nc;
    }
}

static const char *const k_map[8] = {"max(%s, 0.0)", "(1.0 - clamp(%s, 0.0, 1.0))", "(2.0 * max(%s, 0.0) - 1.0)",
                                     "(-2.0 * max(%s, 0.0) + 1.0)", "(max(%s, 0.0) - 0.5)", "(-max(%s, 0.0) + 0.5)",
                                     "(%s)", "(-(%s))"};
/* una entrada de un combiner, ya con el registro y la conversión fijos */
static void fx_in(char *o, size_t n, uint32_t sel, bool rgb)
{
    char src[32];
    unsigned r = sel & 15u;
    bool a = ((sel >> 4) & 1u) != 0;
    if (rgb) {
        snprintf(src, sizeof(src), a ? "vec3(R%u.a)" : "R%u.rgb", r);
    } else {
        snprintf(src, sizeof(src), a ? "R%u.a" : "R%u.b", r);
    }
    snprintf(o, n, k_map[(sel >> 5) & 7u], src);
}
static void fx_op(char *o, size_t n, const char *x, uint32_t op)
{
    static const char *const f[8] = {"clamp(%s, -1.0, 1.0)", "clamp(%s - 0.5, -1.0, 1.0)", "clamp(%s * 2.0, -1.0, 1.0)",
                                     "clamp((%s - 0.5) * 2.0, -1.0, 1.0)", "clamp(%s * 4.0, -1.0, 1.0)",
                                     "clamp(%s, -1.0, 1.0)", "clamp(%s * 0.5, -1.0, 1.0)", "clamp(%s, -1.0, 1.0)"};
    snprintf(o, n, f[op & 7u], x);
}

/* v0.18.85: las etapas con ALPHAKILLEN que de verdad leen una textura */
static unsigned akill_mask(const GpuDraw *d, const GLint *tmode)
{
    unsigned m = 0;
    for (int i = 0; i < 4; i++) {
        GLint md = tmode[i];
        if (d->tex[i].akill && md != 0 && md != 4 && md != 5 && md != 0x0A && md != 0x11) {
            m |= 1u << i;
        }
    }
    return m;
}

/* Lo que fija un fragment shader a la medida (todo menos los valores). */
typedef struct {
    uint32_t w[40];
    unsigned n;
} FsKey;
static void fx_key(const GpuDraw *d, const GLint *tmode, const GLint *tcube, FsKey *k)
{
    unsigned n = d->cctl & 0xFFu;
    if (n > 8) {
        n = 8;
    }
    unsigned fogw = 0, fogabs = 0;
    if (d->fog) {
        uint32_t fm = d->fog_mode;
        fogw = fm == 0x800 || fm == 0x802 ? 2u : fm == 0x801 || fm == 0x803 ? 3u : 1u;
        fogabs = fm == 0x802 || fm == 0x803 || fm == 0x804;
    }
    uint32_t w0 = 0, w1 = 0;
    for (int i = 0; i < 4; i++) {
        /* el modo entero (hay 11, 12...: el común solo trata igual 1, 3 y 4) */
        w0 |= (uint32_t)(tmode[i] & 31) << (5 * i);
        w0 |= (uint32_t)(tcube[i] != 0) << (20 + i);
    }
    w0 |= akill_mask(d, tmode) << 24;
    w1 |= n;
    w1 |= ((d->cctl >> 12) & 1u) << 4 | ((d->cctl >> 8) & 1u) << 5;
    w1 |= (uint32_t)(d->atest != 0) << 6;
    w1 |= (uint32_t)(d->spec ? (d->spec_a1 ? 2 : 1) : 0) << 7;
    w1 |= (uint32_t)(d->prim == 1 && d->psprite) << 9;
    w1 |= fogw << 10 | fogabs << 12;
    /* v0.18.96: la niebla de la alfa del especular (FOG_GEN_MODE) es solo
     * para la función fija; con vertex program (todo lo que se dibuja aquí)
     * el factor es oFog, como en xemu. Con la v0.18.89 los dibujos de Halo 2
     * tomaban la alfa del especular: la pantalla de inicio se veía verde (el
     * color de la niebla) y partes del nivel se desvanecían */
    /* (el bit 13 de la clave queda sin usar) */
    k->n = 0;
    k->w[k->n++] = w0;
    k->w[k->n++] = w1;
    k->w[k->n++] = d->atest ? d->afunc : 0;
    if (n) {
        k->w[k->n++] = d->fcw0;
        k->w[k->n++] = d->fcw1;
        for (unsigned i = 0; i < n; i++) {
            k->w[k->n++] = d->c_icw[i];
            k->w[k->n++] = d->c_ocw[i];
            k->w[k->n++] = d->a_icw[i];
            k->w[k->n++] = d->a_ocw[i];
        }
    }
}

/* El GLSL de esa combinación (mismas cuentas que k_fs). */
static char *fx_gen(const FsKey *k)
{
    Sb o = {0};
    uint32_t w0 = k->w[0], w1 = k->w[1];
    unsigned n = w1 & 15u;
    bool per = (w1 >> 4) & 1u, msb = (w1 >> 5) & 1u, atest = (w1 >> 6) & 1u, psprite = (w1 >> 9) & 1u;
    unsigned spec = (w1 >> 7) & 3u, fogw = (w1 >> 10) & 3u, fogabs = (w1 >> 12) & 1u, foggen0 = (w1 >> 13) & 1u;
    sbp(&o, "#version 330 core\n"
            "LOC(0) in vec4 v_c0; LOC(1) in vec4 v_c1; LOC(2) in vec4 v_t0; LOC(3) in vec4 v_t1;\n"
            "LOC(4) in vec4 v_t2; LOC(5) in vec4 v_t3; LOC(6) in float v_fog;\n"
            "out vec4 o_color;\n"
            "uniform sampler2D s2d0; uniform sampler2D s2d1; uniform sampler2D s2d2; uniform sampler2D s2d3;\n"
            "uniform samplerCube scb0; uniform samplerCube scb1; uniform samplerCube scb2; uniform samplerCube scb3;\n"
            "uniform vec2 u_tscale[4]; uniform vec4 u_f0[8]; uniform vec4 u_f1[8];\n"
            "uniform vec4 u_fog; uniform vec4 u_fogp; uniform vec4 u_fc[2]; uniform float u_aref;\n"
            "void main() {\n");
    for (int i = 0; i < 16; i++) {
        sbp(&o, "  vec4 R%d = vec4(0.0);\n", i);
    }
    sbp(&o, "  R4 = clamp(v_c0, 0.0, 1.0); R5 = clamp(v_c1, 0.0, 1.0);\n");
    if (spec == 0) {
        sbp(&o, "  R5 = vec4(0.0, 0.0, 0.0, 1.0);\n");
    } else if (spec == 2) {
        sbp(&o, "  R5.a = 1.0;\n");
    }
    sbp(&o, "  float fg = 1.0;\n");
    if (fogw) {
        sbp(&o, foggen0 ? "  { float fd = clamp(v_c1.a, 0.0, 1.0);\n"
                        : "  { float fd = isinf(v_fog) || isnan(v_fog) ? 0.0 : v_fog;\n");
        if (fogw == 1) {
            sbp(&o, "    fg = u_fogp.x + fd * u_fogp.y - 1.0;\n");
        } else if (fogw == 2) {
            sbp(&o, "    fg = u_fogp.x + exp2(fd * u_fogp.y * 16.0) - 1.5;\n");
        } else {
            sbp(&o, "    fg = u_fogp.x + exp2(-fd * fd * u_fogp.y * u_fogp.y * 32.0) - 1.5;\n");
        }
        sbp(&o, "%s    fg = clamp(fg, 0.0, 1.0); }\n", fogabs ? "    fg = abs(fg);\n" : "");
    }
    sbp(&o, "  R3 = vec4(u_fog.rgb, fg);\n");
    for (int i = 0; i < 4; i++) {
        unsigned md = (w0 >> (5 * i)) & 31u, cube = (w0 >> (20 + i)) & 1u;
        if (!md) {
            continue;
        }
        char tc[48];
        snprintf(tc, sizeof(tc), i == 3 && psprite ? "vec4(gl_PointCoord, 1.0, 1.0)" : "v_t%d", i);
        if (md == 4) {
            sbp(&o, "  R%d = clamp(%s, 0.0, 1.0);\n", 8 + i, tc);
        } else if (md == 3 && cube) {
            sbp(&o, "  R%d = texture(scb%d, (%s).xyz);\n", 8 + i, i, tc);
        } else if (md == 1) {
            sbp(&o, "  { vec4 tc = %s; vec2 uv = tc.xy; if (tc.w != 0.0 && tc.w != 1.0) uv /= tc.w;\n"
                    "    R%d = texture(s2d%d, uv * u_tscale[%d]); }\n", tc, 8 + i, i, i);
        } else {
            sbp(&o, "  R%d = texture(s2d%d, (%s).xy * u_tscale[%d]);\n", 8 + i, i, tc, i);
        }
    }
    for (int i = 0; i < 4; i++) {
        if ((w0 >> (24 + i)) & 1u) {
            sbp(&o, "  if (R%d.a == 0.0) discard;\n", 8 + i);
        }
    }
    sbp(&o, "  R12.a = R8.a;\n  vec4 c;\n");
    char A[8][96], t[200], t2[200];
    if (n) {
        unsigned q = 5;
        for (unsigned st = 0; st < n; st++, q += 4) {
            uint32_t icw = k->w[q], ocw = k->w[q + 1], aicw = k->w[q + 2], aocw = k->w[q + 3];
            unsigned kk = per ? st : 0;
            sbp(&o, "  { R1 = u_f0[%u]; R2 = u_f1[%u];\n", kk, kk);
            fx_in(A[0], 96, icw >> 24, true);
            fx_in(A[1], 96, (icw >> 16) & 0xFFu, true);
            fx_in(A[2], 96, (icw >> 8) & 0xFFu, true);
            fx_in(A[3], 96, icw & 0xFFu, true);
            fx_in(A[4], 96, aicw >> 24, false);
            fx_in(A[5], 96, (aicw >> 16) & 0xFFu, false);
            fx_in(A[6], 96, (aicw >> 8) & 0xFFu, false);
            fx_in(A[7], 96, aicw & 0xFFu, false);
            sbp(&o, "    vec3 a = %s, b = %s, cc = %s, d = %s;\n", A[0], A[1], A[2], A[3]);
            sbp(&o, "    float aa = %s, ba = %s, ca = %s, da = %s;\n", A[4], A[5], A[6], A[7]);
            bool abdot = (ocw >> 13) & 1u, cddot = (ocw >> 12) & 1u, mux = (ocw >> 14) & 1u, amux = (aocw >> 14) & 1u;
            unsigned op = (ocw >> 15) & 7u, aop = (aocw >> 15) & 7u;
            unsigned dcd = ocw & 15u, dab = (ocw >> 4) & 15u, dsum = (ocw >> 8) & 15u;
            unsigned acd = aocw & 15u, aab = (aocw >> 4) & 15u, asum = (aocw >> 8) & 15u;
            if ((mux && dsum) || (amux && asum)) {
                sbp(&o, "    float r0a = R12.a; bool sel_cd = %s;\n", msb ? "r0a >= 0.5" : "((int(r0a * 255.0) & 1) != 0)");
            }
            sbp(&o, "    vec3 pab = %s; vec3 pcd = %s;\n", abdot ? "vec3(dot(a, b))" : "a * b", cddot ? "vec3(dot(cc, d))" : "cc * d");
            if (dcd) {
                fx_op(t, sizeof(t), "pcd", op);
                sbp(&o, "    vec3 cd = %s;\n", t);
            }
            if (dab) {
                fx_op(t, sizeof(t), "pab", op);
                sbp(&o, "    vec3 ab = %s;\n", t);
            }
            if (dsum) {
                fx_op(t, sizeof(t), mux ? "(sel_cd ? pcd : pab)" : "(pab + pcd)", op);
                sbp(&o, "    vec3 sum = %s;\n", t);
            }
            if (acd) {
                fx_op(t, sizeof(t), "(ca * da)", aop);
                sbp(&o, "    float acd = %s;\n", t);
            }
            if (aab) {
                fx_op(t, sizeof(t), "(aa * ba)", aop);
                sbp(&o, "    float aab = %s;\n", t);
            }
            if (asum) {
                fx_op(t, sizeof(t), amux ? "(sel_cd ? ca * da : aa * ba)" : "(aa * ba + ca * da)", aop);
                sbp(&o, "    float asum = %s;\n", t);
            }
            if (dcd) {
                sbp(&o, "    R%u.rgb = cd;\n", dcd);
                if ((ocw >> 19) & 1u) {
                    sbp(&o, "    R%u.a = cd.b;\n", dcd);
                }
            }
            if (dab) {
                sbp(&o, "    R%u.rgb = ab;\n", dab);
                if ((ocw >> 18) & 1u) {
                    sbp(&o, "    R%u.a = ab.b;\n", dab);
                }
            }
            if (dsum) {
                sbp(&o, "    R%u.rgb = sum;\n", dsum);
            }
            if (acd) {
                sbp(&o, "    R%u.a = acd;\n", acd);
            }
            if (aab) {
                sbp(&o, "    R%u.a = aab;\n", aab);
            }
            if (asum) {
                sbp(&o, "    R%u.a = asum;\n", asum);
            }
            sbp(&o, "  }\n");
        }
        uint32_t fcw0 = k->w[3], fcw1 = k->w[4];
        sbp(&o, "  R1 = u_fc[0]; R2 = u_fc[1];\n"
                "  { vec3 sv1 = clamp(R5.rgb, 0.0, 1.0), sr0 = clamp(R12.rgb, 0.0, 1.0);\n");
        if (fcw1 & 0x40u) {
            sbp(&o, "    sv1 = vec3(1.0) - sv1;\n");
        }
        if (fcw1 & 0x20u) {
            sbp(&o, "    sr0 = vec3(1.0) - sr0;\n");
        }
        sbp(&o, "    R14.rgb = sv1 + sr0; }\n");
        fx_in(t, sizeof(t), fcw1 >> 24, true);
        fx_in(t2, sizeof(t2), (fcw1 >> 16) & 0xFFu, true);
        sbp(&o, "  { vec3 e = %s, f = %s; R15.rgb = e * f; }\n", t, t2);
        fx_in(A[0], 96, (fcw0 >> 24) & 0x3Fu, true);
        fx_in(A[1], 96, (fcw0 >> 16) & 0x3Fu, true);
        fx_in(A[2], 96, (fcw0 >> 8) & 0x3Fu, true);
        fx_in(A[3], 96, fcw0 & 0x3Fu, true);
        fx_in(A[4], 96, (fcw1 >> 8) & 0x3Fu, false);
        sbp(&o, "  { vec3 A = clamp(%s, 0.0, 1.0), B = clamp(%s, 0.0, 1.0);\n"
                "    vec3 C = clamp(%s, 0.0, 1.0), D = clamp(%s, 0.0, 1.0);\n"
                "    float G = %s;\n"
                "    c = vec4(clamp(A * B + (vec3(1.0) - A) * C + D, 0.0, 1.0), clamp(G, 0.0, 1.0)); }\n",
            A[0], A[1], A[2], A[3], A[4]);
    } else {
        sbp(&o, (w0 & 31u) ? "  c = R8 * R4;\n" : "  c = R4;\n");
    }
    if (atest) {
        uint32_t f = k->w[2];
        const char *cmp = f == 0x201 ? "<" : f == 0x202 ? "==" : f == 0x203 ? "<=" : f == 0x204 ? ">"
                        : f == 0x205 ? "!=" : f == 0x206 ? ">=" : NULL;
        if (f == 0x200) {
            sbp(&o, "  discard;\n");
        } else if (cmp) {
            sbp(&o, "  if (!(floor(c.a * 255.0 + 0.5) %s u_aref)) discard;\n", cmp);
        }
    }
    sbp(&o, "  o_color = c;\n}\n");
    return o.b;
}

/* Se olvidan los pipelines con ese vertex shader (su nombre GL se puede repetir). */
static void pipes_drop_vs(GLuint vs)
{
    SC.prog = 0xFFFFFFFFu; /* el pipeline puesto puede ser uno que se borra */
    if (!g_pipes || !vs) {
        return;
    }
    for (unsigned i = 0; i < PIPE_N; i++) {
        if (g_pipes[i].pipe && g_pipes[i].vs == vs) {
            p_glDeleteProgramPipelines(1, &g_pipes[i].pipe);
            g_pipes[i].pipe = 0;
            g_pipes[i].vs = 0xFFFFFFFFu; /* borrado: la búsqueda sigue de largo */
            SC.prog = 0xFFFFFFFFu;
        }
    }
}

static void pipes_clear(void)
{
    for (unsigned i = 0; i < PIPE_N; i++) {
        if (g_pipes[i].pipe) {
            p_glDeleteProgramPipelines(1, &g_pipes[i].pipe);
        }
    }
    memset(g_pipes, 0, PIPE_N * sizeof(*g_pipes));
    g_pipes_n = 0;
    SC.prog = 0xFFFFFFFFu;
}

/* El pipeline de este vertex shader con ese fragment shader (0: no se pudo). */
static GLuint pipe_pair(GLuint vs, GLuint fs)
{
    if (!g_pipes) {
        g_pipes = calloc(PIPE_N, sizeof(*g_pipes));
        if (!g_pipes) {
            return 0;
        }
    }
    unsigned h = (unsigned)((vs * 2654435761u) ^ (fs * 40503u)) & (PIPE_N - 1);
    for (unsigned j = 0; j < PIPE_N; j++, h = (h + 1) & (PIPE_N - 1)) {
        PipeEnt *e = &g_pipes[h];
        if (e->pipe && e->vs == vs && e->fs == fs) {
            return e->pipe;
        }
        if (!e->pipe && e->vs != 0xFFFFFFFFu) {
            break; /* vacío de verdad: no está */
        }
    }
    if (g_pipes_n >= PIPE_N * 3 / 4) {
        pipes_clear();
    }
    h = (unsigned)((vs * 2654435761u) ^ (fs * 40503u)) & (PIPE_N - 1);
    while (g_pipes[h].pipe) {
        h = (h + 1) & (PIPE_N - 1);
    }
    GLuint pp = 0;
    p_glGenProgramPipelines(1, &pp);
    p_glUseProgramStages(pp, GL_VERTEX_SHADER_BIT, vs);
    p_glUseProgramStages(pp, GL_FRAGMENT_SHADER_BIT, fs);
    if (glGetError() != GL_NO_ERROR) {
        while (glGetError() != GL_NO_ERROR) {
        }
        p_glDeleteProgramPipelines(1, &pp);
        return 0;
    }
    g_pipes[h].vs = vs, g_pipes[h].fs = fs, g_pipes[h].pipe = pp;
    g_pipes_n++;
    return pp;
}

/* El fragment shader a la medida para este dibujo, o NULL (se usa el común). */
static FsX *fx_get(const GpuDraw *d, const GLint *tmode, const GLint *tcube)
{
    if (g_fsx_off || !G.sso) {
        return NULL;
    }
    if (!g_fsx) {
        g_fsx = calloc(MAX_FSX, sizeof(*g_fsx));
        if (!g_fsx) {
            g_fsx_off = true;
            return NULL;
        }
    }
    FsKey k;
    fx_key(d, tmode, tcube, &k);
    uint64_t key = fnv(1469598103934665603ull, k.w, k.n * 4) | 1ull;
    static unsigned last = 0;
    if (last < g_fsx_n && g_fsx[last].key == key) {
        return g_fsx[last].bad ? NULL : &g_fsx[last];
    }
    for (unsigned i = 0; i < g_fsx_n; i++) {
        if (g_fsx[i].key == key) {
            last = i;
            return g_fsx[i].bad ? NULL : &g_fsx[i];
        }
    }
    if (g_fsx_n >= MAX_FSX) {
        return NULL;
    }
#ifndef __SWITCH__
    if (getenv("XBOXNX_FSX_MAX") && g_fsx_n >= (unsigned)atoi(getenv("XBOXNX_FSX_MAX"))) {
        return NULL; /* replay: buscar cuál da distinto */
    }
    if (getenv("XBOXNX_FSX_DUMP")) {
        FsKey kd;
        fx_key(d, tmode, tcube, &kd);
        char *src = fx_gen(&kd);
        fprintf(stderr, "---- fsx %u\n", g_fsx_n);
        for (unsigned i = 0; i < kd.n; i++) {
            fprintf(stderr, "// w%u %08X\n", i, kd.w[i]);
        }
        fprintf(stderr, "// tmode %d %d %d %d tcube %d %d %d %d\n%s", tmode[0], tmode[1], tmode[2], tmode[3], tcube[0],
                tcube[1], tcube[2], tcube[3], src ? src : "");
        free(src);
    }
#endif
    if (g_fsx_frame != G.frame) {
        g_fsx_frame = G.frame, g_fsx_built = 0;
    }
    uint64_t ck = key ^ 0x46535834ull ^ (G.drv_hash * 31u); /* "FSX3": subir si cambia fx_gen */
    GLuint p = cache_load(ck);
    if (!p) {
        if (g_fsx_limit < 0) {
            g_fsx_limit = 1;
#ifndef __SWITCH__
            if (getenv("XBOXNX_SIN_FSX")) {
                g_fsx_off = true;
                return NULL;
            }
            if (getenv("XBOXNX_FSX_TODOS")) { /* replay: todos ya, para comparar la imagen */
                g_fsx_limit = 1 << 30;
            }
#endif
        }
        if (g_fsx_built >= (unsigned)g_fsx_limit) {
            return NULL; /* uno nuevo por cuadro: el resto sigue con el común */
        }
        g_fsx_built++;
        uint64_t t0 = now_ns();
        char *src = fx_gen(&k);
        p = src ? stage_prog(GL_FRAGMENT_SHADER, src, true) : 0;
        free(src);
        G.st.ns_link += now_ns() - t0;
        G.st.fsx_built++;
        if (p) {
            cache_save(ck, p);
        }
    } else {
        G.st.fsx_cached++;
    }
    FsX *x = &g_fsx[g_fsx_n];
    memset(x, 0, sizeof(*x));
    x->key = key;
    last = g_fsx_n++;
    if (!p) {
        x->bad = true;
        G.st.fsx_bad++;
        return NULL;
    }
    x->p.prog = p;
    fs_locs(&x->p, p);
    memset(x->p.ulen, 0, sizeof(x->p.ulen));
    return x;
}

static uint64_t g_link_budget = 40000000ull; /* 40 ms de programas nuevos por cuadro; luego, al siguiente */
void gpu_set_link_budget(uint64_t ns) { g_link_budget = ns; }

/* El programa con esa clave, si ya está (compilado o marcado como malo). */
static Prog *prog_find(uint64_t key)
{
    unsigned h = (unsigned)(key >> 1) & 255u;
    int i = G.pfast[h];
    if (i > 0 && G.progs[i].key == key && (G.progs[i].prog || G.progs[i].bad)) {
        return &G.progs[i];
    }
    for (i = 1; i < MAX_PROG; i++) {
        if (G.progs[i].key == key && (G.progs[i].prog || G.progs[i].bad)) {
            G.pfast[h] = (uint8_t)i;
            return &G.progs[i];
        }
    }
    return NULL;
}

/* Una ranura para un programa nuevo: libre o, si evict, la menos usada. */
static Prog *prog_slot(bool evict)
{
    int free_i = -1, old = -1;
    for (int i = 1; i < MAX_PROG; i++) {
        Prog *P = &G.progs[i];
        if (!P->prog && !P->bad) {
            free_i = i;
            break;
        }
        if (old < 0 || P->used < G.progs[old].used) {
            old = i;
        }
    }
    if (free_i < 0 && !evict) {
        return NULL;
    }
    Prog *P = &G.progs[free_i >= 0 ? free_i : old];
    if (P->prog && SC.prog == P->prog) {
        SC.prog = 0; /* el nombre GL se puede repetir en el siguiente: que se vuelva a poner */
    }
    if (P->key) {
        vt_set(P->key, 0); /* el hilo principal tendrá que pedirlo otra vez */
    }
    prog_free(P);
    memset(P, 0, sizeof(*P));
    return P;
}

/* Compila src en P (ya vacío). false: no compiló (P queda vacío). */
static bool prog_build(Prog *P, uint64_t key, const char *src)
{
    uint64_t t0 = now_ns();
    P->key = key;
    P->prog = cache_load(key);
    if (P->prog) {
        G.st.vs_cached++;
    } else {
        char keep[sizeof(G.info)];
        memcpy(keep, G.info, sizeof(keep));
        P->prog = G.sso ? stage_prog(GL_VERTEX_SHADER, src, true) : link_vs(src);
        memcpy(G.info, keep, sizeof(keep));
        if (P->prog) {
            cache_save(key, P->prog);
        }
    }
    if (P->prog && G.sso && !pipe_make(P)) {
        prog_free(P);
    }
    if (!G.sso) {
        SC.valid = false; /* link / prog_locs cambian el programa puesto */
    }
    if (P->prog) {
        prog_locs(P);
        G.st.vs_progs++;
        vt_set(key, 2);
    }
    uint64_t dt = now_ns() - t0;
    if (G.link_frame != G.frame) {
        G.link_frame = G.frame;
        G.link_ns = 0;
    }
    G.link_ns += dt;
    G.st.ns_link += dt;
    return P->prog != 0;
}

/* ---- los vertex shaders ya vistos, en la SD (su texto GLSL): el driver de
 * la Switch no da binarios, así que cada vez que se abre el juego hay que
 * compilarlos de nuevo. Con la lista guardada se compilan de a uno por cuadro
 * desde el arranque (durante las pantallas de carga) en vez de congelar el
 * juego la primera vez que cada uno hace falta. ---- */
#define PRE_EXT ".v2" /* subir si cambia vsh_glsl */
#define PRE_MAX 512
static struct {
    bool scanned;
    uint64_t key[PRE_MAX];
    int n, at;
    char src[48 * 1024];
} PRE;

static void pre_path(char *o, size_t n, uint64_t key)
{
    snprintf(o, n, "%s/%016llx" PRE_EXT, shader_dir(), (unsigned long long)key);
}

static void pre_save(uint64_t key, const char *src)
{
    if (!shader_dir()) {
        return;
    }
    char path[300], tmp[310];
    pre_path(path, sizeof(path), key);
    struct stat sb;
    if (stat(path, &sb) == 0) {
        return; /* ya estaba */
    }
    mkdir(shader_dir(), 0777);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return;
    }
    size_t len = strlen(src);
    bool ok = fwrite(src, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0; /* entero o nada: uno a medias no compilaría */
    }
    if (ok) {
        G.st.vs_known++;
    } else {
        remove(tmp);
    }
}

static bool g_pre_on = true; /* v0.18.91: sin_precompilar.txt lo apaga (declarado arriba) */
void gpu_set_precompile(bool on) { g_pre_on = on; }

static void pre_scan(void)
{
    PRE.scanned = true;
    PRE.n = PRE.at = 0;
    if (!shader_dir()) {
        return;
    }
    DIR *dir = opendir(shader_dir());
    if (!dir) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(dir)) != NULL && PRE.n < PRE_MAX) {
        size_t l = strlen(e->d_name);
        if (l != 16 + sizeof(PRE_EXT) - 1 || strcmp(e->d_name + 16, PRE_EXT)) {
            continue;
        }
        char *end = NULL;
        unsigned long long k = strtoull(e->d_name, &end, 16);
        if (end == e->d_name + 16 && k) {
            PRE.key[PRE.n++] = k;
        }
    }
    closedir(dir);
    G.st.vs_known = (unsigned)PRE.n;
}

/* Uno por cuadro, si en este cuadro no se compiló ya otro. */
static void pre_step(void)
{
    if (!PRE.scanned) {
        pre_scan();
    }
    while (PRE.at < PRE.n) {
        if (G.link_frame == G.frame && G.link_ns > 0) {
            return;
        }
        uint64_t key = PRE.key[PRE.at];
        if (prog_find(key)) {
            PRE.at++;
            continue;
        }
        Prog *P = prog_slot(false);
        if (!P) {
            PRE.at = PRE.n; /* la tabla está llena: los demás, cuando hagan falta */
            return;
        }
        PRE.at++;
        char path[300];
        pre_path(path, sizeof(path), key);
        FILE *f = fopen(path, "rb");
        if (!f) {
            continue;
        }
        size_t len = fread(PRE.src, 1, sizeof(PRE.src) - 1, f);
        fclose(f);
        PRE.src[len] = 0;
        if (len < 64 || len >= sizeof(PRE.src) - 1 || !prog_build(P, key, PRE.src)) {
            memset(P, 0, sizeof(*P));
            remove(path); /* no sirve: que se genere de nuevo cuando haga falta */
            continue;
        }
        P->used = 0; /* si falta lugar, primero se van los que no se usaron */
        G.st.vs_pre++;
        return;
    }
}

static int impl_vs_state(uint64_t key)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        return gvk_vs_state(key);
    }
#endif
    if (!G.on) {
        return 2;
    }
    Prog *P = prog_find(key);
    return !P ? 0 : P->bad ? 2 : 1;
}

static bool impl_vs_prepare(uint64_t key, const char *src)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        bool ok = gvk_vs_prepare(key, src);
        if (src || ok) {
            vt_set(key, ok ? 2 : 3);
        }
        return ok;
    }
#endif
    if (!G.on) {
        return false;
    }
    Prog *P = prog_find(key);
    if (P) {
        return !P->bad;
    }
    if (!src) {
        return false;
    }
    /* etapa 5: compilar cuesta (décimas de segundo en la Switch). Si en este
     * cuadro ya se fue bastante en programas nuevos, este espera al cuadro
     * siguiente: mientras, el dibujo lo transforma la CPU (más lento, pero el
     * juego no se congela varios segundos al entrar a un nivel). */
    if (G.link_frame == G.frame && G.link_ns > g_link_budget) {
        G.st.vs_deferred++;
        return false;
    }
    int zone = g_zone;
    g_zone = Z_GL_PROG;
    P = prog_slot(true);
    bool ok = prog_build(P, key, src);
    if (ok) {
        P->used = G.frame;
        pre_save(key, src);
    } else {
        P->key = key;
        P->bad = true;
        G.st.vs_bad++;
        vt_set(key, 3);
    }
    g_zone = zone;
    return ok;
}

/* El programa del vertex program de este dibujo (compilado una vez). NULL: no se pudo
 * (o todavía no: ver g_link_budget). */
static Prog *vs_prog(const GpuDraw *d)
{
    if (!impl_vs_prepare(d->vs_key, d->vs_src)) {
        return NULL;
    }
    Prog *P = prog_find(d->vs_key);
    if (P) {
        P->used = G.frame;
    }
    return P;
}

/* Las entradas que usa el programa, juntas, al buffer del VAO 2. */
static bool vs_upload(const GpuDraw *d)
{
    unsigned k = (unsigned)__builtin_popcount(d->vs_mask);
    if (!k) {
        k = 1;
    }
    size_t nv = d->vs_pk ? d->vs_pk_n : d->nverts;
    size_t need = nv * k * 4;
    size_t stride = (size_t)k * 16, bytes = need * sizeof(float);
    if (SC.vao != G.vao2) {
        glBindVertexArray(G.vao2);
        SC.vao = G.vao2;
    }
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo2);
    /* etapa 5: el anillo (antes glBufferData con cada dibujo: memoria nueva
     * cada vez). La posición múltiplo del tamaño del vértice: así el dibujo
     * empieza en el vértice pos / stride. Al dar la vuelta, memoria nueva
     * para el anillo entero (lo de antes puede estar todavía en uso). */
    float *o = NULL;
    if (bytes <= RING_SIZE) {
        size_t pos = (G.ring_pos + stride - 1) / stride * stride;
        if (!G.ring_pos || pos + bytes > RING_SIZE) {
            glBufferData(GL_ARRAY_BUFFER, RING_SIZE, NULL, GL_STREAM_DRAW);
            pos = 0;
        }
        o = glMapBufferRange(GL_ARRAY_BUFFER, (GLintptr)pos, (GLsizeiptr)bytes,
                             GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
        if (o) {
            G.draw_first = (GLint)(pos / stride);
            G.ring_pos = pos + bytes;
            if (!G.ring_pos) {
                G.ring_pos = 1;
            }
        }
    }
    bool mapped = o != NULL;
    if (!mapped) {
        if (need > G.vsbuf_n) {
            free(G.vsbuf);
            G.vsbuf = malloc(need * sizeof(float));
            G.vsbuf_n = G.vsbuf ? need : 0;
            if (!G.vsbuf) {
                return false;
            }
        }
        o = G.vsbuf;
    }
    float *o0 = o;
    if (d->vs_pk) { /* ya empaquetados (nv2a_sw) */
        memcpy(o, d->vs_pk, bytes);
    }
    for (unsigned v = 0; !d->vs_pk && v < d->nverts; v++) {
        const float *in = d->vs_in + (size_t)v * 64;
        for (unsigned a = 0; a < 16; a++) {
            if (d->vs_mask & (1u << a)) {
                memcpy(o, in + a * 4, 16);
                o += 4;
            }
        }
    }
    if (mapped) {
        glUnmapBuffer(GL_ARRAY_BUFFER);
    }
    if (G.vao2_mask != d->vs_mask) {
        unsigned at = 0;
        for (unsigned a = 0; a < 16; a++) {
            if (d->vs_mask & (1u << a)) {
                glEnableVertexAttribArray(a);
                glVertexAttribPointer(a, 4, GL_FLOAT, GL_FALSE, (GLsizei)(k * 16), (const void *)(uintptr_t)(at * 16));
                at++;
            } else {
                glDisableVertexAttribArray(a);
            }
        }
        G.vao2_mask = d->vs_mask;
    }
    if (!mapped) {
        G.ring_pos = 0; /* el anillo se rehace la próxima vez */
        G.draw_first = 0;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, o0, GL_STREAM_DRAW);
    }
    return true;
}

/* Índices fijos para quads (8) y tiras de quads (9) hasta n vértices: se hacen
 * una vez (antes se subían con cada dibujo). */
static bool quad_ibo(int which, uint32_t n)
{
    if (!G.qibo[which]) {
        glGenBuffers(1, &G.qibo[which]);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.qibo[which]);
    if (G.qibo_n[which] >= n) {
        return true;
    }
    uint32_t cap = 4096;
    while (cap < n) {
        cap *= 2;
    }
    size_t need = (size_t)cap * 3;
    uint32_t *idx = malloc(need * 4);
    if (!idx) {
        return false;
    }
    size_t k = 0;
    if (which == 0) {
        for (uint32_t i = 0; i + 3 < cap; i += 4) {
            uint32_t q[6] = {i, i + 1, i + 2, i, i + 2, i + 3};
            memcpy(&idx[k], q, sizeof(q));
            k += 6;
        }
    } else {
        for (uint32_t i = 0; i + 3 < cap; i += 2) {
            uint32_t q[6] = {i, i + 1, i + 3, i, i + 3, i + 2};
            memcpy(&idx[k], q, sizeof(q));
            k += 6;
        }
    }
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(k * 4), idx, GL_STATIC_DRAW);
    free(idx);
    G.qibo_n[which] = cap;
    return true;
}

/* v0.18.70: en una dirección puede haber varias (ver surf_get): la última en la que se dibujó. */
static int surf_find(uint32_t pa)
{
    int best = -1;
    for (int i = 0; i < MAX_SURF; i++) {
        if (G.surf[i].tex && G.surf[i].pa == pa && (best < 0 || G.surf[i].seq > G.surf[best].seq)) {
            best = i;
        }
    }
    return best;
}

/* v0.18.65: en la misma dirección puede haber una lineal y otra con swizzle
 * (Halo 2 usa la misma memoria de las dos formas en pasos distintos): se
 * guardan las dos y cada una se busca por su tipo (si no, cambiar de una a
 * otra la pasaba a la RAM esperando cada vez). */
static int surf_find_t(uint32_t pa, bool swz)
{
    int best = -1;
    for (int i = 0; i < MAX_SURF; i++) {
        if (G.surf[i].tex && G.surf[i].pa == pa && G.surf[i].swz == swz &&
            (best < 0 || G.surf[i].seq > G.surf[best].seq)) {
            best = i;
        }
    }
    return best;
}

/* Se dibujó en la superficie: la GPU tiene lo nuevo, y lo que tuvieran las
 * otras de la misma dirección ya no vale (no hay que pasarlo a la RAM). */
static void surf_wrote(Surf *s)
{
    s->dirty = true;
    s->turno = g_flip_turno;
    s->seq = ++g_surf_seq;
    if (s->alias) {
        for (int j = 0; j < MAX_SURF; j++) {
            if (&G.surf[j] != s && G.surf[j].tex && G.surf[j].pa == s->pa) {
                G.surf[j].dirty = false;
            }
        }
    }
}

/* Etapa 5: qué textura tiene cada unidad (para no volver a ponerla en cada
 * dibujo: cada glBindTexture hace que el driver revalide las texturas). */
static int g_unit;
static GLuint g_bound[8][2];

static void tex_unit(int u)
{
    if (g_unit != u) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)u);
        g_unit = u;
    }
}

static void tex_bind(GLenum target, GLuint tex)
{
    int k = target == GL_TEXTURE_CUBE_MAP ? 1 : 0;
    if (g_bound[g_unit][k] != tex) {
        glBindTexture(target, tex);
        g_bound[g_unit][k] = tex;
    }
}

static void tex_del(GLuint *tex)
{
    for (int u = 0; u < 8; u++) {
        for (int k = 0; k < 2; k++) {
            if (g_bound[u][k] == *tex) {
                g_bound[u][k] = 0;
            }
        }
    }
    glDeleteTextures(1, tex);
}

/* Etapa 5: el cuadro terminado se lee a un PBO sin esperar a la GPU (antes
 * glReadPixels a la RAM paraba todo hasta que la GPU acababa el cuadro); se
 * copia a la RAM cuando la GPU terminó (o cuando alguien necesita la RAM). */
static struct {
    GLuint pbo;
    size_t cap;
    GLsync fence;
    bool on;
    uint32_t pa, bytes, turno;
    /* etapa 5: glReadPixels tardaba ~14 ms por cuadro en la Switch. Se prueban
     * dos formas (0: BGRA como la RAM del Xbox; 1: RGBA, el formato de la
     * textura, y R/B se cambian en la CPU al copiar) y se queda la más rápida. */
    bool swz;         /* lo que viene en camino está en RGBA */
    int mode;         /* -1: probando */
    unsigned tries[2];
    uint64_t t[2];
    /* etapa 5: en la Switch glReadPixels tardaba 34-38 ms por cuadro aun con
     * el PBO (el driver espera a la GPU y copia con la CPU). Un compute
     * shader copia la textura al búfer en la GPU, ya en BGRA, sin esperar:
     * el hilo de la GPU sigue con el cuadro siguiente. La primera vez se
     * compara con glReadPixels; si no da lo mismo, no se usa. */
    GLuint cs, ssbo, ssbo2; /* ssbo2: para las lecturas que el juego espera */
    size_t scap, scap2;
    int cs_state;     /* 0: sin probar, 1: se usa, -1: no hay o no dio lo mismo */
    bool via_cs;      /* lo que viene en camino está en el búfer del compute */
} RB = {.mode = -1};

static const char k_cs_read[] =
    "#version 430\n"
    "layout(local_size_x = 16, local_size_y = 8) in;\n"
    "layout(binding = 7) uniform sampler2D src;\n"
    "layout(std430, binding = 0) writeonly buffer Out { uint px[]; };\n"
    "void main() {\n"
    "    ivec2 sz = textureSize(src, 0);\n"
    "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (p.x >= sz.x || p.y >= sz.y) return;\n"
    "    px[p.y * sz.x + p.x] = packUnorm4x8(texelFetch(src, p, 0).bgra);\n"
    "}\n";

static bool cs_make(void)
{
    if (!p_glDispatchCompute || !p_glMemoryBarrier || !p_glBindBufferBase) {
        return false;
    }
#ifndef __SWITCH__
    if (getenv("XBOXNX_NO_CS")) { /* replay: comparar con el camino de antes */
        return false;
    }
#endif
    GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    if (!sh) {
        return false;
    }
    const char *src = k_cs_read;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(sh);
        return false;
    }
    GLuint pr = glCreateProgram();
    glAttachShader(pr, sh);
    glLinkProgram(pr);
    glDeleteShader(sh);
    glGetProgramiv(pr, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(pr);
        return false;
    }
    RB.cs = pr;
    return true;
}

/* La superficie s a un búfer del compute (en la GPU, sin esperar). */
static bool cs_dispatch_to(const Surf *s, size_t bytes, GLuint *buf, size_t *cap)
{
    if (!RB.cs && !cs_make()) {
        RB.cs_state = -1;
        return false;
    }
    if (!*buf) {
        glGenBuffers(1, buf);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, *buf);
    if (*cap < bytes) {
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_READ);
        *cap = bytes;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, *buf);
    tex_unit(7);
    tex_bind(GL_TEXTURE_2D, s->tex);
    glUseProgram(RB.cs);
    p_glDispatchCompute((GLuint)(s->w + 15) / 16, (GLuint)(s->h + 7) / 8, 1);
    p_glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT); /* para leerlo con glMapBufferRange */
    tex_bind(GL_TEXTURE_2D, 0); /* que no quede puesta mientras se dibuja en ella */
    glUseProgram(0);
    SC.valid = false; /* el programa puesto cambió */
    return true;
}

static bool cs_dispatch(const Surf *s, size_t bytes) { return cs_dispatch_to(s, bytes, &RB.ssbo, &RB.scap); }

/* La primera vez: el compute y glReadPixels, ¿dan lo mismo? Deja la
 * superficie en la RAM (con lo de glReadPixels, que siempre vale). */
static void cs_check(Surf *s, size_t bytes)
{
    uint8_t *ref = malloc(bytes);
    if (!ref) {
        RB.cs_state = -1;
        return;
    }
    bool sent = cs_dispatch(s, bytes);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glReadPixels(0, 0, s->w, s->h, GL_BGRA, GL_UNSIGNED_BYTE, ref);
    bool same = false;
    if (sent) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, RB.ssbo);
        const void *p = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)bytes, GL_MAP_READ_BIT);
        same = p && memcmp(p, ref, bytes) == 0;
        if (p) {
            glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    RB.cs_state = same ? 1 : -1;
    G.st.rp_cs = same ? 1 : sent ? 2 : 3;
    memcpy(G.ram + s->pa, ref, bytes);
    free(ref);
    s->dirty = false;
    G.st.flushes++;
}

static void rb_finish_(bool wait);

static void rb_finish(bool wait)
{
    if (!RB.on) {
        return;
    }
    uint64_t t0 = now_ns();
    ZONE_SET(Z_READ);
    rb_finish_(wait);
    ZONE_END();
    G.st.ns_read += now_ns() - t0;
}

static void rb_finish_(bool wait)
{
    uint64_t tw = now_ns();
    GLenum r = glClientWaitSync(RB.fence, GL_SYNC_FLUSH_COMMANDS_BIT, wait ? 2000000000ull : 0);
    G.st.ns_rwait += now_ns() - tw;
    if (!wait && r == GL_TIMEOUT_EXPIRED) {
        return;
    }
    uint64_t tc = now_ns();
    glDeleteSync(RB.fence);
    RB.on = false;
    GLenum tgt = RB.via_cs ? GL_SHADER_STORAGE_BUFFER : GL_PIXEL_PACK_BUFFER;
    glBindBuffer(tgt, RB.via_cs ? RB.ssbo : RB.pbo);
    const void *p = glMapBufferRange(tgt, 0, (GLsizeiptr)RB.bytes, GL_MAP_READ_BIT);
    if (p && G.ram && (uint64_t)RB.pa + RB.bytes <= G.ram_size && gpu_ram_entra(RB.pa, RB.bytes, RB.turno)) {
        if (RB.swz && !RB.via_cs) { /* RGBA -> BGRA (como la RAM del Xbox) */
            const uint32_t *src = p;
            uint32_t *dst = (uint32_t *)(void *)(G.ram + RB.pa);
            for (uint32_t k = 0, n = RB.bytes / 4; k < n; k++) {
                uint32_t v = src[k];
                dst[k] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
            }
        } else {
            memcpy(G.ram + RB.pa, p, RB.bytes);
        }
        gpu_ram_sale();
    }
    if (p) {
        glUnmapBuffer(tgt);
    }
    glBindBuffer(tgt, 0);
    G.st.ns_rcopy += now_ns() - tc;
}

/* Lo que la GPU ya terminó, a la RAM, sin esperar (antes de mostrar la pantalla). */
static void impl_readback_poll(void)
{
    if (g_vk) {
#if defined(XBOXNX_VULKAN)
        gvk_query_poll();
#endif
        return;
    }
    if (G.ready) {
        rb_finish(false);
    }
}

/* La superficie i a la RAM sin esperar: al PBO, y a la RAM luego. */
static void surf_flush(int i);
static void surf_flush_async(int i)
{
    Surf *s = &G.surf[i];
    if (!s->dirty || !G.ram) {
        return;
    }
    if (s->swz) {
        surf_flush(i);
        return;
    }
    rb_finish(true); /* la anterior primero */
    gp_mark(s->pa, s->w, s->h, GP_READ);
    uint64_t end = (uint64_t)s->pa + (uint64_t)s->pitch * (uint64_t)s->h;
    if (end > G.ram_size) {
        s->dirty = false;
        return;
    }
    size_t bytes = (size_t)s->pitch * (size_t)s->h;
#ifndef __SWITCH__
    if (RB.cs_state == 0 && getenv("XBOXNX_CS_TRUST") && (RB.cs || cs_make())) {
        RB.cs_state = 1; /* replay: probar el camino de siempre, sin la comparación */
    }
#endif
    if (RB.cs_state == 0) {
        cs_check(s, bytes);
        if (!s->dirty) {
            return; /* ya está en la RAM */
        }
    }
    if (RB.cs_state > 0) {
        uint64_t t0 = now_ns();
        cs_dispatch(s, bytes);
        G.st.ns_rp += now_ns() - t0;
        RB.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        RB.on = RB.fence != NULL;
        RB.via_cs = true;
        RB.swz = false;
        RB.pa = s->pa;
        RB.turno = s->turno;
        RB.bytes = (uint32_t)bytes;
        s->dirty = false;
        G.st.flushes++;
        return;
    }
    RB.via_cs = false;
    if (!RB.pbo) {
        glGenBuffers(1, &RB.pbo);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, RB.pbo);
    if (RB.cap < bytes) {
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)bytes, NULL, GL_STREAM_READ);
        RB.cap = bytes;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
    SC.valid = false;
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(s->pitch / 4));
    int m = RB.mode >= 0 ? RB.mode : (int)((RB.tries[0] + RB.tries[1]) & 1);
#ifndef __SWITCH__
    if (getenv("XBOXNX_RP")) { /* replay: probar una forma en particular */
        m = atoi(getenv("XBOXNX_RP")) & 1;
    }
#endif
    uint64_t t0 = now_ns();
    glReadPixels(0, 0, s->w, s->h, m ? GL_RGBA : GL_BGRA, GL_UNSIGNED_BYTE, (void *)0);
    uint64_t dt = now_ns() - t0;
    G.st.ns_rp += dt; /* si es grande, el driver espera a la GPU aquí (no es asíncrono) */
    RB.swz = m == 1;
    if (RB.mode < 0) {
        RB.tries[m]++;
        RB.t[m] += dt;
        if (RB.tries[0] >= 20 && RB.tries[1] >= 20) {
            RB.mode = RB.t[1] < RB.t[0] ? 1 : 0;
            G.st.rp_mode = RB.mode + 1;
            G.st.rp_us[0] = (unsigned)(RB.t[0] / RB.tries[0] / 1000);
            G.st.rp_us[1] = (unsigned)(RB.t[1] / RB.tries[1] / 1000);
        }
    }
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    RB.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    RB.on = RB.fence != NULL;
    RB.pa = s->pa;
    RB.turno = s->turno;
    RB.bytes = (uint32_t)bytes;
    s->dirty = false;
    G.st.flushes++;
}

static int g_sfl_why = 3; /* por qué se lee la superficie (GpuStats.sfl_why) */

static void surf_flush(int i)
{
    Surf *s = &G.surf[i];
    if (RB.on && s->pa < RB.pa + RB.bytes && RB.pa < s->pa + s->pitch * (uint32_t)s->h) {
        rb_finish(true); /* lo que venía en camino, antes (si no, lo pisaría después) */
    }
    if (!s->dirty || !G.ram) {
        return;
    }
    uint64_t end = (uint64_t)s->pa + (uint64_t)s->pitch * (uint64_t)s->h;
    if (end > G.ram_size) {
        s->dirty = false;
        return;
    }
    if (!gpu_ram_entra(s->pa, s->pitch * (uint32_t)s->h, s->turno)) { /* v0.20.57: ahí ya hay otra cosa */
        s->dirty = false;
        return;
    }
    uint64_t t0 = now_ns();
    size_t bytes = (size_t)s->pitch * (size_t)s->h;
    G.st.sflushes++;
    G.st.sfl_why[g_sfl_why <= 4 ? g_sfl_why : 3]++;
    int zprev = g_zone;
    g_zone = Z_READ; /* en el perfil: "leer cuadro", no lo que la pidió */
    /* etapa 5: también aquí por el compute (glReadPixels tardaba ~35 ms en la
     * Switch: cuando una textura usa lo dibujado en otro formato, o cambia
     * una superficie, el hilo de la GPU se quedaba esperando) */
    if (RB.cs_state > 0 && cs_dispatch_to(s, bytes, &RB.ssbo2, &RB.scap2)) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, RB.ssbo2);
        const void *p = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)bytes, GL_MAP_READ_BIT);
        if (p) {
            if (s->swz) {
                uint32_t *lin = sz_tmp(bytes);
                if (lin) {
                    memcpy(lin, p, bytes);
                    sz_copy((uint32_t *)(void *)(G.ram + s->pa), lin, s->w, s->h, true);
                }
            } else {
                memcpy(G.ram + s->pa, p, bytes);
            }
            glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (p) {
            s->dirty = false;
            G.st.flushes++;
            G.st.ns_sflush += now_ns() - t0;
            g_zone = zprev;
            gpu_ram_sale();
            return;
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fbo);
    SC.valid = false; /* la caché de estado de impl_draw ya no vale */
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(s->pitch / 4));
    uint32_t *lin = s->swz ? sz_tmp(bytes) : NULL;
    if (s->swz && lin) {
        glReadPixels(0, 0, s->w, s->h, GL_BGRA, GL_UNSIGNED_BYTE, lin);
        sz_copy((uint32_t *)(void *)(G.ram + s->pa), lin, s->w, s->h, true);
    } else if (!s->swz) {
        glReadPixels(0, 0, s->w, s->h, GL_BGRA, GL_UNSIGNED_BYTE, G.ram + s->pa);
    }
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    s->dirty = false;
    G.st.flushes++;
    G.st.ns_sflush += now_ns() - t0;
    g_zone = zprev;
    gpu_ram_sale();
}

static void surf_upload(Surf *s)
{
    uint64_t end = (uint64_t)s->pa + (uint64_t)s->pitch * (uint64_t)s->h;
    tex_bind(GL_TEXTURE_2D, s->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(s->pitch / 4));
    const void *src = G.ram && end <= G.ram_size ? G.ram + s->pa : NULL;
    if (src && s->swz) { /* de la RAM con swizzle a lineal */
        uint32_t *lin = sz_tmp((size_t)s->pitch * (size_t)s->h);
        if (lin && sz_copy((uint32_t *)(void *)(G.ram + s->pa), lin, s->w, s->h, false)) {
            src = lin;
        } else {
            src = NULL;
        }
    }
    glTexImage2D(GL_TEXTURE_2D, 0, s->fmt == 8 ? GL_RGBA8 : GL_RGB8, s->w, s->h, 0, GL_BGRA, GL_UNSIGNED_BYTE, src);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    G.st.uploads++;
}

static void surf_free(int i)
{
    Surf *s = &G.surf[i];
    surf_flush(i);
    for (int f = 0; f < MAX_FBO; f++) {
        if (G.fbo[f].fbo && G.fbo[f].surf == i) {
            glDeleteFramebuffers(1, &G.fbo[f].fbo);
            G.fbo[f].fbo = 0;
        }
    }
    glDeleteFramebuffers(1, &s->fbo);
    tex_del(&s->tex);
    memset(s, 0, sizeof(*s));
}

/* La superficie de color en pa (la crea o la agranda). */
static int surf_get(uint32_t pa, uint32_t pitch, int h, unsigned fmt, bool swz)
{
    int w = (int)(pitch / 4);
    /* v0.18.70: Halo 2 usa la misma memoria para destinos de otro ancho
     * (128x128, luego 160x120, y de vuelta): cada cambio pasaba la anterior a
     * la RAM esperando a la GPU (~45 ms, hasta 200 veces cada 30 s) para
     * subirla otra vez con el ancho nuevo, donde es basura. Ahora se guarda
     * una por cada ancho (y alto, si va con swizzle) y cada una se busca por
     * el suyo; la última en la que se dibujó es la que vale para la RAM
     * (surf_wrote). Con el mismo ancho, más alta o de otro formato, como
     * antes: a la RAM y de nuevo (ahí lo dibujado sí sigue valiendo). */
    int i = -1;
    bool others = false;
    for (int j = 0; j < MAX_SURF; j++) {
        const Surf *q = &G.surf[j];
        if (!q->tex || q->pa != pa) {
            continue;
        }
        if (q->swz == swz && q->pitch == pitch && (!swz || q->h == h)) {
            i = j;
        } else {
            others = true;
        }
    }
    if (i >= 0) {
        Surf *s = &G.surf[i];
        if (s->h >= h && s->fmt == fmt) {
            s->used = G.frame;
            return i;
        }
        G.st.sfl_chg_pa = pa;
        G.st.sfl_chg_old = (s->pitch / 4) << 16 | (uint32_t)s->h | (s->swz ? 0x8000u : 0);
        G.st.sfl_chg_new = (pitch / 4) << 16 | (uint32_t)h | (swz ? 0x8000u : 0);
        g_sfl_why = 3;
        surf_free(i); /* más alta o de otro formato: a la RAM y de nuevo */
    }
    if (others) {
        G.st.surf_alias++;
    }
    int best = -1;
    for (i = 0; i < MAX_SURF; i++) {
        if (!G.surf[i].tex) {
            best = i;
            break;
        }
        if (best < 0 || G.surf[i].used < G.surf[best].used) {
            best = i;
        }
    }
    if (G.surf[best].tex) {
        g_sfl_why = 4; /* sin lugar: se echa la menos usada */
        surf_free(best);
        g_sfl_why = 3;
    }
    Surf *s = &G.surf[best];
    s->pa = pa;
    s->pitch = pitch;
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->swz = swz;
    s->used = G.frame;
    s->alias = false;
    s->seq = 0;
    for (int j = 0; j < MAX_SURF; j++) { /* las demás de la misma dirección (best todavía sin textura) */
        if (G.surf[j].tex && G.surf[j].pa == pa) {
            G.surf[j].alias = true;
            s->alias = true;
        }
    }
    glGenTextures(1, &s->tex);
    tex_bind(GL_TEXTURE_2D, s->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    surf_upload(s);
    glGenFramebuffers(1, &s->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    SC.valid = false; /* la caché de estado de impl_draw ya no vale */
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    G.st.surfaces++;
    return best;
}

static int zeta_get(uint32_t pa, uint32_t zpitch, int w, int h)
{
    int best = -1;
    for (int i = 0; i < MAX_ZETA; i++) {
        Zeta *z = &G.zeta[i];
        if (z->rb && z->pa == pa) {
            if (z->w >= w && z->h >= h) {
                z->used = G.frame;
                return i;
            }
            best = i; /* más grande: de nuevo */
            break;
        }
    }
    if (best < 0) {
        for (int i = 0; i < MAX_ZETA; i++) {
            if (!G.zeta[i].rb) {
                best = i;
                break;
            }
            if (best < 0 || G.zeta[i].used < G.zeta[best].used) {
                best = i;
            }
        }
    }
    Zeta *z = &G.zeta[best];
    if (z->rb) {
        for (int f = 0; f < MAX_FBO; f++) {
            if (G.fbo[f].fbo && G.fbo[f].zeta == best) {
                glDeleteFramebuffers(1, &G.fbo[f].fbo);
                G.fbo[f].fbo = 0;
            }
        }
        glDeleteRenderbuffers(1, &z->rb);
    }
    z->pa = pa;
    z->zpitch = zpitch;
    z->w = w;
    z->h = h;
    z->used = G.frame;
    glGenRenderbuffers(1, &z->rb);
    glBindRenderbuffer(GL_RENDERBUFFER, z->rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    z->pend = true;
    z->pend_z = 1.0;
    z->pend_s = 0;
    return best;
}

static GLuint fbo_get(int si, int zi)
{
    for (int f = 0; f < MAX_FBO; f++) {
        if (G.fbo[f].fbo && G.fbo[f].surf == si && G.fbo[f].zeta == zi) {
            return G.fbo[f].fbo;
        }
    }
    if (zi < 0) {
        return G.surf[si].fbo;
    }
    int slot = -1;
    for (int f = 0; f < MAX_FBO; f++) {
        if (!G.fbo[f].fbo) {
            slot = f;
            break;
        }
    }
    if (slot < 0) {
        slot = (int)(G.frame % MAX_FBO);
        glDeleteFramebuffers(1, &G.fbo[slot].fbo);
    }
    Fbo *o = &G.fbo[slot];
    o->surf = si;
    o->zeta = zi;
    glGenFramebuffers(1, &o->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, o->fbo);
    SC.valid = false; /* la caché de estado de impl_draw ya no vale */
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, G.surf[si].tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, G.zeta[zi].rb);
    Zeta *z = &G.zeta[zi];
    if (z->pend) {
        z->pend = false;
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        if (p_glStencilMask) {
            p_glStencilMask(0xFF);
        }
        glClearDepth(z->pend_z);
        glClearStencil(z->pend_s);
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }
    return o->fbo;
}

/* Las superficies con datos nuevos que se cruzan con [pa, pa+len): a la RAM. */
static void flush_range(uint32_t pa, uint32_t len)
{
    if (RB.on && pa < RB.pa + RB.bytes && RB.pa < pa + len) {
        rb_finish(true); /* alguien va a leer esa RAM */
    }
    for (int i = 0; i < MAX_SURF; i++) {
        Surf *s = &G.surf[i];
        if (s->tex && s->dirty && pa < s->pa + s->pitch * (uint32_t)s->h && s->pa < pa + len) {
            g_sfl_why = 0;
            surf_flush(i);
            g_sfl_why = 3;
            G.st.sfl_surf_pa = s->pa;
            G.st.sfl_surf_wh = (uint32_t)s->w << 16 | (uint32_t)s->h;
            G.st.sfl_surf_pitch = s->pitch;
        }
    }
}

static void impl_flush_surface(uint32_t pa)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        gvk_flush_surface(pa);
        return;
    }
#endif
    if (!G.ready) {
        return;
    }
    for (int i = 0; i < MAX_SURF; i++) {
        if (G.surf[i].tex && G.surf[i].pa == pa) {
            g_sfl_why = 1;
            surf_flush(i);
            g_sfl_why = 3;
        }
    }
}

static void impl_flush_surface_async(uint32_t pa, uint32_t turno)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        gvk_flush_surface_async(pa, turno);
        return;
    }
#endif
    if (!G.ready) {
        return;
    }
    g_flip_turno = turno;
    int i = surf_find_t(pa, false); /* lo que se muestra: lineal */
    if (i < 0) {
        i = surf_find(pa);
    }
    if (i >= 0) {
        surf_flush_async(i);
    }
}

static void impl_flush_all(void)
{
    if (g_vk) {
        return;
    }
    if (!G.ready) {
        return;
    }
    rb_finish(true);
    g_sfl_why = 2;
    for (int i = 0; i < MAX_SURF; i++) {
        if (G.surf[i].tex) {
            surf_flush(i);
        }
    }
    g_sfl_why = 3;
}

static void impl_invalidate(uint32_t pa, uint32_t len)
{
    if (g_vk) {
        (void)pa, (void)len;
        return;
    }
    if (!G.ready) {
        return;
    }
    for (int i = 0; i < MAX_SURF; i++) {
        Surf *s = &G.surf[i];
        if (s->tex && pa < s->pa + s->pitch * (uint32_t)s->h && s->pa < pa + len) {
            s->dirty = false; /* la RAM manda */
            surf_upload(s);
        }
    }
    for (int i = 0; i < MAX_TEX; i++) {
        if (G.tex[i].tex && G.tex[i].addr >= pa && G.tex[i].addr < pa + len) {
            G.tex[i].checked = 0;
        }
    }
}

/* ------------------------------------------------------------ texturas */

static uint64_t hash_bytes(const uint8_t *p, uint32_t n)
{
    uint64_t h = 1469598103934665603ull ^ n;
    if (!p) {
        return h;
    }
    /* las grandes, una de cada 8 palabras (basta para notar un cambio) */
    uint32_t step = n > 65536 ? 64 : 8;
    for (uint32_t i = 0; i + 8 <= n; i += step) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}

/* el modo de dirección como lo pone wrap_mode: 1 wrap, 2 mirror, 0 clamp */
static unsigned wkey(unsigned a) { return a == 1 ? 1u : a == 2 ? 2u : 0u; }

static void wrap_mode(GLenum target, unsigned au, unsigned av)
{
    GLint ws = au == 1 ? GL_REPEAT : au == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE;
    GLint wt = av == 1 ? GL_REPEAT : av == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE;
    glTexParameteri(target, GL_TEXTURE_WRAP_S, ws);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, wt);
}

/* La textura de GL de una etapa (subida o tomada de una superficie);
 * *scale: por cuánto multiplicar las coordenadas. */
static GLuint tex_get(const GpuTex *t, float scale[2])
{
    scale[0] = scale[1] = 1;
    if (t->linear) {
        int si = surf_find_t(t->addr, false);
        if (si >= 0 && !t->cube) {
            Surf *s = &G.surf[si];
            s->used = G.frame;
            scale[0] = 1.0f / (float)s->w;
            scale[1] = 1.0f / (float)s->h;
            tex_bind(GL_TEXTURE_2D, s->tex);
            uint8_t key = (uint8_t)(1 + ((t->bilinear ? 1 : 0) | wkey(t->au) << 1 | wkey(t->av) << 3));
            if (s->params != key) { /* etapa 5: solo si cambió (cada llamada hace revalidar al driver) */
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, t->bilinear ? GL_LINEAR : GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t->bilinear ? GL_LINEAR : GL_NEAREST);
                wrap_mode(GL_TEXTURE_2D, t->au, t->av);
                s->params = key;
            }
            return s->tex;
        }
        scale[0] = 1.0f / (float)t->w;
        scale[1] = 1.0f / (float)t->h;
    } else if (!t->cube) {
        /* v0.18.65: una textura con swizzle sobre una superficie con
         * swizzle del mismo tamaño y formato: la textura de la GPU directo
         * (antes: a la RAM, esperando, y de vuelta) */
        int si = surf_find_t(t->addr, true);
        if (si >= 0) {
            Surf *s = &G.surf[si];
            bool fmt_ok = (t->fmt == 0x06 && s->fmt == 8) || (t->fmt == 0x07 && s->fmt != 8);
            if (s->swz && fmt_ok && s->w == (int)t->w && s->h == (int)t->h) {
                s->used = G.frame;
                tex_bind(GL_TEXTURE_2D, s->tex);
                uint8_t key = (uint8_t)(1 + ((t->bilinear ? 1 : 0) | wkey(t->au) << 1 | wkey(t->av) << 3));
                if (s->params != key) {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, t->bilinear ? GL_LINEAR : GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t->bilinear ? GL_LINEAR : GL_NEAREST);
                    wrap_mode(GL_TEXTURE_2D, t->au, t->av);
                    s->params = key;
                }
                G.st.swz_direct++;
                return s->tex;
            }
        }
    }
    uint64_t sf0 = G.st.sfl_why[0];
    flush_range(t->addr, t->bytes);
    if (G.st.sfl_why[0] != sf0) { /* un ejemplo: qué textura pidió lo dibujado */
        G.st.sfl_tex_addr = t->addr;
        G.st.sfl_tex_fmt = t->fmt | (t->cube ? 0x10000u : 0u);
        G.st.sfl_tex_wh = t->w << 16 | t->h;
        G.st.sfl_tex_linear = t->linear;
    }
    GLenum target = t->cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    int hit = -1, free_i = -1, old = -1;
    for (int i = 0; i < MAX_TEX; i++) {
        TexEnt *e = &G.tex[i];
        if (!e->tex) {
            if (free_i < 0) {
                free_i = i;
            }
            continue;
        }
        if (e->addr == t->addr && e->fmt == t->fmt && e->w == t->w && e->h == t->h && e->cube == t->cube) {
            hit = i;
            break;
        }
        if (old < 0 || e->used < G.tex[old].used) {
            old = i;
        }
    }
    TexEnt *e;
    if (hit >= 0) {
        e = &G.tex[hit];
    } else {
        int i = free_i >= 0 ? free_i : old;
        e = &G.tex[i];
        if (e->tex) {
            tex_del(&e->tex);
        }
        memset(e, 0, sizeof(*e));
        e->addr = t->addr;
        e->fmt = t->fmt;
        e->w = t->w;
        e->h = t->h;
        e->cube = t->cube;
        glGenTextures(1, &e->tex);
        G.st.textures++;
    }
    e->used = G.frame;
    tex_bind(target, e->tex);
    if (e->checked != G.frame || !e->valid) {
        uint64_t h = hash_bytes(t->data, t->bytes) ^ (hash_bytes(t->pal, t->pal_bytes) * 31);
        e->checked = G.frame;
        if (!e->valid || h != e->hash) {
            uint64_t tt = now_ns();
            int zt = g_zone;
            g_zone = Z_TEX;
            size_t need = (size_t)t->w * t->h;
            if (need > G.scratch_n) {
                free(G.scratch);
                G.scratch = malloc(need * 4);
                G.scratch_n = G.scratch ? need : 0;
            }
            if (!G.scratch) {
                return 0;
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            for (int f = 0; f < (t->cube ? 6 : 1); f++) {
                t->decode(t->ctx, f, G.scratch);
                glTexImage2D(t->cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f : GL_TEXTURE_2D, 0, GL_RGBA8,
                             (GLsizei)t->w, (GLsizei)t->h, 0, GL_BGRA, GL_UNSIGNED_BYTE, G.scratch);
                G.st.upload_bytes += need * 4;
            }
            /* v0.18.74: una que cambia a menudo (el video del menú, efectos
             * dibujados por la CPU) no lleva niveles reducidos: hacerlos en
             * cada cambio llenaba el hilo de la GPU (los menús iban a 4-7 FPS) */
            if (e->valid && G.frame - e->up_frame < 30) {
                e->dyn = e->dyn < 255 ? (uint8_t)(e->dyn + 1) : 255;
            } else if (e->dyn && G.frame - e->up_frame > 600) {
                e->dyn = 0;
            }
            e->up_frame = G.frame;
            e->hash = h;
            e->valid = true;
            e->mips = false;
            G.st.uploads++;
            G.st.ns_tex += now_ns() - tt;
            g_zone = zt;
        }
    }
    /* v0.18.70: los niveles reducidos de la textura (el juego pide filtrar
     * con ellos casi todas: sin ellos, lo lejano se veía con granos y
     * brillos que saltan). Los hace la GPU una vez por textura subida. */
    unsigned mip = t->cube || !p_glGenerateMipmap || e->dyn >= 2 ? 0u : t->mip;
    if (mip && !e->mips) {
        uint64_t tt = now_ns();
        p_glGenerateMipmap(GL_TEXTURE_2D);
        e->mips = true;
        G.st.mipmaps++;
        G.st.ns_tex += now_ns() - tt;
    }
    unsigned an = mip == 2 && g_aniso_max > 1.0f ? 1u : 0u;
    uint16_t key = (uint16_t)(1 + ((t->bilinear ? 1 : 0) | wkey(t->au) << 1 | wkey(t->av) << 3 | (t->cube ? 32 : 0) |
                                   mip << 6 | an << 8));
    if (e->params != key) { /* etapa 5: solo si cambió */
        GLint minf = t->bilinear ? GL_LINEAR : GL_NEAREST;
        if (mip == 2) {
            minf = t->bilinear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
        } else if (mip == 1) {
            minf = t->bilinear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
        }
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, minf);
        if (g_aniso_max > 1.0f && !t->cube) {
            /* suelos y paredes vistos de lado: hasta 4 muestras a lo largo */
            float a = an ? (g_aniso_max < 4.0f ? g_aniso_max : 4.0f) : 1.0f;
            p_glTexParameterf(target, GL_TEXTURE_MAX_ANISOTROPY_EXT, a);
        }
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, t->bilinear ? GL_LINEAR : GL_NEAREST);
        if (t->cube) {
            glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(target, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        } else {
            wrap_mode(target, t->au, t->av);
        }
        e->params = key;
    }
    return e->tex;
}

/* ------------------------------------------------------------ dibujo */

static GLenum blend_factor(uint32_t f)
{
    switch (f) {
    case 0: case 1:
    case 0x300: case 0x301: case 0x302: case 0x303: case 0x304: case 0x305: case 0x306: case 0x307: case 0x308:
    case 0x8001: case 0x8002: case 0x8003: case 0x8004:
        return f;
    default:
        return 1;
    }
}

static GLenum blend_eq(uint32_t e)
{
    switch (e) {
    case 0x8006: case 0x8007: case 0x8008: case 0x800A: case 0x800B: return e;
    default: return GL_FUNC_ADD;
    }
}

static void argb_vec(uint32_t v, float o[4])
{
    o[0] = ((v >> 16) & 255) / 255.0f, o[1] = ((v >> 8) & 255) / 255.0f, o[2] = (v & 255) / 255.0f;
    o[3] = (v >> 24) / 255.0f;
}

static bool gpu_draw_(const GpuDraw *d);

/* Las pruebas de visibilidad pendientes (una consulta de GL por dibujo). */
#define MAX_Q 512
static GLuint g_q[MAX_Q];
static unsigned g_qn;

static bool impl_draw(const GpuDraw *d)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        return G.on && gvk_draw(d);
    }
#endif
    ZONE_SET(Z_GL_STATE);
    uint64_t t0 = now_ns();
    bool q = d->query && G.on && g_qn < MAX_Q;
    if (q) {
        if (!g_q[g_qn]) {
            glGenQueries(1, &g_q[g_qn]);
        }
        glBeginQuery(GL_SAMPLES_PASSED, g_q[g_qn]);
    }
    bool ok = gpu_draw_(d);
    if (q) {
        glEndQuery(GL_SAMPLES_PASSED);
        if (ok) {
            g_qn++;
        }
    }
    G.st.ns_draw += now_ns() - t0;
    ZONE_END();
    return ok;
}

static uint32_t impl_query_collect(void)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        return gvk_query_collect();
    }
#endif
    if (!G.ready) {
        return 0;
    }
    ZONE_SET(Z_QUERY);
    uint64_t sum = 0, t0 = now_ns();
    for (unsigned i = 0; i < g_qn; i++) {
        GLuint n = 0;
        glGetQueryObjectuiv(g_q[i], GL_QUERY_RESULT, &n);
        sum += n;
    }
    g_qn = 0;
    G.st.queries++;
    G.st.ns_query += now_ns() - t0;
    ZONE_END();
    return sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)sum;
}

static void impl_query_reset(void)
{
    g_qn = 0;
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        gvk_query_reset();
    }
#endif
}

/* Las operaciones del esténcil del NV2A (las de D3D con los valores de GL). */
static GLenum stencil_op(uint32_t v)
{
    switch (v) {
    case 0x0000: return GL_ZERO;
    case 0x1E01: return GL_REPLACE;
    case 0x1E02: return GL_INCR;
    case 0x1E03: return GL_DECR;
    case 0x150A: return GL_INVERT;
    case 0x8507: return GL_INCR_WRAP;
    case 0x8508: return GL_DECR_WRAP;
    default: return GL_KEEP; /* 0x1E00 */
    }
}

/* El tipo de primitiva de GL (los quads ya vienen en triángulos con índices). */
static GLenum prim_mode(unsigned p)
{
    switch (p) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_LOOP;
    case 4: return GL_LINE_STRIP;
    case 6: return GL_TRIANGLE_STRIP;
    case 7:
    case 10: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}

static bool gpu_draw_(const GpuDraw *d)
{
    if (!G.on || !G.ram || d->fmt < 4 || d->fmt > 8 || d->w <= 0 || d->h <= 0) {
        G.st.fallbacks++;
        return false;
    }
    if (d->prim < 1 || d->prim > 10 || d->nverts < (d->prim == 1 ? 1u : d->prim < 5 ? 2u : 3u)) {
        return true;
    }
    if (d->prim < 5) {
        G.st.points_lines++; /* v0.18.70: puntos y líneas (antes no se dibujaban) */
    }
    Prog *P = &G.progs[0];
    g_zone = Z_GL_PROG;
    if (d->vs_in || d->vs_pk) {
        P = vs_prog(d);
        if (!P) {
            return false; /* lo hace la CPU (y luego este mismo camino con los vértices listos) */
        }
    }
    g_zone = Z_GL_TARGET;
    int si = surf_get(d->color_pa, d->pitch, d->swz ? d->swz_h : d->h, d->fmt, d->swz);
    int zi = -1;
    if (d->zfmt && d->zeta_pa) {
        zi = zeta_get(d->zeta_pa, d->zpitch, G.surf[si].w, G.surf[si].h);
    }
    GLuint fbo = fbo_get(si, zi);
    sc_check(); /* fbo_get / zeta_get pueden haber cambiado el estado */
    Surf *s = &G.surf[si];
    gp_mark(s->pa, s->w, s->h, s->swz ? GP_SWZ : GP_DRAW);
    if (SC.fbo != fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        SC.fbo = fbo;
    }
    if (SC.vp[2] != s->w || SC.vp[3] != s->h) {
        glViewport(0, 0, s->w, s->h);
        SC.vp[2] = s->w, SC.vp[3] = s->h;
    }
    sc_cap(GL_SCISSOR_TEST, 1, true);
    int scv[4] = {d->x0, d->y0, d->x1 - d->x0, d->y1 - d->y0};
    if (memcmp(SC.sc, scv, sizeof(scv))) {
        glScissor(scv[0], scv[1], scv[2], scv[3]);
        memcpy(SC.sc, scv, sizeof(scv));
    }
    sc_cap(GL_DEPTH_CLAMP, 2, true);
    g_zone = Z_GL_STATE;
    /* estado */
    if (zi >= 0 && d->dtest) {
        sc_cap(GL_DEPTH_TEST, 4, true);
        GLenum df = d->dfunc >= 0x200 && d->dfunc <= 0x207 ? d->dfunc : 0x207;
        if (SC.dfunc != df) {
            glDepthFunc(df);
            SC.dfunc = df;
        }
        int dm = d->dmask ? 1 : 0;
        if (SC.dmask != dm) {
            glDepthMask(dm ? GL_TRUE : GL_FALSE);
            SC.dmask = dm;
        }
    } else {
        sc_cap(GL_DEPTH_TEST, 4, false);
        if (SC.dmask != 0) {
            glDepthMask(GL_FALSE);
            SC.dmask = 0;
        }
    }
    if (d->cull && (d->cull_face == 0x404 || d->cull_face == 0x405 || d->cull_face == 0x408)) {
        sc_cap(GL_CULL_FACE, 8, true);
        if (SC.cullf != d->cull_face) {
            glCullFace(d->cull_face);
            SC.cullf = d->cull_face;
        }
        /* la y de GL va al revés de la pantalla: el sentido se invierte */
        GLenum ff = d->front_face == 0x900 ? GL_CCW : GL_CW;
        if (SC.frontf != ff) {
            glFrontFace(ff);
            SC.frontf = ff;
        }
    } else {
        sc_cap(GL_CULL_FACE, 8, false);
    }
    if (d->blend) {
        sc_cap(GL_BLEND, 16, true);
        GLenum bs = blend_factor(d->sfac), bd = blend_factor(d->dfac), be = blend_eq(d->beq);
        if (SC.bsrc != bs || SC.bdst != bd) {
            glBlendFuncSeparate(bs, bd, bs, bd);
            SC.bsrc = bs, SC.bdst = bd;
        }
        if (SC.beq != be) {
            glBlendEquation(be);
            SC.beq = be;
        }
        float bc[4];
        argb_vec(d->bcolor, bc);
        if (memcmp(SC.bcol, bc, sizeof(bc))) {
            glBlendColor(bc[0], bc[1], bc[2], bc[3]);
            memcpy(SC.bcol, bc, sizeof(bc));
        }
    } else {
        sc_cap(GL_BLEND, 16, false);
    }
    if (SC.cmask != d->cmask) {
        glColorMask((d->cmask & 0x00010000u) != 0, (d->cmask & 0x00000100u) != 0, (d->cmask & 0x00000001u) != 0,
                    (d->cmask & 0x01000000u) != 0);
        SC.cmask = d->cmask;
    }
    /* v0.18.70: el desplazamiento de profundidad (Halo 2 dibuja así las
     * marcas sobre paredes y suelo, con -200 unidades: sin él quedaban a la
     * misma profundidad que la pared y salían a medias o no salían) */
    if (d->poff && zi >= 0 && p_glPolygonOffset) {
        sc_cap(GL_POLYGON_OFFSET_FILL, 32, true);
        if (SC.poff[0] != d->poff_factor || SC.poff[1] != d->poff_bias) {
            p_glPolygonOffset(d->poff_factor, d->poff_bias);
            SC.poff[0] = d->poff_factor, SC.poff[1] = d->poff_bias;
        }
    } else {
        sc_cap(GL_POLYGON_OFFSET_FILL, 32, false);
    }
    /* y el esténcil (con Z24S8): marcar píxeles y dibujar solo en los marcados */
    if (d->stest && zi >= 0 && d->zfmt == 2 && p_glStencilFunc && p_glStencilOp && p_glStencilMask) {
        sc_cap(GL_STENCIL_TEST, 64, true);
        uint32_t st[7] = {d->sfunc, d->sref & 0xFF, d->sfmask & 0xFF, d->swrite ? d->smask & 0xFF : 0,
                          d->sop_fail, d->sop_zfail, d->sop_zpass};
        if (!SC.st_ok || memcmp(SC.st, st, sizeof(st))) {
            p_glStencilFunc(st[0] >= 0x200 && st[0] <= 0x207 ? st[0] : 0x207, (GLint)st[1], st[2]);
            p_glStencilMask(st[3]);
            p_glStencilOp(stencil_op(st[4]), stencil_op(st[5]), stencil_op(st[6]));
            memcpy(SC.st, st, sizeof(st));
            SC.st_ok = true;
        }
    } else {
        sc_cap(GL_STENCIL_TEST, 64, false);
    }
    /* texturas */
    if (!G.sso && SC.prog != P->prog) {
        prog_use(P);
    }
    g_zone = Z_GL_TEXS;
    GLint tmode[4] = {0}, tcube[4] = {0};
    float tscale[8];
    for (int i = 0; i < 4; i++) {
        const GpuTex *t = &d->tex[i];
        tscale[2 * i] = tscale[2 * i + 1] = 1;
        if (!t->on) {
            continue;
        }
        GpuTex flat; /* v0.20.14: aquí (OpenGL) no hay etapas encadenadas: como antes, la textura plana */
        if (t->cube && t->mode != 3) {
            flat = *t;
            flat.cube = false;
            t = &flat;
        }
        if (t->mode == 5 || t->mode == 0x0A || t->mode == 0x11) {
            continue; /* no leen textura */
        }
        tmode[i] = (GLint)t->mode;
        if (t->mode == 4) {
            continue;
        }
        tex_unit(t->cube ? 4 + i : i);
        GLuint tx = tex_get(t, &tscale[2 * i]);
        if (!tx) {
            tmode[i] = 0;
        }
        tcube[i] = t->cube;
    }
    tex_unit(0);
    if (!SC.valid) { /* tex_get pudo copiar una superficie a la RAM */
        sc_check();
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        SC.fbo = fbo;
        if (!G.sso) {
            prog_use(P);
        }
    }
    g_zone = Z_GL_UNIF;
    /* uniforms (solo los que cambiaron) */
    float vp[4] = {2.0f * (float)(d->ax ? d->ax : 1) / (float)s->w, 2.0f * (float)(d->ay ? d->ay : 1) / (float)s->h, d->zmax > 0 ? 2.0f / d->zmax : 1.0f, d->psize};
    Prog *F = G.sso ? &G.fsp : P; /* de quién son los uniforms del fragment shader */
    if (G.sso) {
        /* v0.18.76: el fragment shader a la medida de estos combiners, si ya está */
        GLuint pipe = P->pipe;
        g_zone = Z_GL_PROG;
        FsX *x = fx_get(d, tmode, tcube);
        if (x) {
            GLuint pp = pipe_pair(P->prog, x->p.prog);
            if (pp) {
                pipe = pp;
                F = &x->p;
                G.st.fsx_draws++;
            }
        }
        g_zone = Z_GL_UNIF;
        if (SC.prog != pipe) {
            if (!SC.nouse) {
                glUseProgram(0); /* con un programa puesto, el pipeline no cuenta */
                SC.nouse = true;
            }
            p_glBindProgramPipeline(pipe);
            SC.prog = pipe;
        }
    }
    GLuint vp_ = P->prog, fp = F->prog;
    if (sc_u(P, 0, vp, sizeof(vp))) pu4fv(vp_, P->u_vp, 1, vp);
    if (sc_u(F, 1, tmode, sizeof(tmode))) pu1iv(fp, F->u_tmode, 4, tmode);
    if (sc_u(F, 2, tcube, sizeof(tcube))) pu1iv(fp, F->u_tcube, 4, tcube);
    if (sc_u(F, 3, tscale, sizeof(tscale))) pu2fv(fp, F->u_tscale, 4, tscale);
    if (sc_u(F, 4, &d->cctl, 4)) pu1ui(fp, F->u_cctl, d->cctl);
    if (sc_u(F, 5, &d->fcw0, 4)) pu1ui(fp, F->u_fcw0, d->fcw0);
    if (sc_u(F, 6, &d->fcw1, 4)) pu1ui(fp, F->u_fcw1, d->fcw1);
    if (sc_u(F, 7, d->c_icw, 32)) pu1uiv(fp, F->u_icw, 8, d->c_icw);
    if (sc_u(F, 8, d->c_ocw, 32)) pu1uiv(fp, F->u_ocw, 8, d->c_ocw);
    if (sc_u(F, 9, d->a_icw, 32)) pu1uiv(fp, F->u_aicw, 8, d->a_icw);
    if (sc_u(F, 10, d->a_ocw, 32)) pu1uiv(fp, F->u_aocw, 8, d->a_ocw);
    if (sc_u(F, 11, d->factor0, 32) | sc_u(F, 12, d->factor1, 32)) {
        float f0[32], f1[32];
        for (int i = 0; i < 8; i++) {
            argb_vec(d->factor0[i], &f0[4 * i]);
            argb_vec(d->factor1[i], &f1[4 * i]);
        }
        pu4fv(fp, F->u_f0, 8, f0);
        pu4fv(fp, F->u_f1, 8, f1);
    }
    if (sc_u(F, 13, &d->fog_color, 4)) {
        float fog[4];
        argb_vec(d->fog_color, fog);
        pu4fv(fp, F->u_fog, 1, fog);
    }
    {
        /* v0.18.70: la niebla (x, y: parámetros; z: con valor absoluto; w: 0
         * sin niebla, 1 lineal, 2 exp, 3 exp2) y las constantes del final */
        float fp4[4] = {d->fog_p[0], d->fog_p[1], 0, 0};
        if (d->fog) {
            uint32_t fm = d->fog_mode;
            fp4[3] = fm == 0x800 || fm == 0x802 ? 2.0f : fm == 0x801 || fm == 0x803 ? 3.0f : 1.0f;
            fp4[2] = fm == 0x802 || fm == 0x803 || fm == 0x804 ? 1.0f : 0.0f;
            /* v0.18.96: sin la niebla de la alfa del especular (ver fx_key) */
        }
        if (sc_u(F, 17, fp4, sizeof(fp4))) pu4fv(fp, F->u_fogp, 1, fp4);
        uint32_t fcs[2] = {d->fc0, d->fc1};
        if (sc_u(F, 18, fcs, sizeof(fcs))) {
            float fc[8];
            argb_vec(d->fc0, &fc[0]);
            argb_vec(d->fc1, &fc[4]);
            pu4fv(fp, F->u_fc, 2, fc);
        }
    }
    {
        int misc[3] = {d->spec ? (d->spec_a1 ? 2 : 1) : 0, d->prim == 1 && d->psprite, (int)akill_mask(d, tmode)};
        if (sc_u(F, 19, misc, sizeof(misc)) && F->u_misc >= 0) {
            pu1iv(fp, F->u_misc, 3, misc);
        }
    }
    int at = d->atest;
    if (sc_u(F, 14, &at, 4)) pu1i(fp, F->u_atest, d->atest);
    if (sc_u(F, 15, &d->afunc, 4)) pu1ui(fp, F->u_afunc, d->afunc);
    if (sc_u(F, 16, &d->aref, 4)) pu1f(fp, F->u_aref, (float)(d->aref & 0xFF));
    /* vértices */
    if (d->vs_in || d->vs_pk) {
        /* solo las c[] que el programa tiene (P->c_n): las demás no las lee */
        int cn = P->c_n;
        if (cn <= 0) {
            P->c_ok = true;
        } else if (!P->c_ok || !P->c_seq) {
            if (!P->c_ok || memcmp(P->c, d->vs_consts, (size_t)cn * 16)) {
                pu4fv(vp_, P->u_c, cn, d->vs_consts);
                memcpy(P->c, d->vs_consts, (size_t)cn * 16);
                G.st.vs_const_vec += (unsigned)cn;
            }
            P->c_ok = true;
        } else {
            /* etapa 5: solo las constantes que cambiaron (el juego cambia unas
             * pocas, las matrices, entre dibujo y dibujo) */
            int first = -1, last = -1;
            for (int k = 0; k < cn; k++) {
                if (memcmp(&P->c[k * 4], &d->vs_consts[k * 4], 16)) {
                    if (first < 0) {
                        first = k;
                    }
                    last = k;
                }
            }
            if (first >= 0) {
                pu4fv(vp_, P->u_c + first, last - first + 1, &d->vs_consts[first * 4]);
                memcpy(&P->c[first * 4], &d->vs_consts[first * 4], (size_t)(last - first + 1) * 16);
                G.st.vs_const_vec += (unsigned)(last - first + 1);
            }
        }
        uint64_t tv = now_ns();
        g_zone = Z_GL_VERT;
        bool up = vs_upload(d);
        g_zone = Z_GL_STATE;
        G.st.ns_vbuf += now_ns() - tv;
        if (!up) {
            return false;
        }
        G.st.vs_draws++;
    } else {
        if (SC.vao != G.vao) {
            glBindVertexArray(G.vao);
            SC.vao = G.vao;
        }
        glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)d->nverts * GPU_VERT_FLOATS * 4, d->verts, GL_STREAM_DRAW);
        G.draw_first = 0;
    }
    unsigned n = d->nverts;
    GLint f0 = G.draw_first;
    g_zone = Z_GL_CALL;
    uint64_t tcall = now_ns();
    if (d->vs_idx && d->vs_nidx) {
        /* etapa 5: con índices (cada vértice una vez): al anillo de índices */
        size_t ib = (size_t)d->vs_nidx * 4;
        if (ib <= IRING_SIZE) {
            if (!G.iring) {
                glGenBuffers(1, &G.iring);
            }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.iring);
            size_t pos = (G.iring_pos + 3) & ~(size_t)3;
            if (!G.iring_pos || pos + ib > IRING_SIZE) {
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, IRING_SIZE, NULL, GL_STREAM_DRAW);
                pos = 0;
            }
            void *ip = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)pos, (GLsizeiptr)ib,
                                        GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (ip) {
                memcpy(ip, d->vs_idx, ib);
                glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                G.iring_pos = pos + ib;
                GLenum mode = prim_mode(d->prim);
                glDrawElementsBaseVertex(mode, (GLsizei)d->vs_nidx, GL_UNSIGNED_INT, (const void *)(uintptr_t)pos, f0);
                surf_wrote(s);
                G.st.draws++;
                G.st.indexed++;
                G.st.ns_call += now_ns() - tcall;
                return true;
            }
            G.iring_pos = 0;
        }
        /* sin anillo: como antes con glBufferData */
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)ib, d->vs_idx, GL_STREAM_DRAW);
        GLenum mode = prim_mode(d->prim);
        glDrawElementsBaseVertex(mode, (GLsizei)d->vs_nidx, GL_UNSIGNED_INT, 0, f0);
        surf_wrote(s);
        G.st.draws++;
        G.st.indexed++;
        G.st.ns_call += now_ns() - tcall;
        return true;
    }
    switch (d->prim) {
    case 1: glDrawArrays(GL_POINTS, f0, (GLsizei)n); break;
    case 2: glDrawArrays(GL_LINES, f0, (GLsizei)(n - n % 2)); break;
    case 3: glDrawArrays(GL_LINE_LOOP, f0, (GLsizei)n); break;
    case 4: glDrawArrays(GL_LINE_STRIP, f0, (GLsizei)n); break;
    case 5: glDrawArrays(GL_TRIANGLES, f0, (GLsizei)(n - n % 3)); break;
    case 6: glDrawArrays(GL_TRIANGLE_STRIP, f0, (GLsizei)n); break;
    case 7:
    case 10: glDrawArrays(GL_TRIANGLE_FAN, f0, (GLsizei)n); break;
    case 8:
    case 9: {
        if (n >= 4 && quad_ibo(d->prim == 8 ? 0 : 1, n)) {
            uint32_t k = d->prim == 8 ? n / 4 * 6 : (n - 2) / 2 * 6;
            glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)k, GL_UNSIGNED_INT, 0, f0);
            break;
        }
        size_t need = (size_t)n * 3;
        if (need > G.idx_n) {
            free(G.idx);
            G.idx = malloc(need * 4);
            G.idx_n = G.idx ? need : 0;
        }
        if (!G.idx) {
            break;
        }
        size_t k = 0;
        if (d->prim == 8) {
            for (uint32_t i = 0; i + 3 < n; i += 4) {
                uint32_t q[6] = {i, i + 1, i + 2, i, i + 2, i + 3};
                memcpy(&G.idx[k], q, sizeof(q));
                k += 6;
            }
        } else {
            for (uint32_t i = 0; i + 3 < n; i += 2) {
                uint32_t q[6] = {i, i + 1, i + 3, i, i + 3, i + 2};
                memcpy(&G.idx[k], q, sizeof(q));
                k += 6;
            }
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, G.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(k * 4), G.idx, GL_STREAM_DRAW);
        glDrawElements(GL_TRIANGLES, (GLsizei)k, GL_UNSIGNED_INT, 0);
        break;
    }
    default: break;
    }
    surf_wrote(s); /* el VAO queda puesto para el dibujo siguiente */
    G.st.draws++;
    G.st.ns_call += now_ns() - tcall;
    return true;
}

/* Etapa 5: borrar sin tirar la caché de estado. Antes cada borrado ponía el
 * FBO de la superficie sola y SC.valid = false, y el dibujo siguiente volvía a
 * mandar todo el estado GL (en Cairo "borrar" + "GL destino" eran ~25% del
 * hilo principal). Ahora, si el FBO puesto ya tiene esa superficie (o ese Z),
 * se borra ahí, y solo se anota lo que cambió (scissor, máscaras). */
static bool fbo_has(GLuint fbo, int si, int zi)
{
    if (fbo == 0xFFFFFFFFu || !fbo) {
        return false;
    }
    if (si >= 0 && zi < 0 && G.surf[si].fbo == fbo) {
        return true;
    }
    for (int f = 0; f < MAX_FBO; f++) {
        if (G.fbo[f].fbo == fbo) {
            return (si < 0 || G.fbo[f].surf == si) && (zi < 0 || G.fbo[f].zeta == zi);
        }
    }
    return false;
}

static void clear_rect(int x0, int y0, int x1, int y1)
{
    sc_cap(GL_SCISSOR_TEST, 1, true);
    int scv[4] = {x0, y0, x1 - x0, y1 - y0};
    if (memcmp(SC.sc, scv, sizeof(scv))) {
        glScissor(scv[0], scv[1], scv[2], scv[3]);
        memcpy(SC.sc, scv, sizeof(scv));
    }
}

static bool impl_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        return G.on && gvk_clear_color(pa, pitch, h, x0, y0, x1, y1, argb, mask);
    }
#endif
    if (!G.on || !G.ram || pitch < 4 || h <= 0) {
        return false;
    }
    bool swz = (mask & 0x10u) != 0; /* v0.18.65: con swizzle (alto entero: 1 << bits 8..11) */
    if (swz) {
        h = 1 << ((mask >> 8) & 0xF);
        mask &= 0xF;
    }
    int si = surf_find_t(pa, swz);
    if (si >= 0 && G.surf[si].pitch == pitch && (!swz || G.surf[si].h == h)) {
        /* ya existe: se borra lo que tiene (antes, si el rectángulo era más
         * alto, se rehacía la superficie entera: a la RAM y de vuelta) */
        if (y1 > G.surf[si].h) {
            y1 = G.surf[si].h;
        }
        if (y0 >= y1) {
            return true;
        }
    } else {
        si = surf_get(pa, pitch, h, si >= 0 ? G.surf[si].fmt : 8, swz);
        G.st.clear_new++;
    }
    Surf *s = &G.surf[si];
    gp_mark(s->pa, s->w, s->h, s->swz ? GP_SWZ : GP_DRAW);
    sc_check();
    if (!fbo_has(SC.fbo, si, -1)) {
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        SC.fbo = s->fbo;
        G.st.clear_bind++;
    }
    clear_rect(x0, y0, x1, y1);
    glColorMask((mask & 4) != 0, (mask & 2) != 0, (mask & 1) != 0, (mask & 8) != 0);
    SC.cmask = 0xFFFFFFFFu; /* el dibujo siguiente pone la suya */
    float c[4];
    argb_vec(argb, c);
    glClearColor(c[0], c[1], c[2], c[3]);
    glClear(GL_COLOR_BUFFER_BIT);
    surf_wrote(s);
    G.st.clears_c++;
    return true;
}

static bool impl_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d)
{
    (void)d;
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        return G.on && gvk_clear_zeta(pa, zpitch, h, x0, y0, x1, y1, value, zfmt, flags, d);
    }
#endif
    if (!G.on || !(flags & 3)) {
        return false;
    }
    int zi = -1;
    for (int i = 0; i < MAX_ZETA; i++) {
        if (G.zeta[i].rb && G.zeta[i].pa == pa) {
            zi = i;
        }
    }
    if (zi < 0) {
        int w = (int)(zpitch / (zfmt == 1 ? 2 : 4));
        zi = zeta_get(pa, zpitch, w, h);
        G.st.clear_new++;
    }
    /* un FBO con cualquier superficie de color y este Z (el puesto, si lo tiene) */
    sc_check();
    GLuint fbo = 0;
    if (fbo_has(SC.fbo, -1, zi)) {
        fbo = SC.fbo;
    } else {
        for (int f = 0; f < MAX_FBO; f++) {
            if (G.fbo[f].fbo && G.fbo[f].zeta == zi) {
                fbo = G.fbo[f].fbo;
            }
        }
    }
    Zeta *z = &G.zeta[zi];
    if (!fbo) { /* aún nadie dibuja con él: se borra al ponerle su primer FBO */
        z->pend = true;
        if (flags & 1) {
            z->pend_z = (zfmt == 1 ? (value & 0xFFFF) / 65535.0 : (value >> 8) / 16777215.0);
        }
        if (flags & 2) {
            z->pend_s = (int)(value & 0xFF);
        }
        return true;
    }
    if (SC.fbo != fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        SC.fbo = fbo;
        G.st.clear_bind++;
    }
    clear_rect(x0, y0, x1, y1);
    GLbitfield bits = 0;
    if (flags & 1) {
        if (SC.dmask != 1) {
            glDepthMask(GL_TRUE);
            SC.dmask = 1;
        }
        double zmax = zfmt == 1 ? 65535.0 : 16777215.0;
        glClearDepth((zfmt == 1 ? (value & 0xFFFF) : (value >> 8)) / zmax);
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if (flags & 2) {
        if (p_glStencilMask) {
            p_glStencilMask(0xFF); /* v0.18.70: los dibujos ponen la suya */
        }
        SC.st_ok = false;
        glClearStencil((GLint)(value & 0xFF));
        bits |= GL_STENCIL_BUFFER_BIT;
    }
    glClear(bits);
    G.st.clears_z++;
    return true;
}

static void impl_end_frame(void)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        gvk_end_frame();
        return;
    }
#endif
    /* v0.18.91: con el hilo de la GPU, los programas guardados de otras veces
     * se compilan solo cuando el hilo no tiene órdenes (q_loop), no uno por
     * cuadro: con cientos guardados, la segunda vez la intro iba a 4-5 FPS
     * (cada uno tarda ~80 ms en la Switch y el juego esperaba a la GPU) */
    if (G.on && !G.st.mt) {
        int zone = g_zone;
        g_zone = Z_GL_PROG;
        pre_step();
        g_zone = zone;
    }
    if (G.ready) {
        gp_frame();
    }
    G.frame++;
}

static void impl_reset(void)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk) {
        gvk_reset();
        return;
    }
#endif
    if (!G.ready) {
        return;
    }
    if (RB.on) { /* lo que venía en camino ya no vale (la RAM puede ser otra) */
        glDeleteSync(RB.fence);
        RB.on = false;
    }
    for (int f = 0; f < MAX_FBO; f++) {
        if (G.fbo[f].fbo) {
            glDeleteFramebuffers(1, &G.fbo[f].fbo);
        }
    }
    memset(G.fbo, 0, sizeof(G.fbo));
    for (int i = 0; i < MAX_SURF; i++) {
        if (G.surf[i].tex) {
            glDeleteFramebuffers(1, &G.surf[i].fbo);
            tex_del(&G.surf[i].tex);
        }
    }
    memset(G.surf, 0, sizeof(G.surf));
    for (int i = 0; i < MAX_ZETA; i++) {
        if (G.zeta[i].rb) {
            glDeleteRenderbuffers(1, &G.zeta[i].rb);
        }
    }
    memset(G.zeta, 0, sizeof(G.zeta));
    for (int i = 0; i < MAX_TEX; i++) {
        if (G.tex[i].tex) {
            tex_del(&G.tex[i].tex);
        }
    }
    memset(G.tex, 0, sizeof(G.tex));
}

/* ------------------------------------------------------------ pantalla */

static bool impl_present_ui(const uint32_t *rgba, int w, int h)
{
    if (g_vk) {
        (void)rgba, (void)w, (void)h;
        return false; /* la app se ve por el framebuffer */
    }
    if (!G.ready || G.win == EGL_NO_SURFACE) {
        return false;
    }
    if (!G.ui_tex) {
        glGenTextures(1, &G.ui_tex);
    }
    tex_unit(0);
    tex_bind(GL_TEXTURE_2D, G.ui_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (G.ui_w != w || G.ui_h != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        G.ui_w = w;
        G.ui_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    SC.valid = false; /* la caché de estado de impl_draw ya no vale */
    EGLint sw = w, sh = h;
    eglQuerySurface(G.dpy, G.win, EGL_WIDTH, &sw);
    eglQuerySurface(G.dpy, G.win, EGL_HEIGHT, &sh);
    glViewport(0, 0, sw, sh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(G.ui_prog);
    glBindVertexArray(G.ui_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    eglSwapBuffers(G.dpy, G.win);
    return true;
}


/* ============================================================ etapa 5: la GPU en su propio hilo
 *
 * El hilo principal (el juego) ya no llama a OpenGL: deja cada orden en una
 * cola (un anillo de bytes, con copia de todo lo que el dibujo necesita) y un
 * hilo en el núcleo 2 las ejecuta con el contexto GL. Así el juego sigue
 * mientras la GPU (y el driver) trabajan. Lo que necesita una respuesta
 * (copiar superficies a la RAM, las pruebas de visibilidad...) espera a que
 * el hilo llegue a esa orden. Sin el hilo (o en la PC, sin GPU_MT=1), todo
 * se llama directo como antes. */

#ifdef __SWITCH__
typedef Mutex QMutex;
typedef CondVar QCond;
#define qm_init(m) mutexInit(m)
#define qm_lock(m) mutexLock(m)
#define qm_unlock(m) mutexUnlock(m)
#define qc_init(c) condvarInit(c)
#define qc_wait(c, m, ns) condvarWaitTimeout(c, m, ns)
#define qc_signal(c) condvarWakeOne(c)
#define qc_all(c) condvarWakeAll(c)
#else
typedef pthread_mutex_t QMutex;
typedef pthread_cond_t QCond;
#define qm_init(m) pthread_mutex_init(m, NULL)
#define qm_lock(m) pthread_mutex_lock(m)
#define qm_unlock(m) pthread_mutex_unlock(m)
#define qc_init(c) pthread_cond_init(c, NULL)
static void qc_wait(QCond *c, QMutex *m, uint64_t ns)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += (long)ns;
    t.tv_sec += t.tv_nsec / 1000000000L;
    t.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(c, m, &t);
}
#define qc_signal(c) pthread_cond_signal(c)
#define qc_all(c) pthread_cond_broadcast(c)
#endif

#ifndef Q_SIZE
#define Q_SIZE (32u << 20)
#endif
enum { C_PAD, C_DRAW, C_CLEAR_C, C_CLEAR_Z, C_FLIP, C_END_FRAME, C_INVAL, C_QRESET, C_QREPORT, C_COMPILE, C_CALL };

typedef struct QHdr {
    uint32_t type, len; /* len: todo, múltiplo de 16 */
    uint64_t pad_;
} QHdr;

typedef struct CDraw {
    GpuDraw d;
    uint32_t o_verts, o_in, o_pk, o_idx, o_src; /* desde el principio de la orden (0: no hay) */
    bool consts_new;                           /* las constantes vienen (si no: las de la orden anterior) */
    uint16_t c_first, c_n;                     /* v0.18.77: solo las que cambiaron (vec4 desde c_first) */
    bool merge; /* v0.18.90: mismo estado que el dibujo de la orden anterior (el hilo los puede juntar) */
#ifndef __SWITCH__
    uint64_t c_hash; /* pruebas (XBOXNX_DBG_C): el hash de las 192, para ver que el hilo tiene las mismas */
#endif
} CDraw;
#ifndef __SWITCH__
static unsigned g_dbg_c_bad, g_dbg_c_ok;
#endif
#ifndef __SWITCH__
/* pruebas: cuántos dibujos llegaron al hilo con las constantes distintas / iguales */
void gpu_dbg_consts(unsigned *bad, unsigned *ok)
{
    *bad = g_dbg_c_bad;
    *ok = g_dbg_c_ok;
}
#endif


typedef struct CClear {
    uint32_t pa, pitch, argb, value, zfmt, mask;
    int h, x0, y0, x1, y1;
    GpuDest d; /* v0.20.50: para Z, con qué superficie de color (w 0: no se sabe) */
} CClear;

typedef struct CCall {
    void (*fn)(void *);
    void *arg;
    uint64_t id;
} CCall;

static struct {
    bool on;          /* el hilo corre */
    bool quit;
    uint8_t *buf;
    /* v0.20.40: cada una en su línea: las escribe un núcleo y las lee otro */
    uint64_t head __attribute__((aligned(64)));    /* lo que ya ejecutó el hilo (bytes, crece siempre) */
    uint64_t tail __attribute__((aligned(64)));    /* lo que dejó el principal */
    uint64_t visto __attribute__((aligned(64)));   /* el principal: head la última vez que lo miró */
    uint64_t wpos;    /* el principal: dónde va la orden que está escribiendo */
    uint64_t done;    /* la última orden C_CALL terminada */
    uint64_t next_id;
    uint64_t frames_in, frames_done; /* v0.18.74: cuadros dejados en la cola y ya hechos por el hilo */
    unsigned bad_tries;              /* v0.18.78: lecturas seguidas de una orden que no se ve bien */
    unsigned discards, discards_seen; /* veces que se descartó lo pendiente (el hilo) / visto por el principal */
    unsigned cresync, cresync_seen;   /* el hilo pide todas las constantes otra vez */
    int cons_wait, prod_wait;
    QMutex m;
    QCond more, space, synced;
    /* el principal: las constantes de la última orden (para no copiarlas si no cambiaron) */
    float last_c[192 * 4];
    bool last_c_ok;
    /* v0.18.90: el principal: la orden anterior fue un dibujo, y su estado */
    bool prev_draw;
    GpuDraw prev;
    /* el hilo: las constantes vigentes */
    float cur_c[192 * 4];
    /* vertex shaders pedidos (se compilan cuando el hilo no tiene otra cosa) */
    struct {
        uint64_t key;
        char *src;
    } pend[64];
    int npend;
    bool ready, failed; /* el hilo tomó el contexto GL */
#ifdef __SWITCH__
    Thread thr;
#else
    pthread_t thr;
#endif
} Q;

static void q_wake_consumer(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* v0.22.13: uno solo lo despierta (ver pb_kick en hw.c) */
    if (__atomic_load_n(&Q.cons_wait, __ATOMIC_SEQ_CST) && __atomic_exchange_n(&Q.cons_wait, 0, __ATOMIC_SEQ_CST)) {
        /* v0.20.73: con el candado se espera a que de verdad duerma, y se avisa ya sin
         * él: avisando con el candado puesto, el que despierta se topaba con él, y
         * soltarlo era otra llamada al sistema (8% de lo ocupado del push buffer) */
        qm_lock(&Q.m);
        qm_unlock(&Q.m);
        qc_signal(&Q.more);
    }
}

/* v0.20.57: hasta qué lugar de la cola hay dibujos que leen una textura (o su
 * paleta) que empieza en cada página. El juego da un dibujo por hecho cuando pasa
 * por el push buffer, y el hilo de la GPU lee la textura después: si entre los dos
 * la suelta y pone ahí otra cosa, se dibujaba con lo nuevo. */
static uint64_t rt_tex[RT_N];
static unsigned rt_esperas;
static void rt_usa(const uint8_t *p, uint64_t hasta)
{
    const size_t o = p && G.ram ? (size_t)(p - G.ram) / RT_PAG : RT_N;
    if (o < RT_N) {
        __atomic_store_n(&rt_tex[o], hasta, __ATOMIC_RELEASE);
    }
}
void gpu_ram_lee(uint32_t pa, uint32_t len)
{
    uint64_t hasta = 0;
    const uint64_t fin = (uint64_t)pa + len;
    for (uint32_t p = pa / RT_PAG; p < RT_N && (uint64_t)p * RT_PAG < fin; p++) {
        const uint64_t t = __atomic_load_n(&rt_tex[p], __ATOMIC_ACQUIRE);
        hasta = t > hasta ? t : hasta;
    }
    if (!Q.on || __atomic_load_n(&Q.head, __ATOMIC_ACQUIRE) >= hasta) {
        return;
    }
    rt_esperas++;
    const uint64_t t0 = now_ns();
    while (Q.on && __atomic_load_n(&Q.head, __ATOMIC_ACQUIRE) < hasta && now_ns() - t0 < 100000000ull) {
        q_wake_consumer();
#ifdef __SWITCH__
        svcSleepThread(50000);
#else
        nanosleep(&(struct timespec){0, 50000}, NULL);
#endif
    }
}
unsigned gpu_ram_esperas(void) { return rt_esperas; }

/* v0.20.59: la cola son 32 MB para cuando el hilo de la GPU se atrasa, pero casi
 * siempre va pegado a este: entonces se vuelve al principio después de Q_CORTA, y
 * lo que se escribe ya está en la caché. Dando la vuelta entera, cada dibujo
 * echaba de la caché (2 MB para los cuatro núcleos) algo del juego: 4 MB por
 * cuadro en Halo 2. */
#ifndef Q_CORTA
#define Q_CORTA (768u << 10)
#endif
static bool q_vuelve(uint32_t off, uint32_t len, uint64_t t)
{
    static unsigned van;
    if (off < Q_CORTA || ++van & 7u) { /* mirar head le quita la línea al otro núcleo: no siempre */
        return false;
    }
    Q.visto = __atomic_load_n(&Q.head, __ATOMIC_ACQUIRE);
    return t - Q.visto < 65536 && len <= off - (uint32_t)(t - Q.visto);
}

/* Espacio para una orden de len bytes (contiguos). */
static uint8_t *q_reserve(uint32_t len)
{
    uint64_t t = Q.tail;
    uint32_t off = (uint32_t)(t & (Q_SIZE - 1)), room = Q_SIZE - off;
    const bool relleno = room < len || q_vuelve(off, len, t);
    uint64_t need = len + (relleno ? room : 0);
    if (t + need - Q.visto > Q_SIZE) {
        Q.visto = __atomic_load_n(&Q.head, __ATOMIC_ACQUIRE);
    }
    if (t + need - Q.visto > Q_SIZE) {
        uint64_t t0 = now_ns();
        q_wake_consumer(); /* v0.20.24: puede que duerma con una tanda a medias */
        qm_lock(&Q.m);
        __atomic_store_n(&Q.prod_wait, 1, __ATOMIC_SEQ_CST);
        while (t + need - __atomic_load_n(&Q.head, __ATOMIC_SEQ_CST) > Q_SIZE) {
            qc_wait(&Q.space, &Q.m, 2000000);
        }
        __atomic_store_n(&Q.prod_wait, 0, __ATOMIC_SEQ_CST);
        qm_unlock(&Q.m);
        G.st.ns_qwait += now_ns() - t0;
        Q.visto = __atomic_load_n(&Q.head, __ATOMIC_ACQUIRE);
    }
    if (relleno) { /* no cabe hasta el final (o q_vuelve): relleno y desde el principio */
        QHdr *p = (QHdr *)(void *)(Q.buf + off);
        p->type = C_PAD;
        p->len = room;
        t += room;
        off = 0;
    }
    Q.wpos = t;
    return Q.buf + off;
}

/* v0.20.24: mientras el push buffer manda dibujos en tanda, el hilo de la GPU se
 * despierta cada 12 (o cada 128 KB) y no en cada uno: dormirlo y despertarlo
 * eran dos llamadas al sistema de cada lado por dibujo. */
static bool g_batch;
static unsigned g_batch_n;
static uint64_t g_batch_at;

static void q_commit(uint32_t len, bool draw)
{
    /* v0.18.78: solo la escritura con RELEASE. Antes había además una
     * escritura normal de Q.tail justo antes: en el ARM de la Switch esa
     * escritura podía verse en el otro núcleo ANTES que los datos de la
     * orden, y el hilo de la GPU leía una orden a medio escribir (los
     * "dibujos perdidos" y el cierre en vs_upload con una dirección basura). */
    uint64_t nt = Q.wpos + len;
    __atomic_store_n(&Q.tail, nt, __ATOMIC_RELEASE);
    if (draw && g_batch && ++g_batch_n < 12 && nt - g_batch_at < (128u << 10)) {
        return;
    }
    uint64_t used = nt - __atomic_load_n(&Q.head, __ATOMIC_RELAXED);
    if (used > G.st.q_max && used < Q_SIZE - Q_CORTA) { /* sin contar el relleno de q_vuelve */
        G.st.q_max = used;
    }
    g_batch_n = 0;
    g_batch_at = nt;
    q_wake_consumer();
}

void gpu_batch(bool on)
{
    g_batch = on;
    if (!on && g_batch_n && Q.on) {
        g_batch_n = 0;
        g_batch_at = Q.tail;
        q_wake_consumer();
    }
}

static inline uint32_t q_al(size_t n) { return (uint32_t)((n + 15) & ~(size_t)15); }

/* Una orden sin más datos que su estructura. */
static void q_simple(uint32_t type, const void *body, uint32_t n)
{
    Q.prev_draw = false; /* v0.18.90: entre dos dibujos hubo otra orden */
    uint32_t len = q_al(sizeof(QHdr) + n);
    uint8_t *p = q_reserve(len);
    QHdr *h = (QHdr *)(void *)p;
    h->type = type;
    h->len = len;
    if (n) {
        memcpy(p + sizeof(QHdr), body, n);
    }
    q_commit(len, false);
}

/* Ejecutar fn(arg) en el hilo de la GPU y esperar a que termine. */
static void q_call(void (*fn)(void *), void *arg)
{
    CCall c = {fn, arg, ++Q.next_id};
    q_simple(C_CALL, &c, sizeof(c));
    if (__atomic_load_n(&Q.done, __ATOMIC_ACQUIRE) >= c.id) {
        return;
    }
    uint64_t t0 = now_ns();
    qm_lock(&Q.m);
    unsigned disc = __atomic_load_n(&Q.discards, __ATOMIC_ACQUIRE);
    while (__atomic_load_n(&Q.done, __ATOMIC_ACQUIRE) < c.id && __atomic_load_n(&Q.discards, __ATOMIC_ACQUIRE) == disc) {
        qc_wait(&Q.synced, &Q.m, 2000000);
    }
    qm_unlock(&Q.m);
    G.st.ns_sync += now_ns() - t0;
    G.st.syncs++;
}

/* ---- el hilo de la GPU ---- */

static void q_compile_one(void)
{
    if (!Q.npend) {
        return;
    }
    uint64_t key = Q.pend[0].key;
    char *src = Q.pend[0].src;
    memmove(&Q.pend[0], &Q.pend[1], (size_t)(Q.npend - 1) * sizeof(Q.pend[0]));
    Q.npend--;
    uint64_t keep = g_link_budget;
    g_link_budget = ~0ull; /* aquí no estorba al juego */
    if (!impl_vs_prepare(key, src) && vt_get(key) == 1) {
        vt_set(key, 0);
    }
    g_link_budget = keep;
    free(src);
}

/* v0.18.90: ¿los tramos de datos de la orden quedan dentro de ella? */
static bool cdraw_ok(const QHdr *h, const CDraw *c)
{
    const GpuDraw *d = &c->d;
    unsigned k = (unsigned)__builtin_popcount(d->vs_mask);
    k = k ? k : 1;
    uint64_t ends[5] = {
        c->o_verts ? c->o_verts + (uint64_t)d->nverts * GPU_VERT_FLOATS * 4 : 0,
        c->o_in ? c->o_in + (uint64_t)d->nverts * 64 * 4 : 0,
        c->o_pk ? c->o_pk + (uint64_t)d->vs_pk_n * k * 16 : 0,
        c->o_idx ? c->o_idx + (uint64_t)d->vs_nidx * 4 : 0,
        c->consts_new ? sizeof(QHdr) + q_al(sizeof(CDraw)) + (uint64_t)c->c_n * 16 : 0,
    };
    for (int i = 0; i < 5; i++) {
        if (ends[i] > h->len) {
            return false;
        }
    }
    return true;
}

/* v0.18.90: los triángulos del dibujo (prim, n índices: idx o 0..n-1) como
 * lista, sumando base; el mismo orden y sentido que daría GL (tiras: los
 * impares al revés; abanicos y polígonos desde el primero). */
static size_t tris_emit(uint32_t *o, unsigned prim, const uint32_t *idx, unsigned n, uint32_t base)
{
#define IX(i) ((idx ? idx[i] : (uint32_t)(i)) + base)
    size_t k = 0;
    if (idx && (prim == 8 || prim == 9)) {
        prim = 5; /* nv2a_sw ya los pasó a triángulos */
    }
    switch (prim) {
    case 5:
        for (unsigned i = 0; i + 2 < n; i += 3) {
            o[k++] = IX(i), o[k++] = IX(i + 1), o[k++] = IX(i + 2);
        }
        break;
    case 6:
        for (unsigned i = 0; i + 2 < n; i++) {
            if (i & 1) {
                o[k++] = IX(i + 1), o[k++] = IX(i), o[k++] = IX(i + 2);
            } else {
                o[k++] = IX(i), o[k++] = IX(i + 1), o[k++] = IX(i + 2);
            }
        }
        break;
    case 7:
    case 10:
        for (unsigned i = 1; i + 1 < n; i++) {
            o[k++] = IX(0), o[k++] = IX(i), o[k++] = IX(i + 1);
        }
        break;
    case 8:
        for (unsigned i = 0; i + 3 < n; i += 4) {
            o[k++] = IX(i), o[k++] = IX(i + 1), o[k++] = IX(i + 2);
            o[k++] = IX(i), o[k++] = IX(i + 2), o[k++] = IX(i + 3);
        }
        break;
    case 9:
        for (unsigned i = 0; i + 3 < n; i += 2) {
            o[k++] = IX(i), o[k++] = IX(i + 1), o[k++] = IX(i + 3);
            o[k++] = IX(i), o[k++] = IX(i + 3), o[k++] = IX(i + 2);
        }
        break;
    default:
        break;
    }
#undef IX
    return k;
}

static float *g_mv;
static size_t g_mv_cap;
static uint32_t *g_mi;
static size_t g_mi_cap;
#define MERGE_MAX 512
#define MERGE_VERTS (1u << 16)

static bool m_grow(void **p, size_t *cap, size_t need, size_t el)
{
    if (need <= *cap) {
        return true;
    }
    size_t nc = *cap ? *cap : 4096;
    while (nc < need) {
        nc *= 2;
    }
    void *q = realloc(*p, nc * el);
    if (!q) {
        return false;
    }
    *p = q;
    *cap = nc;
    return true;
}

static const float *cd_ptr(const QHdr *h, uint32_t off) { return off ? (const float *)(const void *)((const uint8_t *)h + off) : NULL; }

/* v0.18.90: la orden de dibujo en h y las siguientes marcadas "merge" (ya
 * en la cola) en una sola llamada a GL. Devuelve los bytes de cola que usó
 * (0: no había con quién juntarla; se hace sola como siempre). */
static uint64_t q_try_merge(uint64_t h, uint64_t t)
{
    if (!g_merge_on) {
        return 0;
    }
    const QHdr *h0 = (const QHdr *)(const void *)(Q.buf + (h & (Q_SIZE - 1)));
    CDraw c0;
    memcpy(&c0, (const uint8_t *)h0 + sizeof(QHdr), sizeof(c0));
    const GpuDraw *d0 = &c0.d;
    if (!g_merge_on || !(c0.o_pk || c0.o_in) || d0->prim < 5 || d0->prim > 10 || !d0->vs_consts ||
        !cdraw_ok(h0, &c0)) {
        return 0;
    }
    const bool pk = c0.o_pk != 0;
    unsigned k = (unsigned)__builtin_popcount(d0->vs_mask);
    k = k ? k : 1;
    /* hasta dónde: órdenes de dibujo seguidas, enteras y marcadas */
    uint64_t p = h + h0->len;
    unsigned cnt = 1;
    size_t tv = pk ? d0->vs_pk_n : d0->nverts;
    while (cnt < MERGE_MAX && p < t) {
        uint32_t off = (uint32_t)(p & (Q_SIZE - 1));
        if (off + sizeof(QHdr) + sizeof(CDraw) > Q_SIZE) {
            break;
        }
        const QHdr *hx = (const QHdr *)(const void *)(Q.buf + off);
        if (hx->type != C_DRAW || hx->len < sizeof(QHdr) + sizeof(CDraw) || (hx->len & 15) || hx->len > t - p ||
            off + hx->len > Q_SIZE) {
            break;
        }
        CDraw cx;
        memcpy(&cx, (const uint8_t *)hx + sizeof(QHdr), sizeof(cx));
        if (!cx.merge || cx.consts_new || (cx.o_pk != 0) != pk || !cdraw_ok(hx, &cx)) {
            break;
        }
        size_t nv = pk ? cx.d.vs_pk_n : cx.d.nverts;
        if (tv + nv > MERGE_VERTS) {
            break;
        }
        tv += nv;
        p += hx->len;
        cnt++;
    }
    if (cnt < 2) {
        return 0;
    }
    /* los vértices (empaquetados: solo los atributos de vs_mask) y los
     * triángulos de cada uno, uno detrás de otro */
    if (!m_grow((void **)&g_mv, &g_mv_cap, tv * k * 4, sizeof(float)) ||
        !m_grow((void **)&g_mi, &g_mi_cap, tv * 3 + 64, sizeof(uint32_t))) {
        return 0;
    }
    size_t nvo = 0, nio = 0;
    uint64_t q = h;
    for (unsigned j = 0; j < cnt; j++) {
        const QHdr *hx = (const QHdr *)(const void *)(Q.buf + (q & (Q_SIZE - 1)));
        CDraw cx;
        memcpy(&cx, (const uint8_t *)hx + sizeof(QHdr), sizeof(cx));
        const GpuDraw *dx = &cx.d;
        size_t nv;
        if (pk) {
            nv = dx->vs_pk_n;
            memcpy(g_mv + nvo * k * 4, cd_ptr(hx, cx.o_pk), nv * k * 16);
        } else {
            nv = dx->nverts;
            const float *in = cd_ptr(hx, cx.o_in);
            float *o = g_mv + nvo * k * 4;
            for (size_t v = 0; v < nv; v++, in += 64) {
                for (unsigned a = 0; a < 16; a++) {
                    if (dx->vs_mask & (1u << a)) {
                        memcpy(o, in + a * 4, 16);
                        o += 4;
                    }
                }
            }
        }
        const uint32_t *ix = cx.o_idx ? (const uint32_t *)(const void *)((const uint8_t *)hx + cx.o_idx) : NULL;
        unsigned ni = ix ? dx->vs_nidx : dx->nverts;
        if (!ix && ni > nv) {
            ni = (unsigned)nv;
        }
        if (!m_grow((void **)&g_mi, &g_mi_cap, nio + (size_t)ni * 3 + 64, sizeof(uint32_t))) {
            return 0;
        }
        nio += tris_emit(g_mi + nio, dx->prim, ix, ni, (uint32_t)nvo);
        nvo += nv;
        q += hx->len;
    }
    /* las constantes (solo la primera puede traer nuevas) */
    if (c0.consts_new && c0.c_first < 192 && c0.c_n <= 192 - c0.c_first) {
        memcpy(Q.cur_c + (size_t)c0.c_first * 4, (const uint8_t *)h0 + sizeof(QHdr) + q_al(sizeof(CDraw)),
               (size_t)c0.c_n * 16);
    }
    GpuDraw m = *d0;
    m.prim = 5;
    m.verts = NULL;
    m.vs_in = NULL;
    m.vs_pk = g_mv;
    m.vs_pk_n = (unsigned)nvo;
    m.nverts = (unsigned)nvo;
    m.vs_idx = g_mi;
    m.vs_nidx = (unsigned)nio;
    m.vs_src = NULL;
    m.vs_consts = Q.cur_c;
    if (nio) {
        if (!impl_draw(&m)) {
            G.st.mt_lost += cnt;
        }
    }
    G.st.merged += cnt - 1;
    G.st.merge_calls++;
    return p - h;
}

static void q_exec(const QHdr *h)
{
    const uint8_t *body = (const uint8_t *)h + sizeof(QHdr);
    switch (h->type) {
    case C_DRAW: {
        /* v0.20.40: ahí mismo (es de este hilo hasta que la suelta) */
        CDraw *cq = (CDraw *)(void *)(uintptr_t)body;
#define c (*cq)
        const uint8_t *b = (const uint8_t *)h;
        GpuDraw *d = &c.d;
        {
            /* v0.18.78: que cada tramo de datos quede dentro de la orden (si no,
             * la orden está rota: se salta en vez de leer memoria cualquiera) */
            unsigned k = (unsigned)__builtin_popcount(d->vs_mask);
            k = k ? k : 1;
            uint64_t ends[5] = {
                c.o_verts ? c.o_verts + (uint64_t)d->nverts * GPU_VERT_FLOATS * 4 : 0,
                c.o_in ? c.o_in + (uint64_t)d->nverts * 64 * 4 : 0,
                c.o_pk ? c.o_pk + (uint64_t)d->vs_pk_n * k * 16 : 0,
                c.o_idx ? c.o_idx + (uint64_t)d->vs_nidx * 4 : 0,
                c.consts_new ? sizeof(QHdr) + q_al(sizeof(CDraw)) + (uint64_t)c.c_n * 16 : 0,
            };
            bool bad = false;
            for (int i = 0; i < 5; i++) {
                bad |= ends[i] > h->len;
            }
            if (bad) {
                G.st.q_bad++;
                __atomic_add_fetch(&Q.cresync, 1, __ATOMIC_SEQ_CST); /* las constantes, todas de nuevo */
                break;
            }
        }
        d->verts = c.o_verts ? (const float *)(const void *)(b + c.o_verts) : NULL;
        d->vs_in = c.o_in ? (const float *)(const void *)(b + c.o_in) : NULL;
        if (!d->vs_pk_id) { /* con número, el puntero vale (nv2a_sw.c) */
            d->vs_pk = c.o_pk ? (const float *)(const void *)(b + c.o_pk) : NULL;
        }
        d->vs_idx = c.o_idx ? (const uint32_t *)(const void *)(b + c.o_idx) : NULL;
        d->vs_src = c.o_src ? (const char *)(b + c.o_src) : NULL;
        if (d->vs_consts) {
            if (c.consts_new && c.c_first < 192 && c.c_n <= 192 - c.c_first) {
                memcpy(Q.cur_c + (size_t)c.c_first * 4, body + q_al(sizeof(CDraw)), (size_t)c.c_n * 16);
            }
            d->vs_consts = Q.cur_c;
#ifndef __SWITCH__
            if (c.c_hash) {
                if ((fnv(1469598103934665603ull, Q.cur_c, sizeof(Q.cur_c)) | 1) != c.c_hash) {
                    g_dbg_c_bad++;
                } else {
                    g_dbg_c_ok++;
                }
            }
#endif
        }
        if (!impl_draw(d)) {
            G.st.mt_lost++;
        }
#undef c
        break;
    }
    case C_CLEAR_C: {
        CClear c;
        memcpy(&c, body, sizeof(c));
        impl_clear_color(c.pa, c.pitch, c.h, c.x0, c.y0, c.x1, c.y1, c.argb, c.mask);
        break;
    }
    case C_CLEAR_Z: {
        CClear c;
        memcpy(&c, body, sizeof(c));
        impl_clear_zeta(c.pa, c.pitch, c.h, c.x0, c.y0, c.x1, c.y1, c.value, c.zfmt, c.mask, &c.d);
        break;
    }
    case C_FLIP: {
        uint32_t v[2]; /* v0.20.57: y el turno en que el juego lo terminó */
        memcpy(v, body, 8);
        g_zone = Z_FLIP; /* en el perfil del hilo: "flip", no "otro" */
        impl_flush_surface_async(v[0], v[1]);
        break;
    }
    case C_END_FRAME:
        impl_end_frame();
        q_compile_one(); /* a lo sumo uno por cuadro aunque la cola no se vacíe */
        __atomic_add_fetch(&Q.frames_done, 1, __ATOMIC_RELEASE);
        break;
    case C_INVAL: {
        uint32_t v[2];
        memcpy(v, body, 8);
        g_zone = Z_INVAL; /* el juego escribió en la RAM de una superficie: subirla */
        impl_invalidate(v[0], v[1]);
        break;
    }
    case C_QRESET:
        impl_query_reset();
        break;
#if defined(XBOXNX_VULKAN)
    case C_QREPORT: {
        uint64_t v[2];
        memcpy(v, body, 16);
        gvk_query_report((uint32_t)v[0], v[1], (uint32_t)(v[0] >> 32));
        break;
    }
#endif
    case C_COMPILE: {
        uint64_t key;
        memcpy(&key, body, 8);
        const char *src = (const char *)body + 8;
        if (Q.npend < (int)(sizeof(Q.pend) / sizeof(Q.pend[0]))) {
            size_t l = strlen(src) + 1;
            char *cp = malloc(l);
            if (cp) {
                memcpy(cp, src, l);
                Q.pend[Q.npend].key = key;
                Q.pend[Q.npend].src = cp;
                Q.npend++;
                break;
            }
        }
        vt_set(key, 0); /* no hay lugar: que lo pida otra vez */
        break;
    }
    case C_CALL: {
        CCall c;
        memcpy(&c, body, sizeof(c));
        g_zone = Z_SYNC; /* lo que el juego espera (leer una superficie, consultas...) */
        c.fn(c.arg);
        __atomic_store_n(&Q.done, c.id, __ATOMIC_RELEASE);
        qm_lock(&Q.m);
        qm_unlock(&Q.m);
        qc_all(&Q.synced);
        break;
    }
    default:
        break;
    }
}

static void q_loop(void)
{
    t_gpu_thread = true;
    if (!g_vk && !eglMakeCurrent(G.dpy, G.win, G.win, G.ctx)) {
        Q.failed = true;
        __atomic_store_n(&Q.ready, true, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&Q.ready, true, __ATOMIC_RELEASE);
    uint64_t t_busy = 0, idle_since = 0;
    for (;;) {
        uint64_t h = Q.head;
        uint64_t t = __atomic_load_n(&Q.tail, __ATOMIC_ACQUIRE);
        if (h == t) {
            if (__atomic_load_n(&Q.quit, __ATOMIC_ACQUIRE)) {
                break;
            }
            if (Q.npend) { /* sin órdenes: un vertex shader pedido */
                uint64_t t0 = now_ns();
                q_compile_one();
                G.st.ns_busy += now_ns() - t0;
                continue;
            }
            {
                /* v0.18.91: y si lleva un rato sin órdenes (pantallas de carga,
                 * menús quietos: no entre cuadro y cuadro del juego), uno de
                 * los guardados de otras veces, a lo sumo uno cada 250 ms */
                static uint64_t last_pre;
                uint64_t t0 = now_ns();
                if (!idle_since) {
                    idle_since = t0;
                }
                if (G.on && g_pre_on && (!PRE.scanned || PRE.at < PRE.n) && t0 - idle_since > 40000000ull &&
                    t0 - last_pre > 250000000ull) {
                    last_pre = t0;
                    G.link_ns = 0; /* que pre_step no lo deje para el cuadro siguiente */
                    pre_step();
                    G.st.ns_busy += now_ns() - t0;
                    continue;
                }
            }
            impl_readback_poll(); /* el cuadro que la GPU terminó, a la RAM (para la pantalla) */
            g_zone_gpu = -1; /* sin trabajo (para el muestreo) */
            qm_lock(&Q.m);
            __atomic_store_n(&Q.cons_wait, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&Q.tail, __ATOMIC_SEQ_CST) == h && !__atomic_load_n(&Q.quit, __ATOMIC_SEQ_CST)) {
                qc_wait(&Q.more, &Q.m, 2000000);
            }
            __atomic_store_n(&Q.cons_wait, 0, __ATOMIC_SEQ_CST);
            qm_unlock(&Q.m);
            continue;
        }
        const QHdr *hd = (const QHdr *)(const void *)(Q.buf + (h & (Q_SIZE - 1)));
        if (hd->len < sizeof(QHdr) || (hd->len & 15) || hd->len > t - h ||
            (h & (Q_SIZE - 1)) + hd->len > Q_SIZE) {
            /* una orden rota (no debería pasar): se vuelve a leer un momento
             * por si todavía no se ve entera; si no, se descarta lo pendiente
             * en vez de seguir leyendo basura (y el principal manda de nuevo
             * todas las constantes; quien esperaba una respuesta, sigue) */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (++Q.bad_tries < 1000) {
                continue;
            }
            Q.bad_tries = 0;
            G.st.q_bad++;
            __atomic_store_n(&Q.head, t, __ATOMIC_SEQ_CST);
            __atomic_add_fetch(&Q.discards, 1, __ATOMIC_SEQ_CST);
            qm_lock(&Q.m);
            qc_all(&Q.synced);
            qc_signal(&Q.space);
            qm_unlock(&Q.m);
            continue;
        }
        Q.bad_tries = 0;
        idle_since = 0; /* v0.18.91 */
        t_busy = now_ns();
        g_zone_gpu = Z_NONE;
#ifndef __SWITCH__
        {
            /* pruebas en la PC: esperar un poco a la orden siguiente, para que
             * haya con quién juntar aunque el hilo vaya al día */
            static int espera = -1;
            if (espera < 0) {
                espera = getenv("XBOXNX_JUNTAR_PRUEBA") != NULL;
            }
            for (int i = 0; espera && hd->type == C_DRAW && i < 200 && h + hd->len >= t; i++) {
                struct timespec ts = {0, 20000};
                nanosleep(&ts, NULL);
                t = __atomic_load_n(&Q.tail, __ATOMIC_ACQUIRE);
            }
        }
#endif
        uint64_t used = hd->type == C_DRAW ? q_try_merge(h, t) : 0; /* v0.18.90 */
        if (!used) {
            q_exec(hd);
            used = hd->len;
        }
        G.st.ns_busy += now_ns() - t_busy;
        __atomic_store_n(&Q.head, h + used, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&Q.prod_wait, __ATOMIC_SEQ_CST)) {
            qm_lock(&Q.m);
            qm_unlock(&Q.m);
            qc_signal(&Q.space);
        }
    }
    eglMakeCurrent(G.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

#ifdef __SWITCH__
static void q_entry(void *p) { (void)p; q_loop(); }
#else
static void *q_entry(void *p) { (void)p; q_loop(); return NULL; }
#endif

int gpu_thread_zone(void) { return Q.on ? g_zone_gpu : -2; }
#ifdef __SWITCH__
void *gpu_thread_ptr(void) { return Q.on ? &Q.thr : NULL; }
#else
void *gpu_thread_ptr(void) { return NULL; }
#endif

void gpu_perf_text(char *out, size_t n)
{
    out[0] = 0;
#ifdef XBOXNX_VULKAN
    if (g_vk) {
        gvk_perf_text(out, n);
    }
#else
    (void)n;
#endif
}

bool gpu_thread_start(void)
{
    if (Q.on || !G.ready) {
        return Q.on;
    }
    if (!Q.buf) {
        Q.buf = aligned_alloc(64, Q_SIZE);
        if (!Q.buf) {
            return false;
        }
    }
    qm_init(&Q.m);
    qc_init(&Q.more);
    qc_init(&Q.space);
    qc_init(&Q.synced);
    Q.head = Q.tail = Q.visto = Q.wpos = 0;
    memset(rt_tex, 0, sizeof(rt_tex));
    Q.quit = Q.ready = Q.failed = false;
    Q.last_c_ok = false;
    eglMakeCurrent(G.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); /* el contexto, al otro hilo */
#ifdef __SWITCH__
    /* núcleo 2 (el 0 es el juego; en el 1, el audio), con 1 MB de pila (el compilador de shaders de mesa) */
    bool ok = R_SUCCEEDED(threadCreate(&Q.thr, q_entry, NULL, NULL, 0x100000, 0x2C, 2)) &&
              (svcSetThreadCoreMask(Q.thr.handle, 2, 6), true) && /* v0.22.16: 1 o 2 */
              R_SUCCEEDED(threadStart(&Q.thr));
#else
    bool ok = pthread_create(&Q.thr, NULL, q_entry, NULL) == 0;
#endif
    if (ok) {
        while (!__atomic_load_n(&Q.ready, __ATOMIC_ACQUIRE)) {
#ifdef __SWITCH__
            svcSleepThread(100000);
#else
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
#endif
        }
        if (Q.failed) {
#ifdef __SWITCH__
            threadWaitForExit(&Q.thr);
            threadClose(&Q.thr);
#else
            pthread_join(Q.thr, NULL);
#endif
            ok = false;
        }
    }
    if (!ok) {
        eglMakeCurrent(G.dpy, G.win, G.win, G.ctx); /* sigue en este hilo, como antes */
        return false;
    }
    Q.on = true;
    G.st.mt = true;
    g_link_budget = ~0ull; /* compilar ya no frena al juego: lo hace el hilo */
    return true;
}

static void q_stop(void)
{
    if (!Q.on) {
        return;
    }
    __atomic_store_n(&Q.quit, true, __ATOMIC_SEQ_CST);
    qm_lock(&Q.m);
    qc_all(&Q.more);
    qm_unlock(&Q.m);
#ifdef __SWITCH__
    threadWaitForExit(&Q.thr);
    threadClose(&Q.thr);
#else
    pthread_join(Q.thr, NULL);
#endif
    Q.on = false;
    G.st.mt = false;
    for (int i = 0; i < Q.npend; i++) {
        free(Q.pend[i].src);
    }
    Q.npend = 0;
    if (G.dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(G.dpy, G.win, G.win, G.ctx); /* de vuelta a este hilo */
    }
}

/* ---- lo que llama el resto del emulador ---- */

typedef struct {
    const GpuDraw *d;
    bool ok;
} ADraw;
static void c_draw(void *a)
{
    ADraw *x = a;
    x->ok = impl_draw(x->d);
}

bool gpu_draw(const GpuDraw *d)
{
    if (!Q.on) {
        return impl_draw(d);
    }
    if (!G.on || !G.ram || d->fmt < 4 || d->fmt > 8 || d->w <= 0 || d->h <= 0) {
        G.st.fallbacks++;
        return false;
    }
    uint64_t t0 = now_ns();
    int zone_enq = g_zone; /* v0.18.95: en el perfil del push buffer, "copiar a la cola" */
    g_zone = Z_ENQ;
    unsigned k = (unsigned)__builtin_popcount(d->vs_mask);
    if (!k) {
        k = 1;
    }
    size_t n_verts = d->verts ? (size_t)d->nverts * GPU_VERT_FLOATS * 4 : 0;
    size_t n_in = d->vs_in ? (size_t)d->nverts * 64 * 4 : 0;
    size_t n_pk = d->vs_pk && !d->vs_pk_id ? (size_t)d->vs_pk_n * k * 16 : 0;
    size_t n_idx = d->vs_idx ? (size_t)d->vs_nidx * 4 : 0;
    size_t n_src = 0; /* el texto del programa no hace falta: el hilo ya lo tiene compilado (vt_get) */
    /* v0.18.77: solo el tramo de constantes que cambió (las matrices, casi
     * siempre unas pocas): antes iban las 192 (3 KB) en cada dibujo */
    unsigned c_first = 0, c_last = 0;
    bool cnew = false;
    {
        unsigned disc = __atomic_load_n(&Q.discards, __ATOMIC_ACQUIRE);
        unsigned cr = __atomic_load_n(&Q.cresync, __ATOMIC_ACQUIRE);
        if (disc != Q.discards_seen || cr != Q.cresync_seen) { /* el hilo descartó órdenes: las constantes, todas de nuevo */
            Q.discards_seen = disc;
            Q.cresync_seen = cr;
            Q.last_c_ok = false;
        }
    }
    if (d->vs_consts) {
        if (!Q.last_c_ok) {
            cnew = true, c_first = 0, c_last = 191;
        } else {
            const uint64_t *a = (const uint64_t *)(const void *)Q.last_c, *bb = (const uint64_t *)(const void *)d->vs_consts;
            int f = d->c_tramo ? d->c_lo * 2 : 0, l = d->c_tramo ? d->c_hi * 2 + 1 : 191 * 2 + 1;
            while (f <= l && a[f] == bb[f]) {
                f++;
            }
            while (l > f && a[l] == bb[l]) {
                l--;
            }
            if (f <= l) {
                cnew = true, c_first = (unsigned)f / 2, c_last = (unsigned)l / 2;
            }
        }
    }
    size_t n_c = cnew ? (size_t)(c_last - c_first + 1) * 16 : 0;

    size_t off = sizeof(QHdr) + q_al(sizeof(CDraw)) + n_c;
    size_t o_verts = n_verts ? off : 0;
    off += q_al(n_verts);
    size_t o_in = n_in ? off : 0;
    off += q_al(n_in);
    size_t o_pk = n_pk ? off : 0;
    off += q_al(n_pk);
    size_t o_idx = n_idx ? off : 0;
    off += q_al(n_idx);
    size_t o_src = n_src ? off : 0;
    off += q_al(n_src);
    if (off > Q_SIZE / 4) { /* enorme: directo, esperando al hilo */
        ADraw a = {d, false};
        q_call(c_draw, &a);
        Q.last_c_ok = false;
        G.st.ns_enq += now_ns() - t0;
        g_zone = zone_enq;
        return a.ok;
    }
    uint32_t len = q_al(off);
    uint8_t *p = q_reserve(len);
    QHdr *h = (QHdr *)(void *)p;
    h->type = C_DRAW;
    h->len = len;
    /* v0.20.40: directo en la cola, y de las texturas solo las encendidas (antes
     * pasaba tres veces por la pila: 5 KB por dibujo) */
    CDraw *cq = (CDraw *)(void *)(p + sizeof(QHdr));
#define c (*cq)
    memcpy(&c.d, d, offsetof(GpuDraw, tex));
    for (int i = 0; i < 4; i++) {
        if (d->tex[i].on) {
            memcpy(&c.d.tex[i], &d->tex[i], sizeof(GpuTex));
        } else {
            memset(&c.d.tex[i], 0, offsetof(GpuTex, ctx));
        }
    }
    memcpy((uint8_t *)&c.d + offsetof(GpuDraw, other_input), (const uint8_t *)d + offsetof(GpuDraw, other_input),
           sizeof(GpuDraw) - offsetof(GpuDraw, other_input));
    c.o_verts = (uint32_t)o_verts, c.o_in = (uint32_t)o_in, c.o_pk = (uint32_t)o_pk;
    c.o_idx = (uint32_t)o_idx, c.o_src = (uint32_t)o_src;
    c.consts_new = cnew;
    c.c_first = (uint16_t)c_first;
    c.c_n = (uint16_t)(cnew ? c_last - c_first + 1 : 0);
    c.merge = false;
    if (g_merge_on) { /* (con Vulkan no) */
        /* v0.18.90: dibujos seguidos con el mismo estado (destino, estado,
         * texturas, programa y constantes) se pueden juntar en el hilo en
         * una sola llamada a GL (Halo 2 manda ~1000 por cuadro, la mitad o
         * más iguales al anterior: letras, partículas, pedazos del nivel) */
        size_t a = offsetof(GpuDraw, color_pa), b = offsetof(GpuDraw, vs_in);
        /* las pruebas de visibilidad se suman: dos dibujos con prueba cuentan
         * lo mismo juntos (Halo 2 las deja encendidas todo el tiempo) */
        bool mk = (d->vs_pk || d->vs_in) && d->vs_consts && d->prim >= 5 && d->prim <= 10;
        c.merge = mk && g_merge_on && Q.prev_draw && !cnew && d->vs_mask == Q.prev.vs_mask && d->vs_key == Q.prev.vs_key &&
                  d->query == Q.prev.query &&
                  (d->vs_pk != NULL) == (Q.prev.vs_pk != NULL) &&
                  !memcmp((const uint8_t *)d + a, (const uint8_t *)&Q.prev + a, b - a);
        if (mk) {
            memcpy(&Q.prev, d, sizeof(Q.prev)); /* solo se miran el estado y estas marcas */
        }
        Q.prev_draw = mk;
    }
#ifndef __SWITCH__
    {
        static int dbg = -1;
        if (dbg < 0) {
            dbg = getenv("XBOXNX_DBG_C") != NULL;
        }
        c.c_hash = dbg && d->vs_consts ? fnv(1469598103934665603ull, d->vs_consts, sizeof(Q.cur_c)) | 1 : 0;
    }
#endif
#undef c
    uint8_t *q = p + sizeof(QHdr) + q_al(sizeof(CDraw));
    if (cnew) {
        memcpy(q, d->vs_consts + (size_t)c_first * 4, n_c);
        memcpy(Q.last_c + (size_t)c_first * 4, d->vs_consts + (size_t)c_first * 4, n_c);
        Q.last_c_ok = true;
    }
    if (n_verts) memcpy(p + o_verts, d->verts, n_verts);
    if (n_in) memcpy(p + o_in, d->vs_in, n_in);
    if (n_pk) memcpy(p + o_pk, d->vs_pk, n_pk);
    if (n_idx) memcpy(p + o_idx, d->vs_idx, n_idx);
    if (n_src) memcpy(p + o_src, d->vs_src, n_src);
    for (int i = 0; i < 4; i++) { /* antes de dejarlo ver */
        if (d->tex[i].on) {
            rt_usa(d->tex[i].data, Q.wpos + len);
            rt_usa(d->tex[i].pal, Q.wpos + len);
        }
    }
    q_commit(len, true);
    G.st.ns_enq += now_ns() - t0;
    G.st.mt_draws++;
    g_zone = zone_enq;
    return true;
}

bool gpu_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask)
{
    if (!Q.on) {
        return impl_clear_color(pa, pitch, h, x0, y0, x1, y1, argb, mask);
    }
    if (!G.on || !G.ram || pitch < 4 || h <= 0) {
        return false;
    }
    CClear c = {pa, pitch, argb, 0, 0, mask, h, x0, y0, x1, y1, {0}};
    q_simple(C_CLEAR_C, &c, sizeof(c));
    return true;
}

bool gpu_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d)
{
    if (!Q.on) {
        return impl_clear_zeta(pa, zpitch, h, x0, y0, x1, y1, value, zfmt, flags, d);
    }
    if (!G.on || !(flags & 3)) {
        return false;
    }
    CClear c = {pa, zpitch, 0, value, zfmt, flags, h, x0, y0, x1, y1, {0}};
    if (d) {
        c.d = *d;
    }
    q_simple(C_CLEAR_Z, &c, sizeof(c));
    return true;
}

void gpu_display_mode(uint32_t w, bool otro)
{
#ifdef XBOXNX_VULKAN
    gvk_display_mode(w, otro);
#else
    (void)w, (void)otro;
#endif
}

void gpu_flush_surface_async(uint32_t pa)
{
    uint32_t v[2] = {pa, gpu_ram_turno()};
    if (!Q.on) {
        impl_flush_surface_async(v[0], v[1]);
        return;
    }
    q_simple(C_FLIP, v, 8);
}

void gpu_end_frame(void)
{
    if (!Q.on) {
        impl_end_frame();
        return;
    }
    Q.frames_in++;
    q_simple(C_END_FRAME, NULL, 0);
}

/* v0.18.74: cuántos cuadros terminados por el juego todavía no hizo el hilo
 * de la GPU (-1 sin el hilo). */
int gpu_frames_behind(void)
{
    if (!Q.on) {
        return -1;
    }
    uint64_t d = __atomic_load_n(&Q.frames_done, __ATOMIC_ACQUIRE);
    return Q.frames_in > d ? (int)(Q.frames_in - d) : 0;
}

void gpu_invalidate(uint32_t pa, uint32_t len)
{
    if (!Q.on) {
        impl_invalidate(pa, len);
        return;
    }
    uint32_t v[2] = {pa, len};
    q_simple(C_INVAL, v, 8);
}

void gpu_query_reset(void)
{
    if (!Q.on) {
        impl_query_reset();
        return;
    }
    q_simple(C_QRESET, NULL, 0);
}

bool gpu_query_report(uint32_t pa, uint64_t stamp)
{
#if defined(XBOXNX_VULKAN)
    if (g_vk && G.on) {
        if (!Q.on) {
            return gvk_query_report(pa, stamp, gpu_ram_turno());
        }
        uint64_t v[2] = {pa | (uint64_t)gpu_ram_turno() << 32, stamp};
        q_simple(C_QREPORT, v, 16);
        return true;
    }
#endif
    (void)pa, (void)stamp;
    return false;
}

void gpu_readback_poll(void)
{
    if (!Q.on) {
        impl_readback_poll(); /* con el hilo, lo hace él cuando no tiene órdenes */
    }
}

int gpu_vs_state(uint64_t key)
{
    if (!Q.on) {
        return impl_vs_state(key);
    }
    if (!G.on) {
        return 2;
    }
    int st = vt_get(key);
    return st == 2 ? 1 : st == 3 ? 2 : 0;
}

bool gpu_vs_prepare(uint64_t key, const char *src)
{
    if (!Q.on) {
        return impl_vs_prepare(key, src);
    }
    if (!G.on) {
        return false;
    }
    int st = vt_get(key);
    if (st == 2) {
        return true;
    }
    if (st == 3) {
        return false;
    }
    G.st.vs_deferred++; /* este dibujo, por la CPU; el hilo lo compila */
    if (st == 0 && src) {
        vt_set(key, 1);
        size_t l = strlen(src) + 1;
        uint32_t len = q_al(sizeof(QHdr) + 8 + l);
        uint8_t *p = q_reserve(len);
        QHdr *h = (QHdr *)(void *)p;
        h->type = C_COMPILE;
        h->len = len;
        memcpy(p + sizeof(QHdr), &key, 8);
        memcpy(p + sizeof(QHdr) + 8, src, l);
        q_commit(len, false);
    }
    return false;
}

/* las que esperan respuesta */
static void c_flush_surface(void *a) { impl_flush_surface(*(uint32_t *)a); }
void gpu_flush_surface(uint32_t pa)
{
    if (!Q.on) {
        impl_flush_surface(pa);
        return;
    }
    q_call(c_flush_surface, &pa);
}

static void c_flush_all(void *a) { (void)a; impl_flush_all(); }
void gpu_flush_all(void)
{
    if (!Q.on) {
        impl_flush_all();
        return;
    }
    q_call(c_flush_all, NULL);
}

static void c_query_collect(void *a) { *(uint32_t *)a = impl_query_collect(); }
uint32_t gpu_query_collect(void)
{
    if (!Q.on) {
        return impl_query_collect();
    }
    uint32_t v = 0;
    q_call(c_query_collect, &v);
    return v;
}

static void c_reset(void *a) { (void)a; impl_reset(); }
void gpu_reset(void)
{
    if (!Q.on) {
        impl_reset();
        return;
    }
    Q.last_c_ok = false;
    q_call(c_reset, NULL);
}

typedef struct { uint8_t *ram; uint32_t size; } ASetRam;
static void c_set_ram(void *a) { impl_set_ram(((ASetRam *)a)->ram, ((ASetRam *)a)->size); }
void gpu_set_ram(uint8_t *ram, uint32_t size)
{
    if (!Q.on) {
        impl_set_ram(ram, size);
        return;
    }
    ASetRam a = {ram, size};
    q_call(c_set_ram, &a);
}

static void c_enable(void *a) { impl_enable(*(bool *)a); }
void gpu_enable(bool on)
{
    if (!Q.on) {
        impl_enable(on);
        return;
    }
    q_call(c_enable, &on);
}

typedef struct { const uint32_t *rgba; int w, h; bool ok; } APresent;
static void c_present(void *a)
{
    APresent *p = a;
    p->ok = impl_present_ui(p->rgba, p->w, p->h);
}
bool gpu_present_ui(const uint32_t *rgba, int w, int h)
{
    if (!Q.on) {
        return impl_present_ui(rgba, w, h);
    }
    APresent a = {rgba, w, h, false};
    q_call(c_present, &a);
    return a.ok;
}

bool gpu_vulkan(void) { return g_vk; }
#if defined(XBOXNX_VULKAN)
static void c_direct(void *a) { gvk_direct(*(bool *)a); }
bool gpu_direct_ready(void) { return g_vk && gvk_direct_ready(); }
bool gpu_direct_failed(void) { return g_vk && gvk_direct_failed(); }
bool gpu_direct_live(void) { return g_vk && gvk_direct_live(); }
void gpu_direct(bool on)
{
    if (!g_vk) {
        return;
    }
    if (!Q.on) {
        gvk_direct(on);
        return;
    }
    q_call(c_direct, &on);
}
void gpu_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h) { gvk_display(paso, fill, win_w, win_h); }
void gpu_trabajo(uint64_t *ns, uint32_t *n) { gvk_trabajo(ns, n); }
void gpu_detalle(bool on) { gvk_detalle(on); }
void gpu_filtro(unsigned n) { gvk_filtro(n); }
void gpu_overlay(const uint32_t *rgba) { gvk_overlay(rgba); }
void gpu_log_save(const char *path)
{
    if (g_vk) {
        gvk_log_save(path);
    }
}
#else
bool gpu_direct_ready(void) { return false; }
bool gpu_direct_failed(void) { return false; }
bool gpu_direct_live(void) { return false; }
void gpu_direct(bool on) { (void)on; }
void gpu_trabajo(uint64_t *ns, uint32_t *n) { *ns = 0, *n = 0; }
void gpu_detalle(bool on) { (void)on; }
void gpu_filtro(unsigned n) { (void)n; }
void gpu_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h) { (void)paso, (void)fill, (void)win_w, (void)win_h; }
void gpu_overlay(const uint32_t *rgba) { (void)rgba; }
void gpu_log_save(const char *path) { (void)path; }
#endif

static void c_exit(void *a) { (void)a; impl_exit(); }
void gpu_exit(void)
{
    if (Q.on) {
        q_call(c_exit, NULL); /* la GPU se cierra en su hilo (tiene el contexto) */
        q_stop();
        return;
    }
    impl_exit();
}

#else /* XBOXNX_NO_GL: sin GPU, todo por software */

static GpuStats g_nost;
bool gpu_vulkan(void) { return false; }
bool gpu_direct_ready(void) { return false; }
bool gpu_direct_failed(void) { return false; }
bool gpu_direct_live(void) { return false; }
void gpu_direct(bool on) { (void)on; }
void gpu_trabajo(uint64_t *ns, uint32_t *n) { *ns = 0, *n = 0; }
void gpu_detalle(bool on) { (void)on; }
void gpu_filtro(unsigned n) { (void)n; }
void gpu_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h) { (void)paso, (void)fill, (void)win_w, (void)win_h; }
void gpu_overlay(const uint32_t *rgba) { (void)rgba; }
void gpu_log_save(const char *path) { (void)path; }
bool gpu_init(void *nwin) { (void)nwin; return false; }
void gpu_set_merge(bool on) { (void)on; }
void gpu_set_precompile(bool on) { (void)on; }
bool gpu_ready(void) { return false; }
void gpu_enable(bool on) { (void)on; }
bool gpu_enabled(void) { return false; }
static char g_noinfo[160] = "sin GL";
const char *gpu_info(void) { return g_noinfo; }
void gpu_set_info(const char *t) { snprintf(g_noinfo, sizeof(g_noinfo), "%s", t); }
void (*gpu_log)(const char *paso);
bool gpu_draw(const GpuDraw *d) { (void)d; return false; }
bool gpu_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask)
{
    (void)pa, (void)pitch, (void)h, (void)x0, (void)y0, (void)x1, (void)y1, (void)argb, (void)mask;
    return false;
}
bool gpu_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d)
{
    (void)pa, (void)zpitch, (void)h, (void)x0, (void)y0, (void)x1, (void)y1, (void)value, (void)zfmt, (void)flags, (void)d;
    return false;
}
void gpu_flush_surface(uint32_t pa) { (void)pa; }
uint32_t gpu_query_collect(void) { return 0; }
void gpu_query_reset(void) {}
bool gpu_query_report(uint32_t pa, uint64_t stamp) { (void)pa, (void)stamp; return false; }
void gpu_flush_surface_async(uint32_t pa) { (void)pa; }
void gpu_display_mode(uint32_t w, bool otro) { (void)w, (void)otro; }
void gpu_ram_lee(uint32_t pa, uint32_t len) { (void)pa, (void)len; }
unsigned gpu_ram_esperas(void) { return 0; }
int gpu_frames_behind(void) { return -1; }
void gpu_prof_text(char *out, size_t n) { if (n) out[0] = 0; }
void gpu_fsx_set(int mode) { (void)mode; }
void gpu_readback_poll(void) {}
void gpu_flush_all(void) {}
void gpu_invalidate(uint32_t pa, uint32_t len) { (void)pa, (void)len; }
void gpu_end_frame(void) {}
int gpu_vs_state(uint64_t key) { (void)key; return 2; }
bool gpu_vs_prepare(uint64_t key, const char *src) { (void)key, (void)src; return false; }
bool gpu_present_ui(const uint32_t *rgba, int w, int h) { (void)rgba, (void)w, (void)h; return false; }
const GpuStats *gpu_stats(void) { return &g_nost; }
void gpu_set_ram(uint8_t *ram, uint32_t size) { (void)ram, (void)size; }
void gpu_reset(void) {}
void gpu_set_link_budget(uint64_t ns) { (void)ns; }
void gpu_exit(void) {}
bool gpu_thread_start(void) { return false; }
int gpu_thread_zone(void) { return -2; }
void gpu_batch(bool on) { (void)on; }
void *gpu_thread_ptr(void) { return NULL; }
void gpu_perf_text(char *out, size_t n) { if (n) out[0] = 0; }

#endif
