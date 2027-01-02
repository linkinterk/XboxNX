/*
 * XboxNX — etapa 4c: el dibujo del NV2A con la GPU de la Switch (OpenGL 3.3
 * core sobre mesa/nouveau, con EGL).
 *
 * nv2a_sw.c sigue siendo el que lleva el estado de Kelvin, lee los vértices
 * y corre el vertex shader del juego en el CPU; aquí se rasteriza: los
 * triángulos, las texturas, los register combiners (un solo shader que los
 * interpreta con uniforms, sin compilar uno por estado), la mezcla y el Z.
 * Cada superficie de color del juego es una textura de GL (con su FBO); se
 * copia a la RAM del Xbox al hacer flip (para la pantalla) y cuando el CPU
 * la necesita. Si una superficie se usa como textura, se usa directo.
 *
 * Sin GL (o si falla), nv2a_sw.c dibuja por software como antes.
 */
#ifndef XBOXNX_GPU_H
#define XBOXNX_GPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Floats por vértice ya transformado (el OutVert de nv2a_sw.c):
 * pos[4], col0[4], col1[4], tex[4][4], fog. */
#define GPU_VERT_FLOATS 29

typedef struct GpuTex {
    bool on;
    unsigned mode;          /* modo del texture shader (1 2D, 3 cubo, 4 pass-through...) */
    uint32_t addr;          /* dirección física (para reconocer superficies) */
    uint32_t fmt, w, h;
    uint32_t depth;         /* v0.20.15: capas de una textura 3D (0: no lo es); decode las da por face */
    bool cube, linear, bilinear;
    uint8_t sgn;            /* componentes con signo (1 R, 2 G, 4 B, 8 A): en Vulkan se suben + 128 */
    /* v0.18.85: ALPHAKILLEN (bit 2 del control 0): el píxel se descarta si
     * la alfa de la textura es 0 (la barra del escudo de Halo 2) */
    bool akill;
    /* v0.18.70: el filtro de lejos con mipmaps (0 no; 1 el nivel más cercano,
     * 2 mezclando niveles) y la anisotropía que pide el juego (1..4) */
    uint8_t mip, aniso;
    unsigned aw;            /* el de la tercera coordenada (3D) */
    unsigned au, av;        /* modos de dirección (1 wrap, 2 mirror, 4 borde, otros clamp) */
    uint32_t border;        /* v0.22.5: el color de afuera con el modo 4 (0xAARRGGBB) */
    const uint8_t *data;    /* para el hash del contenido */
    uint32_t bytes;
    const uint8_t *pal;     /* paleta (P8) para el hash */
    uint32_t pal_bytes;
    /* decodificar la cara face (0..5) a w*h ARGB (0xAARRGGBB); ctx: una copia
     * de lo que necesita (el dibujo puede correr en el hilo de la GPU, cuando
     * el estado de nv2a_sw ya es otro) */
    void (*decode)(const void *ctx, int face, uint32_t *out);
    uint64_t ctx[16];
} GpuTex;

/* v0.20.50: la superficie de color, como la entiende la gráfica (los campos de GpuDraw) */
typedef struct GpuDest {
    uint32_t pa, pitch;
    bool swz;
    unsigned b8;
    int w, h;
} GpuDest;

typedef struct GpuDraw {
    unsigned prim;          /* 5 triángulos, 6 tira, 7 abanico, 8 quads, 9 tira de quads, 10 polígono */
    unsigned nverts;
    const float *verts;     /* nverts * GPU_VERT_FLOATS */
    /* destino */
    uint32_t color_pa, pitch;
    bool swz;               /* v0.18.65: con swizzle (pitch = ancho * 4, potencias de 2) */
    int swz_h;              /* su alto entero (la superficie tiene este alto) */
    unsigned fmt;           /* 4..8: 32 bits (8: con alfa) */
    unsigned b8;            /* v0.20.39: en el Xbox es de 8 bits (1: B8), de dos canales (2: G8B8) o de 16 lineal (3: 565, 4: 555); aquí, de 32 */
    int w, h;               /* tamaño de la superficie (pitch/4 x y1) */
    uint32_t zeta_pa, zpitch;
    unsigned zfmt;          /* 1 Z16, 2 Z24S8; 0 sin Z */
    float zmax;
    bool wbuf;              /* v0.22.6: SET_CONTROL0 Z_PERSPECTIVE: la profundidad es w (solo Vulkan) */
    float clip_min;         /* SET_CLIP_MIN: el arma en primera persona tiene uno más cerca */
    int x0, y0, x1, y1;     /* recorte */
    int ax, ay;             /* v0.20.61: con antialiasing, cuántas muestras por píxel a lo ancho y a lo alto (0: una) */
    /* estado */
    bool blend, dtest, dmask, cull, atest;
    uint32_t sfac, dfac, beq, bcolor, dfunc, cull_face, front_face, cmask, afunc, aref;
    uint32_t cctl, c_icw[8], a_icw[8], c_ocw[8], a_ocw[8], factor0[8], factor1[8], fcw0, fcw1, fog_color;
    /* v0.18.70: lo que faltaba del estado del NV2A */
    uint32_t fc0, fc1;          /* las constantes del combinador final (SET_SPECULAR_FOG_FACTOR) */
    bool fog;                   /* niebla: el factor sale de oFog del vertex program */
    uint32_t fog_mode;          /* 0x2601 lineal, 0x800 exp, 0x801 exp2 (0x802..0x804: con valor absoluto) */
    float fog_p[3];
    uint32_t fog_gen;           /* v0.18.89: SET_FOG_GEN_MODE (0 la alfa del especular) */
    bool poff;                  /* desplazamiento de profundidad (calcomanías sobre paredes) */
    float poff_factor, poff_bias;
    bool stest, swrite;         /* esténcil (solo con Z24S8) */
    bool spec, spec_a1;         /* el color especular (oD1) encendido, y con alfa 1 */
    bool psprite;               /* puntos: la etapa 3 toma la coordenada dentro del punto */
    float psize;                /* puntos: el tamaño (>0) o -1 si lo da oPts del programa */
    uint32_t sfunc, sref, sfmask, smask, sop_fail, sop_zfail, sop_zpass;
    GpuTex tex[4];
    /* v0.20.14: las etapas que leen a otra: de cuál (bits 16..23) y cómo se
     * vuelve vector (bits 0..11); y por etapa la matriz 2x2, la escala y el
     * corrimiento de BUMPENVMAP */
    uint32_t other_input;
    float bump[4][6];
    bool sgn_val;           /* v0.20.16: el valor con signo cuenta (combinadores, productos punto); si no, solo el desplazamiento */
    float eye[3];           /* v0.20.15: SET_EYE_VECTOR (DOT_RFLCT_SPEC_CONST) */
    /* 4c: el vertex shader en el GPU. Si vs_in no es NULL, verts no se usa:
     * vs_in son las entradas de cada vértice (nverts x 16 x 4 floats), vs_mask
     * las que usa el programa, vs_consts las 192 constantes, vs_key el hash
     * del programa y vs_src su GLSL (vsh_glsl). */
    const float *vs_in;
    uint16_t vs_mask;
    const float *vs_consts;
    /* v0.20.40: si c_tramo, desde el dibujo anterior con programa solo pudieron
     * cambiar de la c_lo a la c_hi (c_lo > c_hi: ninguna) */
    bool c_tramo;
    uint8_t c_lo, c_hi;
    uint64_t vs_key;
    const char *vs_src;
    /* etapa 5: o en vez de vs_in, los vértices ya empaquetados (solo los
     * atributos de vs_mask, vs_pk_n vértices) y, si vs_idx, los índices
     * (vs_nidx, ya en triángulos para los quads) */
    const float *vs_pk;
    unsigned vs_pk_n;
    const uint32_t *vs_idx;
    unsigned vs_nidx;
    /* v0.22.0: no es 0: vs_pk sigue ahí hasta que la GPU termine el cuadro (no
     * hay que copiarlo a la cola) y el mismo número son los mismos vértices */
    uint64_t vs_pk_id;
    bool vs_fijo; /* v0.20.26: y ese número vale en los cuadros que siguen (modelos que no cambian) */
    bool query; /* contar los píxeles que pasan Z (prueba de visibilidad) */
    unsigned epoch; /* v0.20.23: g_gpu_epoch cuando se armó */
} GpuDraw;

/* v0.20.23: sube con cada semáforo que suelta el push buffer: desde ahí el juego
 * sabe que lo de antes se dibujó, y puede escribir otra cosa en la memoria de
 * una textura sin esperar al cuadro que sigue. */
extern unsigned g_gpu_epoch;
/* v0.20.75: sin el aire caliente de GTA: San Andreas (gpu_vk.c) */
extern bool g_gpu_sin_aire;

/* nwin: el NWindow de la Switch (NULL en la PC: sin ventana). */
bool gpu_init(void *nwin);
/* Opcional: recibe cada paso de gpu_init (para un registro en la SD). */
extern void (*gpu_log)(const char *paso);
void gpu_set_info(const char *t);
bool gpu_ready(void);
/* Activar/desactivar el dibujo por GPU (con GL listo). */
void gpu_enable(bool on);
bool gpu_enabled(void);
const char *gpu_info(void);

/* v0.18.90: juntar en el hilo de la GPU dibujos seguidos con el mismo estado. */
void gpu_set_merge(bool on);
/* v0.18.91: compilar los programas guardados de otras veces cuando el hilo de la GPU no tiene nada que hacer. */
void gpu_set_precompile(bool on);
/* Dibujar; false: no se pudo (lo hace el software). */
bool gpu_draw(const GpuDraw *d);
/* Borrar el rectángulo [x0,x1)x[y0,y1) de la superficie de color (mask: bits
 * ARGB 0xF) o de Z/stencil (flags 1 Z, 2 stencil). false: no tiene superficie
 * en la GPU (que lo haga la RAM). */
bool gpu_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask);
/* d: la superficie de color que va con ese Z (o NULL: la última en que se dibujó) */
bool gpu_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d);
/* Copiar a la RAM la superficie que empieza en pa (la que se va a mostrar). */
void gpu_flush_surface(uint32_t pa);
/* Etapa 5: igual pero sin esperar a la GPU (la RAM se pone al día después:
 * gpu_readback_poll o cuando algo necesite esa RAM). */
void gpu_flush_surface_async(uint32_t pa);
/* v0.20.57: lo que la gráfica copia a la RAM llega tarde (el cuadro terminado, al
 * terminar el siguiente). Si mientras tanto el juego soltó esa memoria, ahí ya hay
 * otra cosa y no se escribe. turno: el momento en que el juego lo pidió; suelta: la
 * memoria contigua que devuelve; entra/sale: alrededor de cada copia (con entra
 * false no se copia, y sale no se llama). */
uint32_t gpu_ram_turno(void);
void gpu_ram_suelta(uint32_t pa, uint32_t len);
bool gpu_ram_entra(uint32_t pa, uint32_t len, uint32_t turno);
void gpu_ram_sale(void);
unsigned gpu_ram_tarde(void); /* copias que ya no valían */
/* v0.20.57: antes de soltar esa memoria: si el hilo de la GPU todavía va a leer de
 * ahí la textura de un dibujo que el juego ya dio por hecho, lo espera. */
void gpu_ram_lee(uint32_t pa, uint32_t len);
unsigned gpu_ram_esperas(void);
void gpu_display_mode(uint32_t w, bool otro); /* v0.20.48: el ancho de la pantalla que puso el juego, y si cambió de modo (desde cualquier hilo) */
void gpu_readback_poll(void);
/* Las pruebas de visibilidad: la suma de los píxeles que pasaron desde el
 * último reset (espera a la GPU), y empezar de nuevo. */
uint32_t gpu_query_collect(void);
void gpu_query_reset(void);
/* v0.22.4, solo Vulkan: el informe se escribe en pa cuando la GPU termina (sin
 * esperarla). false: no hay Vulkan, contestar con gpu_query_collect. */
bool gpu_query_report(uint32_t pa, uint64_t stamp);
/* Copiar a la RAM todas las superficies (antes de que el CPU lea). */
void gpu_flush_all(void);
/* La RAM de la superficie cambió por otro lado: volver a subirla. */
void gpu_invalidate(uint32_t pa, uint32_t len);
/* Fin de cuadro (limpia lo que no se usó en un rato). */
void gpu_end_frame(void);
/* Cuadros que el hilo de la GPU todavía no terminó (-1: sin el hilo). */
int gpu_frames_behind(void);
/* v0.18.76: el tiempo del chip de la GPU por destino desde la vez anterior (para el resumen). */
void gpu_prof_text(char *out, size_t n);
/* v0.18.76, para las pruebas: fragment shaders a la medida (0 no, 1 normal, 2 todos ya). */
void gpu_fsx_set(int mode);
#ifndef __SWITCH__
void gpu_dbg_consts(unsigned *bad, unsigned *ok);
#endif

/* La pantalla de la app con GL (1280x720 RGBA): true si se mostró. */
bool gpu_present_ui(const uint32_t *rgba, int w, int h);

typedef struct GpuStats {
    unsigned draws, fallbacks, uploads, flushes, surfaces, textures;
    unsigned main_w, main_h;   /* v0.20.48: el destino principal (Vulkan) */
    unsigned tex_checks;       /* v0.20.23: texturas leídas enteras para ver si cambiaron, y cuántos bytes */
    uint64_t tex_check_bytes;
    uint64_t ztex;   /* v0.20.21: la profundidad leída como textura */
    unsigned splits; /* v0.20.20: envíos de más, por cuadros demasiado grandes para uno */
    unsigned lost; /* v0.20.18: veces que la gráfica se cayó y se abrió otra vez */
    unsigned vs_draws, vs_progs, vs_bad, vs_cached, vs_saved, vs_const_vec;
    unsigned vs_known, vs_pre; /* vertex shaders guardados en la SD de otras veces y cuántos ya se compilaron por adelantado */
    unsigned zp_reports, zp_zero, zp_blind; /* v0.22.7: informes de visibilidad escritos, con 0 y sin medir */
    uint64_t zp_ns;       /* cuánto tardó cada uno desde que se pidió */
    unsigned vk_reused; /* v0.22.0: dibujos cuyos vértices ya estaban en la memoria de la GPU */
    unsigned vs_wait; /* v0.21.0, Vulkan: dibujos con los vértices en la CPU mientras su pipeline se compila */
    unsigned vs_skip; /* v0.20.27: de esos, los que no se dibujaron: ya se había ido mucho tiempo del cuadro en otros */
    unsigned vs_deferred; /* dibujos que esperaron un cuadro a que su programa se compile (los hizo la CPU) */
    bool sso;             /* programas por etapa: el fragment shader se compila una sola vez */
    uint64_t ns_link;     /* tiempo compilando programas */
    uint64_t ns_rp;       /* tiempo dentro de glReadPixels al terminar cada cuadro */
    unsigned clears_c, clears_z, clear_bind, clear_new;
    /* etapa 5: la GPU en su hilo */
    bool mt;
    unsigned mt_draws, mt_lost, syncs;
    unsigned merged, merge_calls; /* v0.18.90: dibujos juntados con el anterior / llamadas que juntaron */
    uint64_t ns_busy;  /* el hilo de la GPU ejecutando órdenes */
    uint64_t ns_enq;   /* el juego copiando dibujos a la cola */
    uint64_t ns_qwait; /* el juego esperando lugar en la cola (la GPU no da abasto) */
    uint64_t ns_sync;  /* el juego esperando una respuesta del hilo */
    uint64_t q_max;    /* lo más lleno que estuvo la cola (bytes) */ /* borrados de color / Z, cuántos cambiaron de FBO, cuántos crearon superficie */
    int rp_mode;          /* 0 probando, 1 BGRA, 2 RGBA (cambiando R y B en la CPU) */
    uint64_t sflushes, ns_sflush; /* lecturas de superficies que no podían esperar */
    /* v0.18.61: por qué (0 una textura sobre lo dibujado, 1 el dibujo por
     * software, 2 todo de una vez, 3 otro) y un ejemplo de la de textura */
    uint64_t sfl_why[5];  /* v0.18.68: [3] otro tamaño o formato en la misma dirección, [4] echada por falta de lugar */
    uint64_t surf_alias; /* v0.18.70: superficies nuevas en una dirección donde ya había otra de otro ancho */
    uint32_t sfl_chg_pa, sfl_chg_old, sfl_chg_new; /* un ejemplo de [3]: pitch/4 << 16 | alto (y swizzle en el bit 15) */
    uint64_t swz_direct; /* v0.18.65: texturas con swizzle tomadas directo de una superficie */
    unsigned aire; /* v0.20.75: dibujos del aire caliente que no se hicieron (g_gpu_sin_aire) */
    uint32_t sfl_tex_addr, sfl_tex_fmt, sfl_tex_wh, sfl_surf_pa, sfl_surf_wh, sfl_surf_pitch;
    bool sfl_tex_linear;
    int rp_cs;            /* el cuadro con compute shader: 0 sin probar, 1 se usa, 2 no dio lo mismo, 3 no hay */
    unsigned rp_us[2];    /* µs por lectura con cada forma, en la prueba */
    unsigned indexed; /* etapa 5: dibujos con índices (cada vértice una vez) */
    unsigned queries; /* informes de visibilidad leídos */
    bool bin_ok;      /* el driver da binarios de programas (la caché de shaders en la SD funciona) */ /* 4c: dibujos con el vertex shader en el GPU, programas, los que no compilaron */
    uint64_t upload_bytes;
    uint64_t mipmaps;    /* v0.18.70: texturas a las que se les hicieron los niveles reducidos */
    uint64_t points_lines; /* v0.18.70: dibujos de puntos o líneas (antes no salían) */
    unsigned aniso_max;  /* la anisotropía del driver (1: no hay) */
    unsigned q_bad; /* v0.18.78: órdenes de la cola rotas (descartadas; no debería pasar) */
    unsigned fsx_built, fsx_cached, fsx_bad; /* v0.18.76: fragment shaders a la medida: compilados, de la SD, que no compilaron */
    uint64_t fsx_draws;                       /* dibujos con uno de esos */
    uint64_t ns_rwait, ns_rcopy; /* v0.18.76: al leer un cuadro, esperando a la GPU y copiando a la RAM */
    uint64_t ns_draw, ns_tex, ns_read, ns_vbuf, ns_query, ns_call; /* etapa 5: tiempo en gpu_draw (todo), en decodificar+subir texturas y en leer cuadros a la RAM */
} GpuStats;
const GpuStats *gpu_stats(void);
/* Cuánto tiempo de programas nuevos se compila por cuadro antes de dejar los
 * demás para el siguiente (replay lo quita para comparar imágenes). */
void gpu_set_link_budget(uint64_t ns);
/* El vertex program con esa clave: 0 no lo tiene, 1 listo, 2 no compila. */
int gpu_vs_state(uint64_t key);
/* Deja listo el programa (lo compila con src si falta y hay tiempo en este
 * cuadro). false: este dibujo lo transforma la CPU. */
bool gpu_vs_prepare(uint64_t key, const char *src);
/* Al salir de la app. */
void gpu_exit(void);
/* Etapa 5: pasar el dibujo a un hilo propio (con gpu_init hecho). false: sigue en este. */
bool gpu_thread_start(void);
/* Para el muestreo: qué hace el hilo de la GPU (-2 no hay hilo, -1 espera órdenes, si no la zona de prof.h). */
int gpu_thread_zone(void);
/* v0.20.24: true: los dibujos que siguen vienen en tanda (el hilo de la GPU se
 * despierta cada tantos); false: se acabó, que haga lo que haya. */
void gpu_batch(bool on);
/* v0.20.22: el hilo (Thread de libnx), para mirar su pila; NULL: no hay. */
void *gpu_thread_ptr(void);
/* v0.20.22: dónde se va el cuadro en la gráfica desde la llamada anterior (para resumen.txt); "" sin Vulkan. */
void gpu_perf_text(char *out, size_t n);

/* v0.20.0: con Vulkan (XboxNX_vulkan.nro, vulkan_render.txt y
 * vulkan_directo.txt), el juego directo en la ventana. ready: se puede;
 * direct(true) después de cerrar el framebuffer de la app, direct(false)
 * antes de abrirlo (espera al hilo de la GPU); failed: hay que abrirlo ya. */
#define GPU_OV_W 640
#define GPU_OV_H 80
bool gpu_vulkan(void);
bool gpu_direct_ready(void);
bool gpu_direct_failed(void);
bool gpu_direct_live(void); /* ya salió algún cuadro así */
void gpu_direct(bool on);
/* La escala interna (1 a 3), estirar a toda la pantalla y el tamaño de la ventana. */
void gpu_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h); /* paso: la resolución (resauto.h) */
void gpu_trabajo(uint64_t *ns, uint32_t *n); /* v0.20.51: lo que lleva trabajando la gráfica, y en cuántos cuadros */
void gpu_detalle(bool on); /* v0.20.56: las texturas que se ven de lado, nítidas */
void gpu_filtro(unsigned n); /* v0.20.74: el de la imagen final (Vulkan): 0 no, 1 natural, 2 fuerte */
/* El recuadro de arriba a la izquierda (GPU_OV_W x GPU_OV_H, RGBA con alfa), o NULL. */
void gpu_overlay(const uint32_t *rgba);
/* v0.20.18: lo que dijo la gráfica (Vulkan) hasta ahora, a path; NULL: a
 * switch/XboxNX/vulkan.txt. Sin Vulkan no hace nada. */
void gpu_log_save(const char *path);

/* Olvidar todas las superficies y texturas (otra ejecución, o la RAM cambió por otro lado). */
void gpu_reset(void);
/* La RAM del Xbox (para subir y bajar superficies). */
void gpu_set_ram(uint8_t *ram, uint32_t size);

#endif
