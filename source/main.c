/*
 * XboxNX — etapa 1: cargador, con interfaz gráfica.
 *
 * Biblioteca de juegos de sdmc:/xbox/ en tarjetas (con la imagen que trae
 * cada disco), detalle del juego y pruebas de hardware para la etapa 2.
 *
 * Basado en hakuX (https://github.com/rfandango/hakuX), GPL-3.0-or-later.
 */
#include <dirent.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <switch.h>

#include "game.h"
#include "idioma.h"
#include "gfx.h"
#include "kernel.h"
#include "fondo.h"
#include "memusb.h"
#include "net.h"
#include "cafe.h"
#include "loader.h"
#include "resauto.h"
#include "runner.h"
#include "dump.h"
#include "diag.h"
#include "probe.h"
#include "crash.h"
#include "clocks.h"
#include "sound.h"
#include "sampler.h"
#include "salida.h"
#include "gpu.h"
#include "vkprobe.h"
#include "hd.h"
#include "hw.h"
#include "ui.h"
#include "vibra.h"
#include "agacha.h"
#include "actualizar.h"
#include "enviar.h"
#include "usb/usb.h"
#include "prof.h"
#include "parches.h"
#include "workers.h"
#include "apu/apu.h"
#include <time.h>

#define APP_VER   "0.20.81"
#define GAMES_DIR "sdmc:/xbox"
#define MAX_GAMES 128

static uint32_t g_shadow[UI_W * UI_H];
static Framebuffer g_fb;
static bool g_direct;  /* v0.20.0: el juego está directo en la ventana (Vulkan) */
static void fb_open(void);
static void fb_close(void);
static bool g_fb_open; /* v0.20.0: con el juego directo en la ventana está cerrado */

/* ---- registro del arranque del GPU (sd:/switch/XboxNX/gpu.txt) ---- */
#define GPU_LOG "sdmc:/switch/XboxNX/gpu.txt"
#define GPU_FALLO "sdmc:/switch/XboxNX/gpu_fallo.txt"
static FILE *g_gpu_log;
static int g_gpu_frames; /* cuadros mostrados por OpenGL hasta escribir "listo" */

static void gpu_log_line(const char *t)
{
    if (g_gpu_log) {
        fprintf(g_gpu_log, "%s\n", t);
        fflush(g_gpu_log);
    }
}

static void gpu_log_close(void)
{
    if (g_gpu_log) {
        fclose(g_gpu_log);
        g_gpu_log = NULL;
    }
    gpu_log = NULL;
}

/* true: se puede intentar el GPU */
static bool gpu_check_previous(bool forzar)
{
    FILE *f = fopen(GPU_FALLO, "r");
    if (f) {
        /* cada versión nueva vuelve a probar (puede traer el arreglo) */
        char v[64] = "";
        if (!fgets(v, sizeof(v), f)) {
            v[0] = 0;
        }
        fclose(f);
        v[strcspn(v, "\r\n")] = 0;
        if (forzar || strcmp(v, "v" APP_VER) != 0) {
            remove(GPU_FALLO);
            f = NULL;
        }
    }
    if (f) {
        gpu_set_info("apagada: la vez pasada se cerró al iniciarla (ZR al abrir para reintentar)");
        return false;
    }
    f = fopen(GPU_LOG, "r");
    if (!f) {
        return true;
    }
    char line[200], last[200] = "";
    if (!fgets(line, sizeof(line), f) || strncmp(line, "v" APP_VER, strlen("v" APP_VER)) != 0) {
        fclose(f); /* de otra versión: se vuelve a probar */
        return true;
    }
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) {
            snprintf(last, sizeof(last), "%s", line);
        }
    }
    fclose(f);
    if (strcmp(last, "listo") == 0) {
        return true;
    }
    rename(GPU_LOG, GPU_FALLO);
    char t[260];
    snprintf(t, sizeof(t), "apagada: se cerró en \"%.100s\" (ZR al abrir para reintentar)", last);
    gpu_set_info(t);
    return false;
}


static UiCard g_cards[MAX_GAMES];
static int g_ncards;
static Game g_game;       /* el juego abierto en el detalle */
static Game g_scan;       /* para leer cada juego al cargar */
static ProbeResult g_probe;
static bool g_reopen; /* v0.20.22: al salir, abrir otra vez este .nro (se actualizó) */
static bool g_probe_done;
static UiState g_ui;
static Vm g_vm;
static Kernel g_kernel;
static void present(void);
static LoadReport g_load;
static Runner g_run;
static void estado_linea(char *o, unsigned n);
const char *g_app_version = APP_VER;
static int g_cap_seen;
static char g_cap_path[256]; /* v0.20.20: dónde va la captura en curso */
static bool g_ram_live;      /* la RAM del juego puede llevar datos de la cuenta de Xbox Live */

static void load_into_memory(void);

/* Etapa 2c: memoria limpia y el hilo de arranque en el intérprete. */
/* El tiempo virtual por instrucción (Y en el registro): 2 ns es un
 * Pentium III de 733 MHz; más, y el juego avanza más por cada instrucción
 * (sus esperas activas terminan antes) aunque crea tener una CPU lenta. */
/* v0.20.33: de serie 1 ns, con lo que Halo 2 da más cuadros desde que el JIT
 * es rápido y nunca va más rápido que un Xbox (era 8, de cuando iba a 6 FPS) */
static unsigned g_nspi = 1;
/* v0.20.49: el reloj del juego, el traductor y el núcleo de los gráficos solo están
 * en el menú si existe avanzado.txt, y si no, siempre van como deben: con el reloj
 * en 8 o los gráficos en el núcleo del juego, cualquiera se arrastra a 8 FPS y los
 * controles responden tarde (le pasó a Conker por un toque de la palanca). */
static bool g_avanzado;

/* Los ajustes que se recuerdan entre arranques (sdmc:/switch/XboxNX/ajustes.txt). */
#define AJUSTES "sdmc:/switch/XboxNX/ajustes.txt"

static bool g_pfifo_want = true; /* v0.18.79: el push buffer en su hilo (ajustes) */
/* v0.18.84: idioma y región de la consola, y la pantalla a 16:9 (ajustes) */
static unsigned g_lang = 5, g_region;
static unsigned g_idioma_menu; /* v0.20.72: el de XboxNX: 0 el de la Switch; si no, el de idioma.h + 1 */
static int g_idioma_switch = IDIOMA_EN;
static bool g_wide;
/* v0.18.89 (de la 0.18.86.4): la imagen del juego */
static unsigned g_res;       /* v0.20.51: la resolución: 0 automática; si no, el paso (resauto.h) + 1 */
static ResAuto g_resauto;
static bool g_detalle = true; /* v0.20.56: texturas nítidas de lado; se apaga solo si la gráfica no alcanza */
static unsigned g_hd = HD_SI;  /* v0.20.74: las texturas, más grandes (hd.h) */
static unsigned g_filtro = 1;  /* v0.20.74: el filtro de la imagen: 0 no, 1 natural, 2 fuerte */
/* con poca memoria (abierto desde el álbum) no hay lugar para agrandar nada */
static void hd_aplicar(void)
{
    unsigned u, t;
    crash_mem(&u, &t);
    hd_modo(gpu_vulkan() && g_detalle && t > 1500 ? g_hd : (unsigned)HD_NO);
}
static DetAuto g_detauto;
static unsigned g_vibra = VIBRA_NORMAL; /* v0.20.26 */
/* v0.20.39, límite de FPS: 0 según el juego, 1 no, 2 a 30. v0.20.43: cada juego
 * el suyo (puesto a 30 en uno, Shaolin Monks iba después en cámara lenta). */
static struct {
    unsigned titulo, v;
} g_limites[64];
static unsigned g_nlimites;

static unsigned limite_de(unsigned titulo)
{
    for (unsigned i = 0; i < g_nlimites; i++) {
        if (g_limites[i].titulo == titulo) {
            return g_limites[i].v;
        }
    }
    return 0;
}

static void limite_poner(unsigned titulo, unsigned v)
{
    unsigned i = 0;
    while (i < g_nlimites && g_limites[i].titulo != titulo) {
        i++;
    }
    if (i == sizeof(g_limites) / sizeof(g_limites[0])) {
        i = 0; /* lleno: el más viejo */
    } else if (i == g_nlimites) {
        g_nlimites++;
    }
    g_limites[i].titulo = titulo;
    g_limites[i].v = v;
}

static bool g_agacha = true; /* v0.20.28: Halo 2, agacharse caminando */
static bool g_toque;         /* v0.20.32: al jugar, tocar la pantalla muestra los datos */
static unsigned g_tema; /* v0.20.80: 0, moderna; 1, retro */
/* v0.20.81: el fondo: 0, el del tema; 1 a 4, los de fondo.h; 5, una imagen de fondos/ */
#define FONDOS_MIOS 5
static const Fondo k_fondos[FONDOS_MIOS] = {FONDO_N, FONDO_ONDAS, FONDO_NEON, FONDO_AURORA, FONDO_LISO};
static unsigned g_fondo;
static char g_fondo_img[200];
static bool g_anima = true; /* animaciones=0 en ajustes.txt: nada se mueve */
static bool g_reloj_auto = true; /* v0.20.69: el procesador, solo lo que haga falta */
static RelojAuto g_relojauto;
static RelojGpu g_relojgpu; /* v0.20.78 */
static bool g_aire; /* v0.20.75: el aire caliente de GTA: San Andreas (solo en ajustes.txt) */
static bool g_cafe_visto;    /* v0.20.63: el aviso del cafecito ya salió (sale una sola vez) */
static bool g_l3r3;          /* v0.20.62: y L3 + R3 también (y − y L3 captura): si no, son del juego */
static bool g_fps_on = true; /* v0.20.0: el contador sobre el juego en pantalla directa */
static int g_brillo, g_contraste = 100, g_saturacion = 100, g_gamma = 100;

static void imagen_aplicar(void) { gfx_set_adjust(g_brillo, g_contraste, g_saturacion, g_gamma); }

static void console_apply(void)
{
    kernel_set_console(g_lang, g_region, g_wide);
    snprintf(g_ui.console, sizeof(g_ui.console), TR("Idioma: %s · Región: %s · %s"), kernel_language_name(g_lang),
             kernel_region_name(g_region), g_wide ? "16:9" : "4:3");
    g_ui.wide = g_wide;
}

static void idioma_aplicar(void)
{
    idioma_poner(g_idioma_menu ? (int)g_idioma_menu - 1 : g_idioma_switch);
    console_apply();
}

static void ajustes_guardar(void)
{
    g_pfifo_want = hw_pfifo_wanted();
    FILE *f = fopen(AJUSTES, "w");
    if (f) {
        fprintf(f, "ajustes=3\nreloj=%u\ncuadros=%u\nnucleo_push=%d\nidioma=%u\nregion=%u\nancha=%d\n", g_nspi,
                hw_frameskip(), g_pfifo_want ? 1 : 0, g_lang, g_region, g_wide ? 1 : 0);
        fprintf(f, "resolucion=%u\nfps=%d\n", g_res, g_fps_on ? 1 : 0); /* v0.20.51 (antes, escala) */
        fprintf(f, "texturas_nitidas=%d\n", g_detalle ? 1 : 0); /* v0.20.56 */
        fprintf(f, "texturas_hd=%u\nfiltro=%u\n", g_hd, g_filtro); /* v0.20.74 */
        fprintf(f, "red=%d\n", net_mode()); /* v0.23.0 */
        fprintf(f, "idioma_menu=%u\n", g_idioma_menu); /* v0.20.72 */
        fprintf(f, "vibracion=%u\n", g_vibra); /* v0.20.26 */
        fprintf(f, "agacharse_caminando=%d\n", g_agacha ? 1 : 0); /* v0.20.28 */
        fprintf(f, "tocar_datos=%d\n", g_toque ? 1 : 0); /* v0.20.32 */
        fprintf(f, "l3r3_datos=%d\n", g_l3r3 ? 1 : 0); /* v0.20.62 */
        fprintf(f, "cafe_visto=%d\n", g_cafe_visto ? 1 : 0); /* v0.20.63 */
        fprintf(f, "tema=%u\n", g_tema); /* v0.20.80 */
        fprintf(f, "fondo=%u\nanimaciones=%d\n", g_fondo, g_anima ? 1 : 0); /* v0.20.81 */
        if (g_fondo_img[0]) {
            fprintf(f, "fondo_imagen=%s\n", g_fondo_img);
        }
        fprintf(f, "reloj_auto=%d\n", g_reloj_auto ? 1 : 0); /* v0.20.69 */
        fprintf(f, "aire_caliente=%d\n", g_aire ? 1 : 0); /* v0.20.75 */
        fprintf(f, "sonido_propio=%d\n", sound_propio() ? 1 : 0); /* v0.20.67 */
        for (unsigned i = 0; i < g_nlimites; i++) { /* v0.20.43 */
            if (g_limites[i].v) {
                fprintf(f, "limite=%08X:%u\n", g_limites[i].titulo, g_limites[i].v);
            }
        }
        fprintf(f, "brillo=%d\ncontraste=%d\nsaturacion=%d\ngamma=%d\n", g_brillo, g_contraste, g_saturacion, g_gamma);
        fclose(f);
    }
}

/* v0.20.33: la primera vez, el idioma de la Switch */
static unsigned idioma_switch(void)
{
    u64 code = 0;
    SetLanguage l = SetLanguage_ENUS;
    if (R_SUCCEEDED(setInitialize())) {
        if (R_SUCCEEDED(setGetSystemLanguage(&code))) {
            setMakeLanguage(code, &l);
        }
        setExit();
    }
    switch (l) {
    case SetLanguage_JA: return 2;
    case SetLanguage_DE: return 3;
    case SetLanguage_FR: case SetLanguage_FRCA: return 4;
    case SetLanguage_ES: case SetLanguage_ES419: return 5;
    case SetLanguage_IT: return 6;
    case SetLanguage_KO: return 7;
    case SetLanguage_ZHCN: case SetLanguage_ZHTW: case SetLanguage_ZHHANS: case SetLanguage_ZHHANT: return 8;
    case SetLanguage_PT: case SetLanguage_PTBR: return 9;
    default: return 1;
    }
}

static void ajustes_leer(void)
{
    {
        struct stat st;
        g_avanzado = stat("sdmc:/switch/XboxNX/avanzado.txt", &st) == 0;
    }
    FILE *f = fopen(AJUSTES, "r");
    if (!f) {
        g_lang = idioma_switch();
        hw_set_frameskip(3); /* hasta 2 cuadros sin dibujar, y solo si la gráfica va atrasada */
        return;
    }
    char line[64];
    /* v0.18.81: los ajustes de antes (sin "ajustes=2") no traen los cuadros
     * ni el push buffer: quedan los nuevos predeterminados (1/1, push buffer
     * en su núcleo); después se recuerda lo que se elija */
    bool v2 = false;
    while (fgets(line, sizeof(line), f)) {
        unsigned v;
        if (sscanf(line, "ajustes=%u", &v) == 1 && v >= 2) {
            v2 = true;
        } else if (sscanf(line, "reloj=%u", &v) == 1 && (v == 1 || v == 2 || v == 4 || v == 8)) {
            g_nspi = g_avanzado ? v : 1;
        } else if (v2 && sscanf(line, "cuadros=%u", &v) == 1 && v >= 1 && v <= 6) {
            hw_set_frameskip(v);
        } else if (v2 && sscanf(line, "nucleo_push=%u", &v) == 1) {
            g_pfifo_want = v != 0 || !g_avanzado;
            hw_pfifo_set(g_pfifo_want);
        } else if (sscanf(line, "idioma=%u", &v) == 1 && v >= 1 && v <= 9) {
            g_lang = v;
        } else if (sscanf(line, "idioma_menu=%u", &v) == 1 && v <= IDIOMA_N) {
            g_idioma_menu = v;
        } else if (sscanf(line, "region=%u", &v) == 1 && (v == 0 || v == 1 || v == 2 || v == 4)) {
            g_region = v;
        } else if (sscanf(line, "ancha=%u", &v) == 1) {
            g_wide = v != 0;
        } else if (sscanf(line, "resolucion=%u", &v) == 1 && v <= RES_N) {
            g_res = v;
        } else if (sscanf(line, "texturas_nitidas=%u", &v) == 1) {
            g_detalle = v != 0;
        } else if (sscanf(line, "texturas_hd=%u", &v) == 1 && v < HD_N) { /* v0.20.74 */
            g_hd = v;
        } else if (sscanf(line, "filtro=%u", &v) == 1 && v < 3) {
            g_filtro = v;
        } else if (sscanf(line, "red=%u", &v) == 1 && v <= 2) {
            net_set_mode((int)v);
        } else if (sscanf(line, "vibracion=%u", &v) == 1 && v < VIBRA_N) {
            g_vibra = v;
        } else if (sscanf(line, "agacharse_caminando=%u", &v) == 1) {
            g_agacha = v != 0;
        } else if (sscanf(line, "tocar_datos=%u", &v) == 1) {
            g_ui.touch = g_toque = v != 0;
        } else if (sscanf(line, "l3r3_datos=%u", &v) == 1) {
            g_l3r3 = v != 0;
        } else if (sscanf(line, "aire_caliente=%u", &v) == 1) { /* v0.20.75 */
            g_aire = v != 0;
        } else if (sscanf(line, "tema=%u", &v) == 1 && v < UI_TEMAS) { /* v0.20.80 */
            g_tema = v;
        } else if (sscanf(line, "fondo=%u", &v) == 1 && v <= FONDOS_MIOS) { /* v0.20.81 */
            g_fondo = v;
        } else if (sscanf(line, "animaciones=%u", &v) == 1) {
            g_anima = v != 0;
        } else if (!strncmp(line, "fondo_imagen=", 13)) {
            line[strcspn(line, "\r\n")] = 0;
            snprintf(g_fondo_img, sizeof(g_fondo_img), "%.199s", line + 13);
        } else if (sscanf(line, "reloj_auto=%u", &v) == 1) {
            g_reloj_auto = v != 0;
        } else if (sscanf(line, "sonido_propio=%u", &v) == 1) {
            sound_set_propio(v != 0);
        } else if (sscanf(line, "cafe_visto=%u", &v) == 1) {
            g_cafe_visto = v != 0;
        } else if (!strncmp(line, "limite=", 7)) { /* v0.20.43: el de antes, para todos los juegos, ya no vale */
            unsigned t;
            if (sscanf(line, "limite=%x:%u", &t, &v) == 2 && v <= 2) {
                limite_poner(t, v);
            }
        } else if (sscanf(line, "fps=%u", &v) == 1) {
            g_fps_on = v != 0;
        } else {
            int iv;
            if (sscanf(line, "brillo=%d", &iv) == 1 && iv >= -50 && iv <= 50) {
                g_brillo = iv;
            } else if (sscanf(line, "contraste=%d", &iv) == 1 && iv >= 50 && iv <= 200) {
                g_contraste = iv;
            } else if (sscanf(line, "saturacion=%d", &iv) == 1 && iv >= 0 && iv <= 200) {
                g_saturacion = iv;
            } else if (sscanf(line, "gamma=%d", &iv) == 1 && iv >= 50 && iv <= 200) {
                g_gamma = iv;
            }
        }
    }
    fclose(f);
}

#define MANDOS 4 /* v0.20.60: los que caben en un Xbox */
#define MANDOS_TODOS (15ull | 1ull << HidNpadIdType_Handheld)
static u64 mandos_lee(bool al_juego);

/* El intérprete por budget ns. Si XboxNX falla (un acceso inválido en este
 * hilo o en un ayudante), el juego se detiene con el informe en pantalla en
 * vez de cerrarse la app. */
static u64 run_guarded(u64 budget)
{
    static jmp_buf jb;
    static int depth;
    static u64 t0, leido;
    static bool atajo;
    depth = prof_depth();
    t0 = armGetSystemTick();
    g_crash.valid = false;
    if (setjmp(jb) == 0) {
        crash_guard_push(&jb, false);
        u64 spent;
        leido = 0;
        do {
            runner_slice(&g_run, 100000);
            spent = armTicksToNs(armGetSystemTick() - t0);
            /* v0.20.60: los controles, cada 4 ms y no una vez por vuelta (60 ms): un
             * toque corto entre dos vueltas el juego no lo veía */
            if (g_ui.run_screen && !g_ui.menu && spent - leido >= 4000000u) {
                bool antes = atajo;
                leido = spent;
                atajo = mandos_lee(true) != 0;
                if (atajo && !antes) {
                    break; /* un atajo de XboxNX: que lo vea ya */
                }
            }
        } while (g_run.state == RUN_ACTIVE && spent < budget && !g_crash.valid);
    } else {
        prof_reset(depth);
    }
    crash_guard_pop();
    if (g_crash.valid) {
        g_run.state = RUN_CPU_STOP;
        crash_summary(g_run.end, sizeof(g_run.end));
        snprintf(g_ui.toast, sizeof(g_ui.toast), "%s", g_run.end);
        g_crash.valid = false;
    }
    return armTicksToNs(armGetSystemTick() - t0);
}

/* v0.20.39: los que calculan cada cuadro con el tiempo que pasó y piden más de
 * los que la CPU da. Uno de paso fijo iría en cámara lenta: por eso es una lista. */
static bool limite_auto(void) { return g_game.xbe.title_id == 0x4D570021u; /* Unreal Championship 2 */ }
/* v0.20.53: y los que solo a ratos (resauto.h) */
static bool limite_a_ratos(void) { return g_game.xbe.title_id == 0x54540003u; /* Max Payne */ }
static LimAuto g_limauto;
static void limite_aplicar(void)
{
    unsigned v = limite_de(g_game.xbe.title_id);
    hw_set_flip_min(v == 2 || (!v && (limite_auto() || (limite_a_ratos() && g_limauto.en30))) ? 2 : 1);
}

static void start_run(void)
{
    memset(&g_limauto, 0, sizeof(g_limauto));
    limite_aplicar();
    hd_aplicar(); /* v0.20.74 */
    hd_juego(g_game.xbe.title_id, NULL);
    g_gpu_sin_aire = !g_aire && g_game.xbe.title_id >> 16 == 0x5454u; /* v0.20.75: GTA: San Andreas (y sus otras ediciones) */
    hw_gamma_hook = gfx_set_rampa; /* v0.20.47 */
    memset(&g_resauto, 0, sizeof(g_resauto)); /* v0.20.51: cada juego, desde la del Xbox */
    memset(&g_detauto, 0, sizeof(g_detauto));
    g_ui.res_paso = g_res ? g_res - 1 : 0;
    hw_set_pace(true); /* v0.22.13: nunca más rápido que un Xbox */
    load_into_memory();
    if (!g_load.ok) {
        return; /* se queda en la pantalla de memoria con el error */
    }
    g_kernel.ns_per_instr = g_nspi;
    runner_boot(&g_run, &g_vm, &g_kernel, &g_load);
    parches_aplicar(&g_vm, g_load.base, g_load.span, kernel_data_va(&g_kernel, "KeTickCount")); /* v0.20.27 */
    g_run.verbose = g_game.other && strncasecmp(strrchr(g_kernel.boot_path, '\\') ? strrchr(g_kernel.boot_path, '\\') + 1 : "", "default.xbe", 11);
    diag_start("sdmc:/switch/XboxNX/diagnostico.txt", APP_VER, &g_game, &g_load); /* v0.20.12: salvo Halo 2 */
    sampler_set_status(estado_linea);
    sampler_start(&g_run.cpu.jit_cur, &g_vm, APP_VER); /* etapa 5: perfil.txt y caja_negra.txt */
    crash_set_eip(&g_run.cpu.eip);
    g_ui.run = &g_run;
    g_ui.run_scroll = -1;
    g_ui.screen = UI_RUN;
}

/* ---- v0.20.4: XLaunchNewImage ----
 * El juego puede pasar a otro ejecutable: deja una página (la ruta y sus
 * datos) y reinicia el Xbox. Así Halo 2 abre su update.xbe para bajar la
 * actualización de Xbox Live, y luego la versión 1.5 ya instalada en el disco
 * duro, con el juego todavía en D:. */
static uint8_t g_next_page[VM_PAGE];
static char g_next_path[200];
static bool g_next, g_next_on;
static int g_next_fonts;

/* v0.20.8: el informe de cada programa va en su archivo (parada_update.xbe.txt):
 * al volver al juego, el del actualizador ya no se pierde. */
static void parada(void)
{
    const char *n = "";
    char p[300], b[200];
    if (g_game.other) {
        snprintf(b, sizeof(b), "%s", g_kernel.boot_path);
        char *s = strrchr(b, '\\');
        n = s ? s + 1 : b;
    }
    snprintf(p, sizeof(p), "sdmc:/switch/XboxNX/parada%s%.60s.txt", *n ? "_" : "", n);
    dump_text(&g_run, p);
}

/* Una copia del actualizador (un archivo del disco, sin datos del jugador)
 * para estudiar por qué falla. */
static void copia_programa(const char *file)
{
    char p[300];
    snprintf(p, sizeof(p), "sdmc:/switch/XboxNX/programa_%.60s", file);
    uint32_t n = g_game.xbe_file.size;
    struct stat st;
    uint8_t *b = n && n <= (8u << 20) && stat(p, &st) != 0 ? malloc(n) : NULL;
    if (b && xdisc_read(game_xbe_src(&g_game), &g_game.xbe_file, 0, b, n)) {
        FILE *f = fopen(p, "wb");
        if (f) {
            fwrite(b, 1, n, f);
            fclose(f);
        }
    }
    free(b);
}

static void relaunch(void)
{
    static u64 first;
    static int n;
    u64 now = armTicksToNs(armGetSystemTick());
    if (!n || now - first > 60000000000ull) {
        first = now;
        n = 0;
    }
    g_run.relaunch = false;
    if (g_game.other) {
        parada(); /* en qué quedó el que se va */
    }
    FILE *f = fopen("sdmc:/switch/XboxNX/reinicios.txt", "a");
    if (f) {
        fprintf(f, "v%s: %08X pide abrir \"%s\" (tipo %u)%s\n", APP_VER, (unsigned)g_run.launch_title, g_run.launch_path,
                (unsigned)g_run.launch_type, n >= 8 ? ": demasiados seguidos, se deja" : "");
        fclose(f);
    }
    if (++n > 8) {
        return;
    }
    memcpy(g_next_page, g_run.launch_page, sizeof(g_next_page));
    snprintf(g_next_path, sizeof(g_next_path), "%s", g_run.launch_path);
    g_next = true;
    net_log_keep();
    bool screen = g_ui.run_screen;
    start_run();
    if (g_load.ok) {
        g_ui.run_screen = screen;
        snprintf(g_ui.toast, sizeof(g_ui.toast), TR("El juego abrió %.80s"), strrchr(g_next_path, '\\') ? strrchr(g_next_path, '\\') + 1 : g_next_path);
    }
}

/* Con el kernel nuevo listo: el ejecutable, D: y la página. true si no está. */
static bool relaunch_apply(void)
{
    g_next_on = g_next;
    if (!g_next) {
        return false;
    }
    g_next = false;
    char dir[200], file[400];
    bool disc;
    bool ok = kio_launch_path(&g_kernel, g_next_path, dir, sizeof(dir), &disc, file, sizeof(file)) &&
              game_use_xbe(&g_game, disc ? file : NULL, disc ? NULL : file);
    snprintf(g_kernel.boot_path, sizeof(g_kernel.boot_path), "%s", g_next_path);
    char *semi = strchr(g_kernel.boot_path, ';');
    if (semi) {
        *semi = '\\';
    }
    if (ok) {
        kio_set_d(dir);
        if (disc && strcasecmp(file, "default.xbe")) {
            copia_programa(file);
        }
        g_next_fonts = kio_dash_fonts(&g_kernel);
        g_kernel.boot_page = g_next_page;
    }
    return !ok;
}

/* Etapa 2a: memoria del Xbox limpia, kernel y el juego cargado. */
#define HDD_ROOT "sdmc:/switch/XboxNX/hdd"
static void load_into_memory(void)
{
    act_parar(); /* v0.20.16: con el juego, sin descargas */
    g_ui.screen = UI_LOADING;
    g_ui.load_total = 0;
    g_ui.load_name = "Cargando en la memoria del Xbox...";
    present();
    net_detach(); /* v0.23.0 */
    hw_pfifo_detach(); /* v0.18.79: el hilo del push buffer suelta el juego anterior (antes de soltar su RAM) */
    gpu_ram_suelta(0, VM_RAM_SIZE); /* v0.20.58: lo que falte copiar, ya no */
    apu_calla(); /* v0.20.67: y el del sonido */
    vm_free(&g_vm);
    memset(&g_load, 0, sizeof(g_load));
    u64 t0 = armGetSystemTick();
    gpu_reset(); /* lo de la ejecución anterior ya no vale */
    if (!vm_init(&g_vm)) {
        snprintf(g_load.error, sizeof(g_load.error), TR("No hay RAM para los 64 MB del Xbox"));
    } else if ((gpu_set_ram(g_vm.ram, VM_RAM_SIZE), crash_set_flat(g_vm.flat), !kernel_init(&g_kernel, &g_vm))) {
        snprintf(g_load.error, sizeof(g_load.error), TR("No se pudo preparar el área del kernel"));
    } else {
        /* D: es la ISO; el disco duro del Xbox, carpetas en la SD */
        /* v0.23.0: con Insignia, otro disco duro: la cuenta y lo que baja Xbox Live.
         * v0.20.53: pero las partidas son las de siempre, en hdd, y valen de los dos modos */
        bool live = net_mode() == NET_LIVE && kernel_live_ready(HDD_ROOT);
        g_ram_live = net_mode() == NET_LIVE; /* y más abajo, si el juego la usa */
        kio_set_media(&g_kernel, &g_game.disc, live ? HDD_ROOT "_live" : HDD_ROOT);
        kio_set_partidas(&g_kernel, HDD_ROOT);
        game_use_xbe(&g_game, NULL, NULL);
        if (relaunch_apply()) {
            snprintf(g_load.error, sizeof(g_load.error), TR("El juego pidió abrir %.90s, y no está"), g_kernel.boot_path);
        } else
        if (loader_load(&g_vm, &g_kernel, &g_game, &g_load)) {
            if (g_next_on) {
                bool f = loader_allow_font(&g_vm, &g_load);
                FILE *o = fopen("sdmc:/switch/XboxNX/reinicios.txt", "a");
                if (o) {
                    fprintf(o, "  versión %X · letras del disco: %d · comprobación de letras: %s\n", (unsigned)g_game.xbe.version,
                            g_next_fonts, f ? "acepta la de XboxNX" : "no tiene");
                    fclose(o);
                }
            }
            net_set_log("sdmc:/switch/XboxNX/red.txt");
            net_attach(&g_kernel);
            kernel_firma_prepara(&g_kernel);
            kernel_tapa_anota(&g_kernel);
            env_tapa(kernel_tapa);
            /* v0.20.52: un juego sin la biblioteca de Xbox Live no lee la cuenta: su captura
             * se puede mandar aunque Insignia esté encendido (sin lo de la consola) */
            g_ram_live = g_ram_live && (xbe_usa_live(&g_game.xbe) || g_game.other);
        }
    }
    g_load.ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
    g_ui.load = &g_load;
    g_ui.load_scroll = 0;
    g_ui.load_name = NULL;
    g_ui.screen = UI_MEMORY;
}

/* Caja negra (sampler.c, cada segundo, desde otro hilo): una línea con el
 * estado. Solo lee contadores: no toca nada del emulador. */
static void estado_linea(char *o, unsigned n)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    const HwStats *hs = hw_stats();
    const GpuStats *gs = gpu_stats();
    CpuJitStats js;
    cpu_jit_stats(&js);
    unsigned hu, ht;
    crash_heap(&hu, &ht);
    int z = g_zone;
    snprintf(o, n,
             "%02d:%02d:%02d · %s/%s · eip %08X · cuadros %u · dibujos %u (GPU %u, esperaron %u) · shaders %u (listos antes %u, malos %u) · "
             "subidas %u · montón %u de %u MB · JIT %.0f MB, vaciado %u",
             tm.tm_hour, tm.tm_min, tm.tm_sec, prof_current() ? prof_current() : "-",
             z > 0 && z < Z_N ? zone_name(z) : "-", (unsigned)g_run.cpu.eip, hs->frames, gs->draws, gs->vs_draws,
             gs->vs_deferred, gs->vs_progs, gs->vs_pre, gs->vs_bad, gs->uploads, hu, ht, js.used / 1048576.0,
             js.flushes);
}

/* Al abrir: si la vez anterior la app se cerró sin aviso (la caja negra no
 * termina en "salida normal"), se guarda aparte y, si Atmosphère dejó un
 * informe del cierre en /atmosphere/crash_reports, se copia junto. */
#define DIR_APP "sdmc:/switch/XboxNX/"
static void cierre_anterior(void)
{
    char last_atm[96] = "", seen[96] = "";
    DIR *d = opendir("sdmc:/atmosphere/crash_reports");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            size_t l = strlen(e->d_name);
            if (l > 4 && l < sizeof(last_atm) && !strcmp(e->d_name + l - 4, ".log") && strcmp(e->d_name, last_atm) > 0) {
                strcpy(last_atm, e->d_name);
            }
        }
        closedir(d);
    }
    FILE *f = fopen(DIR_APP "atmosphere_visto.txt", "r");
    if (f) {
        if (fgets(seen, sizeof(seen), f)) {
            seen[strcspn(seen, "\r\n")] = 0;
        }
        fclose(f);
    }
    f = fopen(DIR_APP "atmosphere_visto.txt", "w");
    if (f) {
        fprintf(f, "%s\n", last_atm);
        fclose(f);
    }
    /* la última línea con texto de la caja negra */
    f = fopen(DIR_APP "caja_negra.txt", "r");
    if (!f) {
        return;
    }
    char line[260], last[260] = "";
    while (fgets(line, sizeof(line), f)) {
        size_t l = strcspn(line, "\r\n");
        line[l] = 0;
        while (l && line[l - 1] == ' ') {
            line[--l] = 0;
        }
        if (l) {
            strcpy(last, line);
        }
    }
    fclose(f);
    if (!strcmp(last, "fin: salida normal") || !strncmp(last, "XboxNX v", 8)) {
        return; /* salió bien, o no llegó a anotar nada */
    }
    remove(DIR_APP "caja_negra_anterior.txt");
    rename(DIR_APP "caja_negra.txt", DIR_APP "caja_negra_anterior.txt");
    bool atm = last_atm[0] && strcmp(last_atm, seen) != 0;
    if (atm) {
        char src[160];
        snprintf(src, sizeof(src), "sdmc:/atmosphere/crash_reports/%s", last_atm);
        FILE *in = fopen(src, "rb"), *out = in ? fopen(DIR_APP "cierre_atmosphere.txt", "wb") : NULL;
        if (in && out) {
            static char buf[16384];
            size_t k;
            while ((k = fread(buf, 1, sizeof(buf), in)) > 0) {
                fwrite(buf, 1, k, out);
            }
        }
        if (out) {
            fclose(out);
        }
        if (in) {
            fclose(in);
        }
    }
    if (!g_ui.last_crash[0]) {
        snprintf(g_ui.last_crash, sizeof(g_ui.last_crash), TR("La vez anterior se cerró sin aviso%s · último: %.150s"),
                 atm ? TR(" (informe de Atmosphère en cierre_atmosphere.txt)") : "", last);
    }
}

/* v0.22.1: framebufferBegin cierra la app (diagAbort 0x2B59) si la ventana no
 * da un búfer; pasó al volver de la pantalla directa de Vulkan. Esto es lo
 * mismo, pero si falla abre la ventana otra vez y anota el error. NULL: este
 * cuadro no se ve. */
static u8 *win_begin(u32 *stride)
{
    static unsigned fallos, notas;
    if (!g_fb_open) {
        return NULL;
    }
    NWindow *w = nwindowGetDefault();
    for (int i = 0; i < 2; i++) {
        s32 slot = -1;
        u64 conf = w->slots_configured;
        s32 cur = w->cur_slot;
        Result rc = nwindowDequeueBuffer(w, &slot, NULL);
        if (R_SUCCEEDED(rc)) {
            *stride = g_fb.stride;
            fallos = 0;
            return g_fb.buf_linear ? (u8 *)g_fb.buf_linear : (u8 *)g_fb.buf + (size_t)slot * g_fb.fb_size;
        }
        if (notas++ < 20) {
            FILE *f = fopen("sdmc:/switch/XboxNX/pantalla.txt", "a");
            if (f) {
                fprintf(f, "v%s: la ventana no dio un búfer: %08X (preparados %llX, en uso %d, directo %d)\n", APP_VER,
                        (unsigned)rc, (unsigned long long)conf, (int)cur, g_direct ? 1 : 0);
                fclose(f);
            }
        }
        if (++fallos > 8) {
            return NULL; /* no insistir en cada cuadro */
        }
        fb_close();
        fb_open();
        if (!g_fb_open) {
            return NULL;
        }
    }
    return NULL;
}

/* Dibujar la pantalla y mandarla a la Switch. */
static void present_body(void)
{
    u64 t0 = armGetSystemTick();
    {
        /* etapa 5: se dibuja directo en el búfer de libnx (antes en una copia
         * aparte y luego 3,7 MB más de memcpy por dibujo, por la caché L2 que
         * el núcleo 2 comparte con el juego) */
        u32 stride = 0;
        u8 *dst = win_begin(&stride);
        if (dst) {
            gfx_target((uint32_t *)(void *)dst, UI_W, UI_H, (int)(stride / 4));
        } else {
            gfx_target(g_shadow, UI_W, UI_H, UI_W);
        }
        ui_draw(&g_ui);
        if (dst) {
            framebufferEnd(&g_fb);
        }
    }
    g_ui.ui_ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
    if (g_gpu_log && ++g_gpu_frames == 1) { /* ya se mostró el menú: todo bien */
        gpu_log_line("listo");
        gpu_log_close();
    }
}

/* Etapa 5: mientras se juega, la pantalla se dibuja en otro hilo (núcleo 1)
 * y el juego no la espera: si el dibujo anterior no terminó, este se salta.
 * El hilo solo lee el estado del emulador (contadores, la RAM del cuadro);
 * lo que recorre estructuras que el CPU cambia (el perfil de bloques) lo
 * hace este hilo antes de pedir el dibujo. */
static Thread g_ui_thr;
static Mutex g_ui_m;
static CondVar g_ui_cv;
static volatile bool g_ui_busy, g_ui_quit;
static bool g_ui_thr_ok;

static void ui_thread(void *arg)
{
    (void)arg;
    mutexLock(&g_ui_m);
    for (;;) {
        while (!g_ui_busy && !g_ui_quit) {
            condvarWait(&g_ui_cv, &g_ui_m);
        }
        if (g_ui_quit) {
            break;
        }
        mutexUnlock(&g_ui_m);
        present_body();
        mutexLock(&g_ui_m);
        g_ui_busy = false;
        condvarWakeAll(&g_ui_cv);
    }
    mutexUnlock(&g_ui_m);
}

static void ui_thread_start(void)
{
    mutexInit(&g_ui_m);
    condvarInit(&g_ui_cv);
    /* núcleo 2 y prioridad baja: en el 1 está el hilo del audio (APU), que
     * tiene el candado de sus registros mientras hace un cuadro; si la
     * pantalla lo desplazaba, el juego esperaba ese candado */
    g_ui_thr_ok = R_SUCCEEDED(threadCreate(&g_ui_thr, ui_thread, NULL, NULL, 0x40000, 0x30, 2)) &&
                  R_SUCCEEDED(threadStart(&g_ui_thr));
}

static void ui_wait_idle(void)
{
    if (!g_ui_thr_ok) {
        return;
    }
    mutexLock(&g_ui_m);
    while (g_ui_busy) {
        condvarWait(&g_ui_cv, &g_ui_m);
    }
    mutexUnlock(&g_ui_m);
}

static void ui_thread_stop(void)
{
    if (!g_ui_thr_ok) {
        return;
    }
    ui_wait_idle();
    mutexLock(&g_ui_m);
    g_ui_quit = true;
    condvarWakeAll(&g_ui_cv);
    mutexUnlock(&g_ui_m);
    threadWaitForExit(&g_ui_thr);
    threadClose(&g_ui_thr);
    g_ui_thr_ok = false;
}

/* ---- v0.20.0: el juego directo en la ventana (Vulkan etapa 2) ----
 * La ventana es de uno a la vez: el framebuffer de la app o el swapchain. */
static void fb_open(void)
{
    if (g_fb_open) {
        return;
    }
    Result rc = framebufferCreate(&g_fb, nwindowGetDefault(), UI_W, UI_H, PIXEL_FORMAT_RGBA_8888, 2);
    if (R_SUCCEEDED(rc)) {
        framebufferMakeLinear(&g_fb);
        g_fb_open = true;
    } else {
        fprintf(stderr, "[pantalla] framebufferCreate: %08X\n", (unsigned)rc);
    }
}

static void fb_close(void)
{
    if (g_fb_open) {
        framebufferClose(&g_fb);
        g_fb_open = false;
    }
}

static bool direct_want(void)
{
    static unsigned fl0;
    static u64 t0;
    if (!(g_ui.screen == UI_RUN && g_ui.run_screen && !g_ui.menu && !g_ui.run_diag && !g_ui.usb_falta && g_run.state == RUN_ACTIVE &&
          gpu_enabled() && gpu_direct_ready() && !gpu_direct_failed())) {
        t0 = 0;
        return false;
    }
    if (g_direct) {
        return true;
    }
    /* solo si el juego está terminando cuadros con la GPU */
    unsigned fl = hw_stats()->flips;
    if (!t0 || fl < fl0) {
        t0 = armGetSystemTick(), fl0 = fl;
        return false;
    }
    return fl >= fl0 + 2;
}

static void direct_off(void)
{
    if (!g_direct) {
        return;
    }
    hw_pfifo_hold(true);
    gpu_direct(false);
    hw_pfifo_hold(false);
    g_direct = false;
    if (!gpu_direct_live()) { /* si la GPU no la soltó, no se puede abrir */
        fb_open();
    }
}

/* v0.20.51: el paso de resolución (resauto.h): el que se pidió, o el que decide
 * res_auto con lo que tarda la gráfica. Hasta la 0.20.50 solo se podía pedir una
 * escala fija del Xbox (1x de serie). */
/* v0.20.78: con la velocidad automática, hasta la de la pantalla: por encima de eso, los
 * bordes salen más suaves, pero la gráfica trabaja el doble para lo que apenas se nota (en
 * la mano, 1080 líneas para una pantalla de 720). Se puede pedir en Menú → Pantalla. */
static int max_auto(bool base)
{
    const int max = base ? RES_BASE : RES_MANO;
    return g_reloj_auto ? RES_PANTALLA(max) : max;
}

static void medida_tick(bool base)
{
    if (limite_a_ratos() && !limite_de(g_game.xbe.title_id) && lim_auto(&g_limauto, prof_now_ns() / 1000000u, g_kernel.now_ns, hw_paced_ns(), hw_stats()->flips) != (hw_flip_min() == 2)) {
        limite_aplicar(); /* v0.20.53 */
    }
    uint64_t ns;
    uint32_t n;
    gpu_trabajo(&ns, &n);
    /* v0.20.56: automática, primero baja la resolución */
    g_ui.detalle = det_auto(&g_detauto, prof_now_ns() / 1000000u, ns, n, hw_stats()->flips, !g_res && g_ui.res_paso) && g_detalle;
    gpu_detalle(g_ui.detalle);
    gpu_filtro(g_detauto.apagado ? 0 : g_filtro); /* v0.20.74: si la gráfica no alcanza, tampoco */
    if (g_res) {
        g_ui.res_paso = g_res - 1;
        return;
    }
    g_ui.res_paso = (unsigned)res_auto(&g_resauto, prof_now_ns() / 1000000u, ns, n, hw_stats()->flips, g_ui.wide, max_auto(base));
}

/* v0.20.69: con el juego a 30 porque a 60 no llega (lim_auto), al máximo: lo que le
 * sobre dice cuándo puede volver a 60. */
static void reloj_tick(void)
{
    const unsigned *mhz;
    const bool jugando = g_ui.screen == UI_RUN && g_run.state == RUN_ACTIVE;
    { /* v0.20.78: la gráfica */
        uint64_t ns;
        uint32_t c;
        gpu_trabajo(&ns, &c);
        const int ng = clocks_escalones_gpu(&mhz);
        if (!g_reloj_auto || clocks_otro_gpu() || !jugando) {
            g_relojgpu.listo = false;
            clocks_gpu(ng - 1);
        } else {
            const bool tope = g_res || (int)g_ui.res_paso >= max_auto(appletGetOperationMode() == AppletOperationMode_Console);
            clocks_gpu(reloj_gpu(&g_relojgpu, prof_now_ns() / 1000000u, ns, c, hw_stats()->flips, tope, mhz, ng));
        }
    }
    const int n = clocks_escalones(&mhz);
    if (!g_reloj_auto || clocks_otro() || g_limauto.en30 || !jugando) {
        g_relojauto.listo = false;
        /* v0.20.81: viendo la lista no hace falta tanto (al elegir un juego, al máximo) */
        int q = n - 1;
        while (g_reloj_auto && !clocks_otro() && g_ui.screen == UI_LIBRARY && q > 0 && mhz[q - 1] >= 1224) {
            q--;
        }
        clocks_cpu(q);
        return;
    }
    clocks_cpu(reloj_auto(&g_relojauto, prof_now_ns() / 1000000u, g_kernel.now_ns, hw_paced_ns() + g_kernel.pregunta_ns, mhz, n)); /* v0.20.77: y lo que pregunta */
}

static void direct_display(void)
{
    bool dock = appletGetOperationMode() == AppletOperationMode_Console;
    medida_tick(dock);
    gpu_display(g_ui.res_paso, g_ui.wide, dock ? 1920 : 1280, dock ? 1080 : 720);
}

static u64 g_cap_t; /* cuándo se pidió la captura */

/* El contador de FPS del modo directo: una imagen chica, una vez por segundo. */
static void direct_overlay(double fps, double spd)
{
    static uint32_t px[GPU_OV_W * GPU_OV_H];
    static u64 last;
    static bool shown;
    u64 now = armGetSystemTick();
    if (!g_fps_on) {
        if (shown) {
            gpu_overlay(NULL);
            shown = false;
        }
        return;
    }
    if (shown && armTicksToNs(now - last) < 1000000000ull) {
        return;
    }
    last = now;
    shown = true;
    char t[64];
    int cs = hw_capture_state();
    if (g_cap_t && armTicksToNs(now - g_cap_t) < 20000000000ull && cs) { /* v0.22.1 */
        snprintf(t, sizeof(t), "%s", cs == 3 ? TR("Cuadro guardado") : cs < 0 ? TR("No se pudo capturar") : TR("Capturando el cuadro..."));
    } else
    snprintf(t, sizeof(t), TR("%.1f FPS · juego al %.0f%% · %up"), fps, spd * 100.0, res_lineas((int)g_ui.res_paso));
    gfx_target(px, GPU_OV_W, GPU_OV_H, GPU_OV_W);
    gfx_clear(HEX(0x000000));
    int w = gfx_text_width(20, t) + 24;
    gfx_text(22, 14, 20, HEX(0xFFFFFF), t);
    for (int y = 0; y < GPU_OV_H; y++) {
        for (int x = 0; x < GPU_OV_W; x++) {
            uint32_t *p = &px[y * GPU_OV_W + x];
            bool in = x >= 10 && x < 10 + w && y >= 8 && y < 42;
            unsigned v = *p & 0xFF;
            *p = !in ? 0 : (*p & 0x00FFFFFFu) | (v > 150 ? v : 150u) << 24;
        }
    }
    gfx_target(g_shadow, UI_W, UI_H, UI_W);
    gpu_overlay(px);
}

/* true: el juego está directo en la ventana y no hay nada que dibujar */
static bool direct_update(void)
{
    bool want = direct_want();
    if (g_direct && !want) {
        direct_off();
    } else if (!g_direct && want) {
        ui_wait_idle();
        direct_display();
        fb_close();
        hw_pfifo_hold(true);
        gpu_direct(true);
        hw_pfifo_hold(false);
        g_direct = true;
    }
    if (!g_direct) {
        return false;
    }
    static u64 last;
    u64 now = armGetSystemTick();
    if (armTicksToNs(now - last) >= 200000000ull) {
        last = now;
        double fps, spd;
        prof_take(g_ui.prof);
        direct_display(); /* por si se puso o se sacó de la base */
        ui_direct_tick(&g_ui, &fps, &spd);
        direct_overlay(fps, spd);
    }
    return true;
}

static void present(void)
{
    if (direct_update()) {
        return;
    }
    static unsigned last_flips;
    static u64 last_t;
    bool async = g_ui_thr_ok && g_ui.screen == UI_RUN && g_ui.run_screen && !g_ui.menu;
    if (async && g_ui_busy) {
        return; /* todavía dibuja el anterior: el juego sigue */
    }
    if (async) {
        /* sin cuadro nuevo del juego, la pantalla se redibuja solo cada 250 ms
         * (dibujarla pasa ~9 MB por la caché L2 que comparte con el juego) */
        u64 now = armGetSystemTick();
        unsigned fl = hw_stats()->flips;
        if (fl == last_flips && armTicksToNs(now - last_t) < 250000000ull) {
            return;
        }
        last_flips = fl;
        last_t = now;
    }
    ui_wait_idle();
    if (g_ui.screen == UI_RUN) {
        prof_take(g_ui.prof);
        gpu_readback_poll(); /* el último cuadro que la GPU ya terminó, a la RAM (para verlo) */
    }
    g_ui.ui_async = async;
    if (async) {
        mutexLock(&g_ui_m);
        g_ui_busy = true;
        condvarWakeAll(&g_ui_cv);
        mutexUnlock(&g_ui_m);
        return;
    }
    prof_push(PROF_UI);
    present_body();
    prof_pop();
}

static bool has_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".iso") || !strcasecmp(dot, ".xiso"));
}

static int cmp_cards(const void *a, const void *b)
{
    const UiCard *x = a, *y = b;
    const char *nx = x->title[0] ? x->title : x->file, *ny = y->title[0] ? y->title : y->file;
    return strcasecmp(nx, ny);
}

/* ---- v0.20.79: juegos en una memoria USB (memusb.h) ---- */

static bool g_usb_escanea; /* mirando la lista: si la quitan, no se espera */
static volatile bool g_usb_dejar; /* B: dejar el juego en vez de esperar */
static bool g_salir;       /* la consola pidió cerrar mientras se esperaba */
static void *g_usb_hilo;   /* el principal, el que dibuja y mira los controles */

/* Una vuelta de la espera, en el hilo principal: el aviso y B */
static bool usb_vuelta(void)
{
    static PadState p;
    static bool lista;
    static u64 antes, desde;
    if (!lista) {
        padInitializeAny(&p);
        lista = true;
    }
    if (!appletMainLoop()) {
        g_salir = g_usb_dejar = true;
    }
    padUpdate(&p);
    const u64 ya = armGetSystemTick();
    const bool b = (padGetButtons(&p) & HidNpadButton_B) != 0;
    if (!b || armTicksToNs(ya - antes) > 1000000000ull) { /* la B de antes de la espera no cuenta */
        desde = ya;
    }
    antes = ya;
    const u64 ms = armTicksToNs(ya - desde) / 1000000u;
    g_ui.usb_sale = ms >= 1500 ? 100 : (unsigned)(ms / 15);
    if (ms >= 1500) {
        g_usb_dejar = true;
    }
    present();
    svcSleepThread(50000000ull);
    return !g_usb_dejar;
}

/* Las de disc.h: las llama el hilo que estaba leyendo */
static bool usb_espera(void)
{
    if (g_usb_escanea || g_usb_dejar) {
        return false;
    }
    g_ui.usb_falta = true;
    if (armGetTls() != g_usb_hilo) { /* el aviso lo pone el principal, en su vuelta */
        svcSleepThread(50000000ull);
        return !g_usb_dejar;
    }
    return usb_vuelta();
}

static void usb_ya(void)
{
    g_ui.usb_falta = false;
    g_ui.usb_sale = 0;
}

static bool opt_file(const char *name);

static void usb_atiende(void)
{
    if (g_ui.usb_falta && armGetTls() == g_usb_hilo) {
        usb_vuelta();
    }
}

static void usb_abre(void)
{
    static const XDiscUsb u = {memusb_sello, memusb_busca, usb_espera, usb_ya, usb_atiende};
    g_usb_hilo = armGetTls();
    if (!opt_file("sin_usb.txt")) {
        xdisc_usb(&u);
        memusb_abre();
    }
}

static void card_ruta(const UiCard *c, char *out, size_t n)
{
    snprintf(out, n, "%s/%s", c->dir[0] ? c->dir : GAMES_DIR, c->file);
}

/* La misma ISO, aunque la memoria tenga ahora otro nombre (ums0:, ums1:) */
static bool es_la_misma(const UiCard *c, const MemusbIso *m)
{
    const char *a = strchr(c->dir, ':'), *b = strchr(m->dir, ':');
    return a && b && !strcmp(a, b) && !strcmp(c->file, m->file) && c->size == m->size;
}

/* Pone en la biblioteca lo que hay ahora en las memorias, y quita lo que ya no está.
 * Las que ya se habían leído no se leen otra vez (al despertar la consola, todas). */
static void usb_juntar(void)
{
    static MemusbIso l[MAX_GAMES];
    static bool nueva[MAX_GAMES];
    const int n = memusb_isos(l, MAX_GAMES);
    int faltan = 0, quedan = 0;
    for (int i = 0; i < n; i++) {
        nueva[i] = true;
    }
    for (int j = 0; j < g_ncards; j++) {
        bool sigue = !g_cards[j].dir[0];
        for (int i = 0; i < n && !sigue; i++) {
            if (nueva[i] && es_la_misma(&g_cards[j], &l[i])) {
                snprintf(g_cards[j].dir, sizeof(g_cards[j].dir), "%s", l[i].dir);
                nueva[i] = false;
                sigue = true;
            }
        }
        if (!sigue) {
            ui_card_free(&g_cards[j]);
        } else {
            if (quedan != j) {
                g_cards[quedan] = g_cards[j];
            }
            quedan++;
        }
    }
    g_ncards = quedan;
    for (int i = 0; i < n; i++) {
        faltan += nueva[i];
    }
    const UiScreen antes = g_ui.screen;
    g_ui.load_total = faltan;
    g_ui.load_done = 0;
    g_usb_escanea = true;
    for (int i = 0; i < n && g_ncards < MAX_GAMES; i++) {
        if (!nueva[i]) {
            continue;
        }
        g_ui.screen = UI_LOADING;
        g_ui.load_name = l[i].file;
        present();
        g_ui.load_done++;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", l[i].dir, l[i].file);
        bool ok = game_open(&g_scan, path);
        if (g_scan.disc_ok) { /* en una USB puede haber ISO de cualquier otra cosa */
            UiCard *c = &g_cards[g_ncards++];
            ui_card_from_game(c, &g_scan, l[i].file, l[i].size, ok);
            snprintf(c->dir, sizeof(c->dir), "%s", l[i].dir);
        }
        game_close(&g_scan);
    }
    g_usb_escanea = false;
    g_ui.load_name = NULL;
    g_ui.screen = antes;
}

static void keep_visible(void);

/* Se conectó o se quitó una memoria, con la biblioteca en pantalla */
static void usb_cambio(void)
{
    static char file[256], dir[224];
    const UiCard *c = g_ui.sel < g_ncards ? &g_cards[g_ui.sel] : NULL;
    const char *d = c ? strchr(c->dir, ':') : NULL;
    snprintf(file, sizeof(file), "%s", c ? c->file : "");
    snprintf(dir, sizeof(dir), "%s", d ? d : "");
    usb_juntar();
    qsort(g_cards, (size_t)g_ncards, sizeof(g_cards[0]), cmp_cards);
    g_ui.ncards = g_ncards;
    g_ui.sel = 0;
    for (int i = 0; i < g_ncards; i++) {
        d = strchr(g_cards[i].dir, ':');
        if (!strcmp(g_cards[i].file, file) && !strcmp(d ? d : "", dir)) {
            g_ui.sel = i;
        }
    }
    g_ui.first_row = 0;
    g_ui.rueda = (float)g_ui.sel;
    keep_visible();
}

static void scan_games(void)
{
    for (int i = 0; i < g_ncards; i++) {
        ui_card_free(&g_cards[i]);
    }
    g_ncards = 0;

    /* primero los nombres, para la barra de progreso */
    static char names[MAX_GAMES][256];
    int n = 0;
    mkdir(GAMES_DIR, 0777);
    DIR *dir = opendir(GAMES_DIR);
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) && n < MAX_GAMES) {
            if (has_ext(de->d_name) && !xdisc_is_tail_part(de->d_name)) { /* v0.18.87: los trozos .2... van con el .1 */
                snprintf(names[n++], sizeof(names[0]), "%s", de->d_name);
            }
        }
        closedir(dir);
    }

    g_ui.screen = UI_LOADING;
    g_ui.load_total = n;
    for (int i = 0; i < n; i++) {
        g_ui.load_done = i;
        g_ui.load_name = names[i];
        present();
        char path[512];
        snprintf(path, sizeof(path), GAMES_DIR "/%s", names[i]);
        struct stat st;
        unsigned long long size = stat(path, &st) == 0 ? (unsigned long long)st.st_size : 0;
        bool ok = game_open(&g_scan, path);
        ui_card_from_game(&g_cards[g_ncards++], &g_scan, names[i], size, ok);
        game_close(&g_scan);
    }
    usb_juntar();
    qsort(g_cards, (size_t)g_ncards, sizeof(g_cards[0]), cmp_cards);
    g_ui.load_name = NULL;
    g_ui.ncards = g_ncards;
    g_ui.sel = 0;
    g_ui.first_row = 0;
    g_ui.rueda = 0;
    g_ui.screen = UI_LIBRARY;
}

/* ---- v0.20.81: fondos y animaciones ---- */

#define DIR_FONDOS DIR_APP "fondos"
#define MAX_FONDOS 64
static char g_fondos[MAX_FONDOS][200]; /* las imágenes de fondos/, en orden */
static int g_nfondos;

static int cmp_fondos(const void *a, const void *b) { return strcasecmp(a, b); }

static void fondos_lista(void)
{
    g_nfondos = 0;
    DIR *d = opendir(DIR_FONDOS);
    struct dirent *e;
    while (d && g_nfondos < MAX_FONDOS && (e = readdir(d))) {
        if (fondo_nombre(e->d_name) && strlen(e->d_name) < sizeof(g_fondos[0])) {
            snprintf(g_fondos[g_nfondos++], sizeof(g_fondos[0]), "%s", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    qsort(g_fondos, (size_t)g_nfondos, sizeof(g_fondos[0]), cmp_fondos);
}

/* El que toca, ya cargado. Si la imagen no está o no se puede leer, el del tema. */
static void fondo_aplica(void)
{
    Fondo f = g_fondo < FONDOS_MIOS ? k_fondos[g_fondo] : FONDO_IMAGEN;
    if (f == FONDO_IMAGEN) {
        char p[300];
        snprintf(p, sizeof(p), DIR_FONDOS "/%s", g_fondo_img);
        if (!g_fondo_img[0] || !fondo_abre(p, DIR_APP "fondo_listo.bin")) {
            f = FONDO_N;
        }
    }
    g_ui.fondo = (uint8_t)(f != FONDO_N ? f : g_tema ? FONDO_NEON : FONDO_ONDAS);
}

/* El siguiente o el anterior: los de XboxNX y después los de la SD */
static void fondo_cambia(int d)
{
    fondos_lista();
    int i = (int)g_fondo;
    if (g_fondo >= FONDOS_MIOS) {
        i = FONDOS_MIOS;
        for (int k = 0; k < g_nfondos; k++) {
            i = !strcmp(g_fondos[k], g_fondo_img) ? FONDOS_MIOS + k : i;
        }
    }
    i = (i + d + FONDOS_MIOS + g_nfondos) % (FONDOS_MIOS + g_nfondos);
    g_fondo = i < FONDOS_MIOS ? (unsigned)i : FONDOS_MIOS;
    if (i >= FONDOS_MIOS) {
        snprintf(g_fondo_img, sizeof(g_fondo_img), "%s", g_fondos[i - FONDOS_MIOS]);
    }
    fondo_aplica();
}

static u64 g_toco;    /* la última vez que se tocó algo */
static u64 g_dibujo;  /* el último dibujo desde el bucle principal */
static bool g_ambiente;

/* ¿El fondo se mueve ahora? Al medio minuto de no tocar nada se queda quieto. */
static bool ambiente(void)
{
    return g_anima && g_ui.screen == UI_LIBRARY && !g_ui.menu && (g_ui.fondo != FONDO_LISO || g_tema) && g_ui.fondo != FONDO_N &&
           (g_ui.fondo != FONDO_IMAGEN || g_tema) && armTicksToNs(armGetSystemTick() - g_toco) < 30000000000ull;
}

/* Un dibujo desde el bucle principal: con el reloj puesto, lo que cambió se anima */
static void presenta(void)
{
    const u64 ya = armGetSystemTick();
    const unsigned pasa = (unsigned)(armTicksToNs(ya - g_dibujo) / 1000000u);
    if (ambiente()) {
        g_ui.amb += g_ambiente && pasa < 200 ? pasa : 16;
        g_ambiente = true;
    } else {
        g_ambiente = false;
    }
    g_dibujo = ya;
    g_ui.ms = g_anima ? (uint32_t)(armTicksToNs(ya) / 1000000u) | 1u : 0;
    present();
    g_ui.ms = 0;
}

/* ¿Toca dibujar otra vez aunque no haya cambiado nada? */
static bool anima_toca(void)
{
    if (g_ui.screen == UI_RUN && g_ui.run_screen) {
        return false;
    }
    const u64 pasa = armTicksToNs(armGetSystemTick() - g_dibujo);
    return g_anima && ((ui_mueve() && pasa > 12000000ull) || (ambiente() && pasa > 32000000ull));
}

/* La portada del juego elegido, al centro: un cuarto de segundo */
static void anima_lanza(void)
{
    if (!g_anima || g_ui.screen != UI_LIBRARY) {
        return;
    }
    const u64 t0 = armGetSystemTick();
    for (float t = 0.02f; t < 1; t = (float)(armTicksToNs(armGetSystemTick() - t0) / 1000u) / 280000.0f) {
        g_ui.lanza = t;
        presenta();
    }
    g_ui.lanza = 1;
    presenta();
    g_ui.lanza = 0;
}

/* v0.20.80: la rueda de juegos, hacia el elegido. false: ya llegó */
static bool rueda_gira(int sel)
{
    static u64 antes;
    const u64 ya = armGetSystemTick();
    float ms = (float)(armTicksToNs(ya - antes) / 1000) / 1000.0f;
    antes = ya;
    const float n = (float)g_ncards;
    const bool vuelta = g_ncards > UI_RUEDA; /* con muchos, por el lado más corto */
    float d = (float)sel - g_ui.rueda;
    d += !vuelta ? 0 : d > n / 2 ? -n : d < -n / 2 ? n : 0;
    if (d == 0) {
        return false;
    }
    ms = ms > 33 ? 16 : ms; /* estaba quieta */
    if (fabsf(d) < 0.004f) {
        g_ui.rueda = (float)sel;
        return true;
    }
    g_ui.rueda += d * (1.0f - expf(-ms / 75.0f));
    g_ui.rueda += !vuelta ? 0 : g_ui.rueda < -0.5f ? n : g_ui.rueda >= n - 0.5f ? -n : 0;
    return true;
}

static void keep_visible(void)
{
    int row = g_ui.sel / UI_COLS;
    if (row < g_ui.first_row) {
        g_ui.first_row = row;
    }
    if (row >= g_ui.first_row + UI_ROWS_VISIBLE) {
        g_ui.first_row = row - UI_ROWS_VISIBLE + 1;
    }
}

static void open_detail(void)
{
    char path[512];
    card_ruta(&g_cards[g_ui.sel], path, sizeof(path));
    g_usb_dejar = false;
    memset(&xdisc_usb_cuenta, 0, sizeof(xdisc_usb_cuenta));
    game_close(&g_game);
    game_open(&g_game, path);
    g_ui.game = &g_game;
    g_ui.page = 0;
    g_ui.scroll = 0;
    g_ui.screen = UI_DETAIL;
}

/* v0.20.29: el juego elegido, a jugar de una vez (antes: abrir, cargar en
 * memoria, ejecutar y X para ver la pantalla). Si algo falla, donde se explica. */
static void arrancar(void)
{
    start_run();
    if (g_load.ok && g_run.state == RUN_ACTIVE) {
        g_ui.run_screen = true;
    }
}

static void jugar(void)
{
    if (g_cards[g_ui.sel].ok) {
        const unsigned *m;
        clocks_cpu(clocks_escalones(&m) - 1); /* v0.20.81: en la biblioteca va más lento */
        anima_lanza();
    }
    open_detail();
    if (!g_cards[g_ui.sel].ok) {
        return; /* la ficha dice por qué no se puede */
    }
    g_ui.toast[0] = 0;
    /* v0.20.53: lo que quedó en el disco de Insignia, a donde van todas */
    g_run.state = g_run.state == RUN_ACTIVE ? RUN_CPU_STOP : g_run.state;
    kio_cierra();
    kernel_partidas_junta(HDD_ROOT, HDD_ROOT "_live", g_game.xbe.title_id, &g_ui.part);
    if (g_ui.part.movidas || g_ui.part.choques) {
        FILE *f = fopen(DIR_APP "partidas.txt", "a"); /* cuántas, nunca qué hay en ellas */
        if (f) {
            time_t t = time(NULL);
            struct tm tm;
            localtime_r(&t, &tm);
            fprintf(f, "%04d-%02d-%02d %02d:%02d · %08X · del disco de Insignia al de siempre: %d · en los dos y distintas: %d\n", tm.tm_year + 1900,
                    tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, (unsigned)g_game.xbe.title_id, g_ui.part.movidas, g_ui.part.choques);
            fclose(f);
        }
    }
    if (g_ui.part.preguntar) {
        const Partidas *p = &g_ui.part;
        g_ui.part_sel = p->de_ahora == p->de_otra ? p->con : (p->de_ahora > p->de_otra) == p->con;
        g_ui.screen = UI_PARTIDAS;
        return;
    }
    arrancar();
}

static int detail_items(void)
{
    switch (g_ui.page) {
    case 1: return (int)g_game.xbe.nsections;
    case 2: return (int)g_game.xbe.nlibs;
    case 3: return (int)g_game.nroot;
    default: return 0;
    }
}

/* Los controles de la Switch como el control del Xbox, por posición: B
 * (abajo) es la A del Xbox, A la B, Y la X, X la Y; L y R el blanco y el
 * negro; ZL y ZR los gatillos; + Start y - Back. */
static void pad_to_xbox(PadState *pad, u64 h, NcPadState *ps)
{
    memset(ps, 0, sizeof(*ps));
    if (h & HidNpadButton_Up) ps->buttons |= NC_PAD_DPAD_UP;
    if (h & HidNpadButton_Down) ps->buttons |= NC_PAD_DPAD_DOWN;
    if (h & HidNpadButton_Left) ps->buttons |= NC_PAD_DPAD_LEFT;
    if (h & HidNpadButton_Right) ps->buttons |= NC_PAD_DPAD_RIGHT;
    if (h & HidNpadButton_Plus) ps->buttons |= NC_PAD_START;
    if (h & HidNpadButton_Minus) ps->buttons |= NC_PAD_BACK;
    if (h & HidNpadButton_StickL) ps->buttons |= NC_PAD_LTHUMB;
    if (h & HidNpadButton_StickR) ps->buttons |= NC_PAD_RTHUMB;
    ps->analog[0] = (h & HidNpadButton_B) ? 0xFF : 0;  /* A */
    ps->analog[1] = (h & HidNpadButton_A) ? 0xFF : 0;  /* B */
    ps->analog[2] = (h & HidNpadButton_Y) ? 0xFF : 0;  /* X */
    ps->analog[3] = (h & HidNpadButton_X) ? 0xFF : 0;  /* Y */
    ps->analog[4] = (h & HidNpadButton_R) ? 0xFF : 0;  /* negro */
    ps->analog[5] = (h & HidNpadButton_L) ? 0xFF : 0;  /* blanco */
    ps->analog[6] = (h & HidNpadButton_ZL) ? 0xFF : 0; /* gatillo izquierdo */
    ps->analog[7] = (h & HidNpadButton_ZR) ? 0xFF : 0; /* gatillo derecho */
    HidAnalogStickState l = padGetStickPos(pad, 0), r = padGetStickPos(pad, 1);
    ps->lx = (int16_t)l.x;
    ps->ly = (int16_t)l.y;
    ps->rx = (int16_t)r.x;
    ps->ry = (int16_t)r.y;
}

/* v0.20.60: hasta cuatro jugadores, cada uno con su control: el número que le da la
 * consola (la luz) es el del Xbox. El 1 es también el de los Joy-Con puestos en la
 * consola. Antes se le pedía a la Switch un solo control, y desconectaba los demás. */
static PadState g_jug[MANDOS];
static u64 g_jug_visto[MANDOS];
static u64 g_jug_mudo[MANDOS]; /* apretados desde el menú: el juego no los ve hasta que se suelten */
static Agacha g_jug_ag[MANDOS]; /* v0.20.28 */

static void mandos_inicia(void)
{
    for (unsigned j = 0; j < MANDOS; j++) {
        padInitializeWithMask(&g_jug[j], j ? 1ull << j : 1ull | 1ull << HidNpadIdType_Handheld);
    }
}

/* Lee los controles y se los da al juego (si no, quietos). Los botones del que está
 * apretando un atajo de XboxNX, que el juego no los ve; 0 si ninguno. */
static u64 mandos_lee(bool al_juego)
{
    const u64 menu = HidNpadButton_Minus | HidNpadButton_Plus, foto = HidNpadButton_Minus | HidNpadButton_StickL,
              sale = HidNpadButton_StickL | HidNpadButton_StickR, t = armTicksToNs(armGetSystemTick());
    static u32 antes = ~0u;
    u64 atajo = 0;
    u32 hay = 1, son = 0; /* son: de qué clase es cada uno (4 bits) */
    for (unsigned j = 0; j < MANDOS; j++) {
        padUpdate(&g_jug[j]);
        const u64 h = padGetButtons(&g_jug[j]);
        if (padIsConnected(&g_jug[j])) {
            g_jug_visto[j] = t;
            const u32 e = padGetStyleSet(&g_jug[j]);
            son |= ((padIsHandheld(&g_jug[j]) ? 1u : 0) | (e & HidNpadStyleTag_NpadFullKey ? 2u : 0) | (e & HidNpadStyleTag_NpadJoyDual ? 4u : 0) |
                    (e & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight) ? 8u : 0)) << 4 * j;
        }
        /* un corte de menos de un segundo no es desconectarlo */
        if (g_jug_visto[j] && t - g_jug_visto[j] < 1000000000ull) {
            hay |= 1u << j;
        }
        g_jug_mudo[j] = al_juego ? g_jug_mudo[j] & h : h;
        NcPadState ps = {0};
        /* v0.20.62: los de los sticks, solo si se pidieron en el menú: en Halo 2 son
         * agacharse y el acercamiento, y apretados a la vez sacaban del juego */
        const bool es = (h & menu) == menu || (g_l3r3 && ((h & foto) == foto || (!j && (h & sale) == sale)));
        if (es && !atajo) {
            atajo = h;
        }
        if (al_juego && !es) {
            pad_to_xbox(&g_jug[j], h & ~g_jug_mudo[j], &ps);
            if (agacha_tick(&g_jug_ag[j], (ps.buttons & NC_PAD_LTHUMB) != 0, ps.lx, ps.ly, hw_stats()->flips, prof_now_ns()) &&
                g_agacha && g_game.xbe.title_id == 0x4D530064u) {
                ps.lx = ps.ly = 0;
            }
        }
        nc_pad_set(j, &ps);
    }
    usb_pads(hay);
    if (son != antes) { /* para el menú y el registro */
        static const char *const n[] = {"consola", "Pro", "Joy-Con", "un solo Joy-Con"};
        size_t p = 0;
        antes = son;
        g_ui.mandos_cambios++;
        g_ui.mandos[0] = 0;
        for (unsigned j = 0; j < MANDOS; j++) {
            bool otro = false;
            for (unsigned i = 0; i < 4 && p < sizeof(g_ui.mandos); i++) {
                if (!(son >> (4 * j + i) & 1)) {
                    continue;
                }
                p += (size_t)(otro ? snprintf(g_ui.mandos + p, sizeof(g_ui.mandos) - p, " %s %s", TR("y"), TR(n[i]))
                                   : snprintf(g_ui.mandos + p, sizeof(g_ui.mandos) - p, "%s%u: %s", p ? " · " : "", j + 1, TR(n[i])));
                otro = true;
            }
        }
    }
    return atajo;
}

/* v0.20.52: con cada captura, dos cuadros de instrucciones buscando de dónde salen
 * los números inválidos (cpu_run_mira) */
#define MIRA_INSTR 10000000u
static bool g_mira;
static void mira_empieza(void)
{
    memset(&g_run.inv, 0, sizeof(g_run.inv));
    g_run.mira = MIRA_INSTR;
    g_mira = true;
}

static void mira_termina(void)
{
    g_mira = false;
    FILE *f = fopen(DIR_APP "invalidas.txt", "w");
    if (!f) {
        return;
    }
    const CpuInv *v = &g_run.inv;
    fprintf(f, "v%s · %s (%08X) · cuentas con resultado inválido: %llu en %llu instrucciones, en %u sitios\n", APP_VER, g_game.xbe.title_name,
            (unsigned)g_game.xbe.title_id, (unsigned long long)v->total, (unsigned long long)v->instr, v->n);
    for (unsigned i = 0; i < v->n; i++) {
        fprintf(f, "%08X ×%u  ", (unsigned)v->q[i].eip, (unsigned)v->q[i].veces);
        for (unsigned j = 0; j < 8; j++) {
            fprintf(f, "%02X", v->q[i].b[j]);
        }
        fprintf(f, "  st0 %.17g st1 %.17g [mem] %08X cw %04X ·", v->q[i].st0, v->q[i].st1, (unsigned)v->q[i].mem, v->q[i].cw);
        for (unsigned j = 0; j < 8; j++) {
            fprintf(f, " %08X", (unsigned)v->q[i].r[j]);
        }
        fprintf(f, "\n");
    }
    fclose(f);
}

/* v0.22.1: el cuadro que sigue, a volcados/cuadro_NNN (para tools/replay.c) */
static char g_cap_dir[160];
static bool capture_start(bool con_registro)
{
    int cs = hw_capture_state();
    if (g_run.state != RUN_ACTIVE || cs == 1 || cs == 2) {
        return false;
    }
    struct stat sc;
    mkdir("sdmc:/switch/XboxNX/volcados", 0777);
    if (con_registro) { /* v0.20.49: la que va con los registros, siempre en la misma carpeta (son 65 MB) */
        snprintf(g_cap_dir, sizeof(g_cap_dir), "sdmc:/switch/XboxNX/volcados/cuadro_registro");
    }
    for (int i = 1; i < 1000 && !con_registro; i++) {
        snprintf(g_cap_dir, sizeof(g_cap_dir), "sdmc:/switch/XboxNX/volcados/cuadro_%03d", i);
        if (stat(g_cap_dir, &sc) != 0) {
            break;
        }
    }
    mkdir(g_cap_dir, 0777);
    hw_capture_arm(g_cap_dir);
    snprintf(g_cap_path, sizeof(g_cap_path), "%s", g_cap_dir);
    g_cap_t = armGetSystemTick();
    mira_empieza();
    return true;
}

/* ---- v0.20.0: el menú encima del juego (− y + juntos) ---- */

static bool opt_file(const char *name) /* ¿existe sd:/switch/XboxNX/<name>? */
{
    char p[96];
    struct stat st;
    snprintf(p, sizeof(p), DIR_APP "%s", name);
    return stat(p, &st) == 0;
}

static void opt_file_set(const char *name, bool on)
{
    char p[96];
    snprintf(p, sizeof(p), DIR_APP "%s", name);
    if (on) {
        FILE *f = fopen(p, "w");
        if (f) {
            fclose(f);
        }
    } else {
        remove(p);
    }
}

static UiMenuRow *menu_add(const char *label, bool on, bool action)
{
    static UiMenuRow lost;
    UiMenuRow *r = g_ui.menu_n < UI_MENU_ROWS ? &g_ui.menu_rows[g_ui.menu_n++] : &lost;
    snprintf(r->label, sizeof(r->label), "%s", label);
    r->value[0] = 0;
    r->on = on;
    r->action = action;
    return r;
}

#define MENU_VAL(r, ...) snprintf((r)->value, sizeof((r)->value), __VA_ARGS__)

static void menu_close(void) { g_ui.menu = false; }

/* v0.20.22: las filas que salen en más de un lugar del menú. hit: se cambia, hacia d */
static bool fila_idioma(UiMenuRow *r, bool hit, int d)
{
    if (hit) {
        g_lang = d > 0 ? (g_lang >= 9 ? 1 : g_lang + 1) : (g_lang <= 1 ? 9 : g_lang - 1);
    }
    MENU_VAL(r, "%s", kernel_language_name(g_lang));
    return hit;
}

/* v0.20.72: el idioma de XboxNX. Su nombre va en el mismo idioma: así se encuentra siempre. */
static bool fila_idioma_menu(bool hit, int d)
{
    if (hit) {
        g_idioma_menu = (g_idioma_menu + IDIOMA_N + 1 + (unsigned)d) % (IDIOMA_N + 1);
        idioma_aplicar();
    }
    UiMenuRow *r = menu_add("Idioma de XboxNX", true, false);
    if (g_idioma_menu) {
        MENU_VAL(r, "%s", idioma_nombre((int)g_idioma_menu - 1));
    } else {
        MENU_VAL(r, TR("El de la Switch (%s)"), idioma_nombre(g_idioma_switch));
    }
    return hit;
}

static bool fila_region(UiMenuRow *r, bool hit, int d)
{
    if (hit) {
        static const unsigned o[4] = {0, 1, 2, 4};
        int i = 0;
        while (i < 3 && o[i] != g_region) i++;
        g_region = o[(i + 4 + d) & 3];
    }
    MENU_VAL(r, "%s", kernel_region_name(g_region));
    return hit;
}

static void ver_versiones(void)
{
    g_ui.ver_sel = g_ui.ver_first = 0;
    g_ui.ver_ask = false;
    g_ui.screen = UI_VERSIONS;
    if (!act_cuantas()) {
        act_buscar();
    }
}

/* v0.20.30: pasar juegos por Wi-Fi, sin salir a otro programa. Solo se atiende
 * la red con la pantalla abierta, y mientras la consola no se duerme. */
static void pasar_juegos(void)
{
    recibir_fondos(DIR_FONDOS);
    recibir_abre(GAMES_DIR, APP_VER, NULL);
    recibir_info(&g_ui.rec);
    appletSetAutoSleepDisabled(true);
    g_ui.screen = UI_RECIBIR;
}

static void pasar_juegos_fin(void)
{
    mandar_para();
    int n = recibir_cierra();
    appletSetAutoSleepDisabled(false);
    g_ui.screen = UI_LIBRARY;
    if (n) {
        scan_games();
    }
}

/* v0.20.38: a otra Switch que tiene abierta "Pasar juegos". La consola elegida
 * sigue siendo la misma aunque aparezcan otras; si se va, la primera que haya. */
static void mandar_mira(void)
{
    recibir_info(&g_ui.rec);
    mandar_info(&g_ui.man);
    int n = ui_mandar_consolas(&g_ui);
    RecOtra o;
    for (int i = 0; i < n; i++) {
        ui_mandar_consola(&g_ui, i, &o);
        if (!strcmp(o.ip, g_ui.man_ip)) {
            return;
        }
    }
    g_ui.man_ip[0] = 0;
    if (n) {
        ui_mandar_consola(&g_ui, 0, &o);
        snprintf(g_ui.man_ip, sizeof(g_ui.man_ip), "%s", o.ip);
    }
}

static void mandar_paso(u64 k, int tx, int ty, bool *dirty)
{
    static u64 visto;
    const bool yendo = mandar_yendo();
    const int hit = tx >= 0 ? ui_mandar_at(&g_ui, tx, ty) : -1;
    bool ok = (k & HidNpadButton_A) != 0;
    if (k || tx >= 0) {
        *dirty = true;
    }
    if (g_ui.man_dir) {
        int d = (k & HidNpadButton_AnyUp ? 1 : 0) - (k & HidNpadButton_AnyDown ? 1 : 0) + (k & HidNpadButton_AnyRight ? 10 : 0) -
                (k & HidNpadButton_AnyLeft ? 10 : 0);
        g_ui.man_num = (g_ui.man_num - 1 + d + 254) % 254 + 1;
        if (ok) {
            const char *p = strrchr(g_ui.rec.ip, '.');
            if (p) {
                snprintf(g_ui.man_mano, sizeof(g_ui.man_mano), "%.*s%d", (int)(p - g_ui.rec.ip) + 1, g_ui.rec.ip, g_ui.man_num);
                snprintf(g_ui.man_ip, sizeof(g_ui.man_ip), "%s", g_ui.man_mano);
            }
        }
        g_ui.man_dir = !ok && !(k & HidNpadButton_B);
    } else if (yendo) {
        if (k & HidNpadButton_B) {
            mandar_para();
        }
    } else {
        int n = g_ui.ncards, c = ui_mandar_consolas(&g_ui), rows;
        if (hit >= UI_MAN_CONSOLA || (k & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))) {
            RecOtra o;
            int cual = hit - UI_MAN_CONSOLA;
            for (int i = 0; hit < UI_MAN_CONSOLA && i < c; i++) {
                ui_mandar_consola(&g_ui, i, &o);
                if (!strcmp(o.ip, g_ui.man_ip)) {
                    cual = (i + (k & HidNpadButton_AnyRight ? 1 : c - 1)) % c;
                }
            }
            if (cual >= 0 && cual < c) {
                ui_mandar_consola(&g_ui, cual, &o);
                snprintf(g_ui.man_ip, sizeof(g_ui.man_ip), "%s", o.ip);
            }
        } else if (hit >= 0) {
            ok = hit == g_ui.man_sel; /* el primer toque elige */
            g_ui.man_sel = hit;
        }
        g_ui.man_sel += (k & HidNpadButton_AnyDown) && g_ui.man_sel + 1 < n ? 1 : (k & HidNpadButton_AnyUp) && g_ui.man_sel > 0 ? -1 : 0;
        if (k & HidNpadButton_B) {
            mandar_para();
            memset(&g_ui.man, 0, sizeof(g_ui.man));
            g_ui.screen = UI_RECIBIR;
            return;
        }
        if (k & HidNpadButton_X) {
            const char *p = strrchr(g_ui.rec.ip, '.');
            g_ui.man_dir = p != NULL;
            g_ui.man_num = p && !g_ui.man_num ? atoi(p + 1) : g_ui.man_num;
        } else if (ok && g_ui.man_sel < n && g_ui.man_ip[0]) {
            char ruta[512];
            int puerto = REC_WEB;
            for (int i = 0; i < g_ui.rec.notras; i++) {
                puerto = strcmp(g_ui.rec.otra[i].ip, g_ui.man_ip) ? puerto : g_ui.rec.otra[i].puerto;
            }
            card_ruta(&g_cards[g_ui.man_sel], ruta, sizeof(ruta));
            mandar_abre(ruta, g_ui.man_ip, puerto);
        }
        mandar_info(&g_ui.man);
        rows = ui_mandar_rows(&g_ui);
        g_ui.man_first = g_ui.man_sel < g_ui.man_first ? g_ui.man_sel : g_ui.man_sel >= g_ui.man_first + rows ? g_ui.man_sel - rows + 1 : g_ui.man_first;
    }
    u64 ya = armGetSystemTick();
    if (*dirty || armTicksToNs(ya - visto) > 500000000ull) {
        visto = ya;
        mandar_mira();
        *dirty = true;
    }
}

/* v0.20.33: los datos de Insignia de cada quien, con su guía */
static void preparar_insignia(void)
{
    recibir_abre(GAMES_DIR, APP_VER, "sdmc:/switch/XboxNX");
    recibir_info(&g_ui.rec);
    g_ui.hay = kernel_live_hay(HDD_ROOT);
    g_ui.insignia_on = net_mode() == NET_LIVE;
    appletSetAutoSleepDisabled(true);
    g_ui.screen = UI_INSIGNIA;
}

/* v0.20.63: invitar un cafecito (cafe.h) */
static u64 g_cafe_t;

static void ver_cafe(void)
{
    g_ui.cafe_sel = 0;
    g_ui.cafe_ms = 0;
    g_cafe_t = armGetSystemTick();
    g_ui.screen = UI_CAFE;
}

/* El aviso, una sola vez en la vida, con juegos en la biblioteca y nada más urgente que decir */
static bool cafe_toca(void)
{
    if (g_cafe_visto || g_ui.screen != UI_LIBRARY || g_ui.menu || !g_ncards || g_ui.album || g_ui.last_crash[0] || !cafe_vias()) {
        return false;
    }
    g_cafe_visto = true;
    ajustes_guardar();
    g_ui.cafe_ms = 0;
    g_cafe_t = armGetSystemTick();
    return g_ui.cafe_aviso = true;
}

static int menu_step(int v, int d, int step, int lo, int hi)
{
    v += d * step;
    return v < lo ? lo : v > hi ? hi : v;
}

/* v0.20.79: cómo fue el juego desde la USB, para los registros */
static void usb_apunta(void)
{
    const XDiscUsbCuenta c = xdisc_usb_cuenta;
    if (!c.lecturas) {
        return;
    }
    FILE *f = fopen(DIR_APP "usb.txt", "w");
    if (f) {
        char t[64];
        fprintf(f, "Último juego desde una memoria USB: %s (%08X) · memoria: %s\n", g_game.xbe.title_name, (unsigned)g_game.xbe.title_id,
                memusb_cual(g_game.disc.ruta, t, sizeof(t))[0] ? t : "ya no está puesta");
        fprintf(f, "%llu lecturas · %.1f MB · %.1f MB/s · %.2f ms cada una · la más larga %.1f ms · abierta otra vez: %u\n",
                (unsigned long long)c.lecturas, (double)c.bytes / 1e6, c.ns ? (double)c.bytes * 1e3 / (double)c.ns : 0.0,
                (double)c.ns / 1e6 / (double)c.lecturas, (double)c.ns_max / 1e6, c.vueltas);
        fclose(f);
    }
}

/* v0.20.29: y a la biblioteca */
static void detener(void)
{
    usb_apunta();
    g_run.state = RUN_CPU_STOP;
    snprintf(g_run.end, sizeof(g_run.end), TR("Detenido por ti"));
    env_enviar("se detuvo el juego"); /* v0.20.19 */
    g_ui.run_screen = false;
    g_ui.screen = UI_LIBRARY;
}

/* Todo para depurar: RAM, páginas, hilos, llamadas y default.xbe, y el cuadro
 * que sigue. v0.20.29: desde el menú, pestaña Sistema (antes, − en el registro). */
static void volcado(void)
{
    /* v0.18.89 (de la 0.18.86.4): cada uno en volcados/<juego>_<TitleID>_<n> */
    snprintf(g_ui.toast, sizeof(g_ui.toast), TR("Guardando volcado de %s..."),
             g_game.xbe_rc == XBE_OK && g_game.xbe.title_name[0] ? g_game.xbe.title_name : TR("(sin nombre)"));
    present();
    hw_pfifo_hold(true); /* v0.18.79: el hilo del push buffer, quieto mientras tanto */
    gpu_flush_all(); /* lo que está en la GPU, a la RAM */
    static char vdir[256];
    bool vok = dump_game(&g_run, &g_game, g_cards[g_ui.sel].file, "sdmc:/switch/XboxNX/volcados", vdir,
                         sizeof(vdir), g_ui.toast, sizeof(g_ui.toast));
    /* y el cuadro siguiente entero, para repetirlo en la PC */
    snprintf(g_cap_path, sizeof(g_cap_path), "%s", vok || vdir[0] ? vdir : "sdmc:/switch/XboxNX/volcado");
    hw_capture_arm(g_cap_path);
    mira_empieza();
    hw_pfifo_hold(false);
    g_cap_seen = 1;
}

/* Arma las filas de la pestaña; con act != 0 además cambia la elegida
 * (act: -1 ←, 1 →, 2 A). Una sola función: la fila y lo que hace, juntas. */
static void menu_build(int act)
{
    int sel = g_ui.menu_row, d = act == -1 ? -1 : 1;
    bool save = false, vivo = g_ui.screen == UI_RUN && g_run.state == RUN_ACTIVE; /* hay un juego corriendo */
    UiMenuRow *r;
#define HIT (act && sel == g_ui.menu_n - 1)
#define TOGGLE(var) do { if (HIT) { (var) = !(var); save = true; } } while (0)
    g_ui.menu_n = 0;
    g_ui.menu_note[0] = 0;
    switch (g_ui.menu_tab) {
    case 0: /* General */
        if (vivo) {
            menu_add("Seguir jugando", true, true);
            if (HIT && act == 2) {
                menu_close();
                g_ui.run_screen = true;
            }
            if (env_hay()) { /* v0.20.62: lo que hacía L3 + R3, sin salir del juego */
                const int cs = hw_capture_state();
                const bool ya = cs == 1 || cs == 2 || (cs == 3 && env_estado() == ENV_ENVIANDO);
                r = menu_add("Mandar captura de lo que se ve", !ya, true);
                MENU_VAL(r, "%s", cs == 1 || cs == 2 ? TR("capturando...") : ya ? TR("enviando...") : g_ram_live ? TR("solo registros (Insignia)") : TR("pulsa A"));
                if (HIT && act == 2 && !ya) {
                    menu_close();
                    g_ui.run_screen = true;
                    diag_full(&g_run, "captura pedida desde el menú");
                    env_enviar("captura pedida desde el menú");
                    if (!g_ram_live) { /* con Insignia la RAM lleva datos de la cuenta */
                        capture_start(true);
                    }
                    break;
                }
            }
        } else { /* v0.20.22: lo que cambiaban R, L y ZR en la biblioteca */
            r = menu_add("Pasar juegos por Wi-Fi", g_ui.screen == UI_LIBRARY, true); /* v0.20.30 */
            MENU_VAL(r, TR("pulsa A"));
            if (HIT && act == 2) {
                menu_close();
                pasar_juegos();
                break;
            }
            Partidas pa; /* v0.20.53: solo si este juego tiene dos */
            uint32_t tid = g_run.state != RUN_ACTIVE && g_ui.sel < g_ncards && g_cards[g_ui.sel].ok ? g_cards[g_ui.sel].title_id : 0;
            if (tid && kernel_partidas_otra(HDD_ROOT, tid, &pa)) {
                char fe[48];
                r = menu_add("Avance guardado", true, false);
                if (HIT) {
                    kio_cierra();
                }
                if (HIT && kernel_partidas_cambia(HDD_ROOT, tid)) {
                    kernel_partidas_elegida(HDD_ROOT, tid);
                    kernel_partidas_otra(HDD_ROOT, tid, &pa);
                }
                ui_fecha(pa.de_ahora, fe, sizeof(fe));
                MENU_VAL(r, TR("el de %s Insignia (%s)"), pa.con ? TR("con") : TR("sin"), fe);
                snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), TR("%.40s tiene dos avances: con ← y → cambias entre los dos. No se borra ninguno."), g_cards[g_ui.sel].title);
            }
            r = menu_add("Apariencia", true, false); /* v0.20.80 */
            if (HIT) {
                g_tema = (g_tema + UI_TEMAS + (unsigned)d) % UI_TEMAS, save = true;
                ui_tema(g_tema);
                fondo_aplica();
                g_ui.rueda = (float)g_ui.sel;
            }
            MENU_VAL(r, "%s", g_tema ? TR("Retro") : TR("Moderna"));
            r = menu_add("Fondo", true, false); /* v0.20.81 */
            if (HIT) {
                fondo_cambia(d), save = true;
            }
            {
                static const char *const n[FONDOS_MIOS] = {"El de la apariencia", "Ondas", "Neón", "Aurora", "Liso"};
                MENU_VAL(r, "%.60s", g_fondo < FONDOS_MIOS ? TR(n[g_fondo]) : g_fondo_img);
            }
            if (sel == g_ui.menu_n - 1) {
                snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), "%s", TR("Para poner el tuyo: una imagen JPG o PNG en switch/XboxNX/fondos, o mándala en Pasar juegos por Wi-Fi."));
            }
            save |= fila_idioma_menu(act && sel == g_ui.menu_n, d);
            r = menu_add("Idioma del Xbox", true, false);
            save |= fila_idioma(r, HIT, d);
            r = menu_add("Región del Xbox", true, false);
            save |= fila_region(r, HIT, d);
        } /* (el formato de pantalla, en Pantalla) */
        if (g_avanzado) {
            r = menu_add("Velocidad del reloj", true, false);
            if (HIT) {
                g_nspi = d > 0 ? (g_nspi >= 8 ? 8 : g_nspi * 2) : (g_nspi <= 1 ? 1 : g_nspi / 2);
                g_kernel.ns_per_instr = g_nspi;
                save = true;
            }
            MENU_VAL(r, TR("%u ns por instrucción"), g_nspi);
        }
        if (!vivo) {
            r = menu_add("Actualizar XboxNX", true, true);
            MENU_VAL(r, act_nueva() ? TR("hay una nueva: %s") : TR("tienes la %s"), act_nueva() ? act_nueva() : APP_VER);
            if (HIT && act == 2) {
                menu_close();
                ver_versiones();
            }
            if (g_ui.screen == UI_LIBRARY && g_ncards) { /* v0.20.29: antes, al abrirlo */
                r = menu_add("Datos del juego elegido", true, true);
                MENU_VAL(r, TR("pulsa A"));
                if (HIT && act == 2) {
                    menu_close();
                    open_detail();
                    break;
                }
            }
            if (g_ui.screen == UI_LIBRARY) {
                r = menu_add("Pruebas de la consola", true, true);
                MENU_VAL(r, TR("pulsa A"));
                if (HIT && act == 2) {
                    menu_close();
                    if (!g_probe_done) {
                        probe_run(&g_probe);
                        g_probe_done = true;
                    }
                    g_ui.screen = UI_PROBE;
                }
            }
            if (g_ui.screen == UI_LIBRARY && cafe_vias()) { /* v0.20.63 */
                r = menu_add("Invitar un cafecito", true, true);
                MENU_VAL(r, TR("pulsa A"));
                if (HIT && act == 2) {
                    menu_close();
                    ver_cafe();
                }
            }
            break;
        }
        save |= fila_idioma_menu(act && sel == g_ui.menu_n, d);
        r = menu_add("Datos al tocar la pantalla", true, false); /* v0.20.32 */
        if (HIT) {
            g_ui.touch = g_toque = !g_toque, save = true;
            g_ui.run_diag = false;
        }
        MENU_VAL(r, "%s", g_toque ? TR("Sí") : TR("No"));
        r = menu_add("Datos al apretar L3 y R3", true, false); /* v0.20.62 */
        TOGGLE(g_l3r3);
        MENU_VAL(r, "%s", g_l3r3 ? TR("Sí") : TR("No"));
        if (vivo) { /* v0.20.39; v0.20.43: solo con un juego abierto, y para él */
            r = menu_add("Límite de FPS de este juego", true, false);
            if (HIT) {
                limite_poner(g_game.xbe.title_id, (limite_de(g_game.xbe.title_id) + 3 + (unsigned)d) % 3);
                save = true;
                limite_aplicar();
            }
            unsigned v = limite_de(g_game.xbe.title_id);
            MENU_VAL(r, "%s", v == 1 ? TR("No") : v ? TR("30 (si va en cámara lenta, quítalo)") : limite_auto() ? TR("Según el juego (30)") : limite_a_ratos() ? (hw_flip_min() == 2 ? TR("Automático (ahora 30)") : TR("Automático (ahora no)")) : TR("Según el juego (no)"));
        }
        if (g_avanzado) {
            r = menu_add("Traductor (JIT)", true, false);
            if (HIT) g_run.cpu.jit_hot = g_run.cpu.jit_hot ? 0 : 4;
            MENU_VAL(r, "%s", g_run.cpu.jit_hot ? TR("encendido") : TR("apagado (lento)"));
            r = menu_add("Gráficos en su propio núcleo", true, false); /* v0.20.29: antes ZL + ZR en el registro */
            if (HIT) {
                hw_pfifo_set(!hw_pfifo_wanted());
                save = true;
            }
            MENU_VAL(r, "%s", hw_pfifo_wanted() ? TR("Sí") : TR("No (más lento)"));
        }
        menu_add("Ver el registro del emulador", true, true);
        if (HIT && act == 2) {
            menu_close();
            g_ui.run_screen = false;
        }
        menu_add("Detener el juego", true, true);
        if (HIT && act == 2) {
            menu_close();
            detener();
        }
        break;
    case 1: { /* Controles */
        static const char *const m[][2] = {{"A y B del Xbox", "B y A"}, {"X del Xbox", "Y"}, {"Y del Xbox", "X"},
                                           {"Negro y blanco", "R y L"}, {"Gatillos", "ZL y ZR"}, {"Start y Back", "+ y -"},
                                           {"Este menú", "- y + juntos"}};
        MENU_VAL(menu_add("Controles conectados", false, false), "%s", g_ui.mandos[0] ? g_ui.mandos : TR("ninguno")); /* v0.20.60 */
        snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), "%s", TR("Cada control es el jugador que marca su luz. Para cambiar el orden: botón HOME, Controles."));
        for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
            MENU_VAL(menu_add(m[i][0], false, false), "%s", m[i][1]);
        }
        MENU_VAL(menu_add("Cambiar los botones", false, false), TR("pendiente"));
        { /* v0.20.26 */
            static const char *const nv[VIBRA_N] = {"No", "Suave", "Normal", "Fuerte"};
            r = menu_add("Vibración", true, false);
            if (HIT) {
                g_vibra = (g_vibra + VIBRA_N + (unsigned)d) % VIBRA_N, save = true;
                vibra_probar();
            }
            MENU_VAL(r, "%s", nv[g_vibra]);
            if (g_vibra && !vibra_permitida()) {
                snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), TR("La vibración está apagada en la consola: Configuración → Controles y sensores"));
            }
            r = menu_add("Halo 2: agacharse caminando", true, false); /* v0.20.28 */
            if (HIT) g_agacha = !g_agacha, save = true;
            MENU_VAL(r, "%s", g_agacha ? TR("Sí") : TR("No"));
        }
        break;
    }
    case 2: { /* Pantalla */
        bool vk = gpu_vulkan(), dr = gpu_direct_ready() && !gpu_direct_failed();
        r = menu_add("Resolución interna", dr, false);
        if (HIT && dr) g_res = (unsigned)menu_step((int)g_res, d, 1, 0, RES_N), save = true; /* v0.20.51 */
        {
            float sx, sy;
            res_escala(g_res ? (int)g_res - 1 : (int)g_ui.res_paso, g_wide, &sx, &sy);
            unsigned rw = (unsigned)(640 * sx + 0.5f), rh = (unsigned)(480 * sy + 0.5f);
            MENU_VAL(r, !dr ? TR("necesita la pantalla directa") : g_res == 1 ? TR("%ux%u (la del Xbox)") : g_res ? "%ux%u" : TR("Automática (ahora %ux%u)"), rw, rh);
        }
        { /* v0.20.56; v0.20.74: HD */
            static const char *const tx[4] = {"Como en el Xbox", "Nítidas a lo lejos", "HD", "HD, y guardar las del juego"};
            r = menu_add("Texturas", vk, false);
            unsigned v = g_detalle ? 1 + g_hd : 0;
            if (HIT && vk) {
                v = (v + 4 + (unsigned)d) % 4, g_detalle = v != 0, save = true;
                g_hd = v ? v - 1 : g_hd;
                hd_aplicar();
            }
            MENU_VAL(r, "%s", !vk ? TR("necesita Vulkan") : TR(tx[v]));
            r = menu_add("Filtro de imagen", dr, false);
            if (HIT && dr) g_filtro = (g_filtro + 3 + (unsigned)d) % 3, save = true;
            MENU_VAL(r, "%s", !dr ? TR("necesita la pantalla directa") : !g_filtro ? TR("No") : g_detauto.apagado ? TR("ahora no: la gráfica no alcanza") : g_filtro == 1 ? TR("Natural") : TR("Fuerte"));
        }
#ifdef XBOXNX_VULKAN
        bool fv = opt_file("vulkan_render.txt"), fd = opt_file("vulkan_directo.txt");
        r = menu_add("Dibujar con", true, false); /* v0.20.74: las dos en una */
        if (HIT) {
            const unsigned v = ((fv ? fd ? 0u : 1u : 2u) + 3 + (unsigned)d) % 3;
            opt_file_set("vulkan_render.txt", fv = v < 2);
            if (v < 2) opt_file_set("vulkan_directo.txt", fd = !v);
        }
        MENU_VAL(r, "%s%s", !fv ? "OpenGL" : fd ? TR("Vulkan, directo a la pantalla") : "Vulkan", fv != vk || (fv && fd != dr) ? TR(" (al reabrir XboxNX)") : "");
#else
        (void)vk;
        MENU_VAL(menu_add("Vulkan", false, false), TR("solo en XboxNX_vulkan.nro"));
#endif
        r = menu_add("Formato", true, false);
        TOGGLE(g_wide);
        MENU_VAL(r, "%s", g_wide ? "16:9" : "4:3");
        r = menu_add("Saltar cuadros", true, false);
        if (HIT) hw_set_frameskip((unsigned)menu_step((int)hw_frameskip(), d, 1, 1, 6)), save = true;
        if (hw_frameskip() <= 1) MENU_VAL(r, TR("no")); else MENU_VAL(r, TR("hasta %u seguidos"), hw_frameskip() - 1);
        r = menu_add("Contador de FPS", dr, false);
        if (dr) TOGGLE(g_fps_on);
        MENU_VAL(r, "%s", g_fps_on ? TR("sí") : TR("no"));
        r = menu_add("Brillo", true, false);
        if (HIT) g_brillo = menu_step(g_brillo, d, 5, -50, 50), save = true;
        MENU_VAL(r, "%+d", g_brillo);
        r = menu_add("Contraste", true, false);
        if (HIT) g_contraste = menu_step(g_contraste, d, 10, 50, 200), save = true;
        MENU_VAL(r, "%d%%", g_contraste);
        r = menu_add("Saturación", true, false);
        if (HIT) g_saturacion = menu_step(g_saturacion, d, 10, 0, 200), save = true;
        MENU_VAL(r, "%d%%%s", g_saturacion, dr ? TR(" (no en pantalla directa)") : "");
        r = menu_add("Gamma", true, false);
        if (HIT) g_gamma = menu_step(g_gamma, d, 10, 50, 200), save = true;
        MENU_VAL(r, "%d%%", g_gamma);
        snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), "%s",
                 TR("El formato que ve el juego cambia al arrancarlo otra vez. 2x y 3x se ven mejor pero pueden bajar los FPS."));
        break;
    }
    case 3: /* Audio */
        r = menu_add("Sonido", true, false);
        if (HIT) sound_set_on(!sound_on());
        MENU_VAL(r, "%s", sound_on() ? TR("encendido") : TR("apagado"));
        MENU_VAL(menu_add("Volumen", false, false), TR("con los botones de la Switch"));
        r = menu_add("Si el juego va lento", sound_on(), false); /* v0.20.67 */
        if (HIT && sound_on()) sound_set_propio(!sound_propio()), save = true;
        MENU_VAL(r, "%s", sound_propio() ? TR("el sonido sigue normal") : TR("el sonido va lento también"));
        snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), "%s", TR("Si en una escena lenta las voces se adelantan a la imagen, cámbialo."));
        break;
    case 4: /* Red */
        r = menu_add("Red del Xbox", true, false);
        if (HIT) net_set_mode((net_mode() + 3 + d) % 3), save = true;
        MENU_VAL(r, "%s", net_mode() == NET_OFF ? TR("apagada") : net_mode() == NET_LINK ? "System Link (Wi-Fi)" : TR("Insignia y System Link"));
        {
            char st[160];
            net_status(st, sizeof(st));
            MENU_VAL(menu_add("Estado", false, false), "%s", st);
        }
        MENU_VAL(menu_add("Xbox Live", false, false), "%.70s", kernel_live_info());
        r = menu_add("Preparar Insignia, paso a paso", g_ui.screen == UI_LIBRARY, true); /* v0.20.33 */
        MENU_VAL(r, g_ui.screen == UI_LIBRARY ? TR("pulsa A") : TR("en la biblioteca"));
        if (HIT && act == 2 && g_ui.screen == UI_LIBRARY) {
            menu_close();
            preparar_insignia();
            break;
        }
        snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), "%s",
                 net_mode() == NET_LIVE ? TR("Vale al volver a abrir el juego. Tus partidas son las mismas con Insignia o sin él.")
                                        : TR("Vale al volver a abrir el juego."));
        break;
    default: /* Sistema */
        if (vivo) {
            r = menu_add("Idioma", true, false);
            save |= fila_idioma(r, HIT, d);
            r = menu_add("Región", true, false);
            save |= fila_region(r, HIT, d);
        }
#ifdef XBOXNX_VULKAN
        { /* v0.20.22: estaba en Pantalla, y con ella la última fila (Gamma) no cabía */
            bool fv = opt_file("vulkan_render.txt"), sv = opt_file("sin_vertices_gpu.txt");
            static int sv0 = -1; /* v0.21.0: como estaba al abrir (gpu_vk.c lo lee ahí) */
            if (sv0 < 0) sv0 = sv;
            r = menu_add("Vértices en la gráfica", fv, false);
            if (HIT && fv) opt_file_set("sin_vertices_gpu.txt", sv = !sv);
            MENU_VAL(r, "%s%s", sv ? TR("no") : TR("sí"), (int)sv != sv0 && fv ? TR(" (al reabrir XboxNX)") : "");
        }
#endif
        r = menu_add("Procesador y gráfica", true, false); /* v0.20.69; v0.20.78: los dos */
        if (HIT) g_reloj_auto = !g_reloj_auto, save = true;
        {
            const unsigned *mhz, *mg;
            const int n = clocks_escalones(&mhz), ng = clocks_escalones_gpu(&mg);
            MENU_VAL(r, !g_reloj_auto ? TR("siempre al máximo (%u y %u MHz)") : clocks_otro() && clocks_otro_gpu() ? TR("los pone sys-clk u otro") : TR("automático (ahora %u y %u MHz)"),
                     mhz[g_relojauto.listo ? g_relojauto.nivel : n - 1], mg[g_relojgpu.listo && g_relojgpu.nivel < ng ? g_relojgpu.nivel : ng - 1]);
        }
        MENU_VAL(menu_add("EEPROM", false, false), "%s", kernel_eeprom_info());
        MENU_VAL(menu_add("Gráficos", false, false), "%s", gpu_info());
        MENU_VAL(menu_add("Versión", false, false), act_nueva() ? TR("%s (hay %s: − en la biblioteca)") : "%s", APP_VER, act_nueva());
        { /* v0.22.0: el cuadro para repetirlo en la PC, sin el volcado entero */
            int cs = hw_capture_state();
            bool puede = g_run.state == RUN_ACTIVE && cs != 1 && cs != 2;
            r = menu_add("Enviar los registros a tu GitHub", env_hay(), true); /* v0.20.19 */
            if (HIT && act == 2) {
                if (vivo) {
                    diag_full(&g_run, "se pidió desde el menú");
                }
                gpu_log_save(NULL);
                env_enviar("se pidió desde el menú");
            }
            {
                char et[200];
                env_texto(et, sizeof(et));
                MENU_VAL(r, "%.90s", !env_hay() ? TR("falta github_token.txt") : env_estado() == ENV_ENVIANDO ? TR("enviando...") :
                         env_estado() == ENV_NADA ? TR("pulsa A") : et);
            }
            r = menu_add(g_l3r3 ? "Capturar un cuadro (− y L3 al jugar)" : "Capturar un cuadro", puede, true);
            if (HIT && act == 2 && capture_start(false)) {
                cs = 1;
                menu_close(); /* el cuadro que sigue */
            }
            const char *nm = strrchr(g_cap_dir, '/');
            MENU_VAL(r, "%s%s", cs == 1 ? TR("esperando un cuadro") : cs == 2 ? TR("capturando...") : cs == 3 ? TR("guardado: volcados") :
                     cs < 0 ? TR("no se pudo (¿SD llena?)") : TR("pulsa A"), cs == 3 && nm ? nm : "");
            if (vivo) {
                r = menu_add("Guardar un volcado (para depurar)", puede, true);
                MENU_VAL(r, TR("pulsa A"));
                if (HIT && act == 2) {
                    menu_close();
                    volcado();
                }
            }
        }
        if (vivo) {
            snprintf(g_ui.menu_note, sizeof(g_ui.menu_note), TR("El idioma y la región los lee el juego al arrancar."));
        }
        break;
    }
    if (g_ui.menu_row >= g_ui.menu_n) {
        g_ui.menu_row = g_ui.menu_n ? g_ui.menu_n - 1 : 0;
    }
    if (save) {
        imagen_aplicar();
        g_ui.wide = g_wide;
        if (!vivo) {
            console_apply();
        }
        ajustes_guardar();
    }
#undef HIT
#undef TOGGLE
}

static void menu_tab(int t)
{
    g_ui.menu_tab = (t + UI_MENU_TABS) % UI_MENU_TABS;
    g_ui.menu_row = 0;
    menu_build(0);
}

static void menu_input(u64 k, u64 held, int tx, int ty)
{
    int t = -1, r = -1;
    /* v0.20.49: la palanca hacia abajo y un poco de lado bajaba una fila y además le
     * cambiaba el valor: manda la dirección que llegó primero, y si son las dos, subir o bajar */
    const u64 vert = HidNpadButton_AnyUp | HidNpadButton_AnyDown, lado = HidNpadButton_AnyLeft | HidNpadButton_AnyRight;
    if ((k & vert) && (held & lado & ~k)) {
        k &= ~vert;
    }
    if (held & vert) {
        k &= ~lado;
    }
    if (tx >= 0) {
        if (!ui_menu_at(&g_ui, tx, ty, &t, &r)) {
            menu_close();
            return;
        }
        if (t >= 0) {
            menu_tab(t);
            return;
        }
        if (r >= 0) { /* el primer toque elige; el segundo la cambia */
            if (r == g_ui.menu_row) {
                k |= ui_menu_less(&g_ui, tx) ? HidNpadButton_Left : HidNpadButton_A;
            }
            g_ui.menu_row = r;
        }
    }
    if (k & (HidNpadButton_B | HidNpadButton_Plus)) {
        menu_close();
        return;
    }
    if (k & (HidNpadButton_L | HidNpadButton_ZL)) {
        menu_tab(g_ui.menu_tab - 1);
    } else if (k & (HidNpadButton_R | HidNpadButton_ZR)) {
        menu_tab(g_ui.menu_tab + 1);
    } else if ((k & HidNpadButton_AnyDown) && g_ui.menu_row + 1 < g_ui.menu_n) {
        g_ui.menu_row++;
    } else if ((k & HidNpadButton_AnyUp) && g_ui.menu_row > 0) {
        g_ui.menu_row--;
    }
    menu_build((k & HidNpadButton_A) ? 2 : (k & HidNpadButton_AnyRight) ? 1 : (k & HidNpadButton_AnyLeft) ? -1 : 0);
}

/* v0.20.22: lo que aprieta tocar un botón de la barra de abajo. */
static u64 hint_button(const char *b, bool right)
{
    static const struct {
        const char *b;
        u64 k;
    } t[] = {{"A", HidNpadButton_A}, {"B", HidNpadButton_B}, {"X", HidNpadButton_X}, {"Y", HidNpadButton_Y},
             {"L", HidNpadButton_L}, {"R", HidNpadButton_R}, {"+", HidNpadButton_Plus}, {"−", HidNpadButton_Minus},
             {"+ −", HidNpadButton_Plus | HidNpadButton_Minus}};
    (void)right;
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (!strcmp(b, t[i].b)) {
            return t[i].k;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{

    /* 4c: OpenGL en la ventana; si no se puede, el framebuffer de siempre
     * y el dibujo por software. Si el intento anterior cerró la app a medias
     * (gpu.txt sin "listo"), esta vez no se intenta: queda gpu_fallo.txt.
     * Para volver a probar: borrar gpu_fallo.txt o abrir con ZR apretado. */
    padConfigureInput(MANDOS, HidNpadStyleSet_NpadStandard);
    PadState pad0;
    padInitializeWithMask(&pad0, MANDOS_TODOS);
    for (int i = 0; i < 3; i++) {
        padUpdate(&pad0);
        svcSleepThread(10000000ULL);
    }
    bool forzar = (padGetButtons(&pad0) & HidNpadButton_ZR) != 0;
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/XboxNX", 0777);
    {
        /* v0.18.80: el JIT sin los xmm en registros ni la página del operando
         * anterior (como la v0.18.79), por si algo falla: crear jit_simple.txt */
        struct stat sj;
        if (stat("sdmc:/switch/XboxNX/jit_simple.txt", &sj) == 0) {
            setenv("CPU_SIN_XMM", "1", 1);
            setenv("CPU_SIN_PAGINA", "1", 1);
            setenv("CPU_SIN_VECINOS", "1", 1); /* v0.18.86: sin mirar el código que sigue al bloque */
        }
        /* v0.18.88: sin la memoria plana (fastmem): crear sin_fastmem.txt
         * (también la apaga jit_simple.txt) */
        if (stat("sdmc:/switch/XboxNX/sin_precompilar.txt", &sj) == 0) {
            gpu_set_precompile(false); /* v0.18.91: sin compilar los programas guardados por adelantado */
        }
        if (stat("sdmc:/switch/XboxNX/sin_juntar.txt", &sj) == 0) {
            gpu_set_merge(false); /* v0.18.90: sin juntar dibujos en el hilo de la GPU */
        }
        if (stat("sdmc:/switch/XboxNX/sin_fastmem.txt", &sj) == 0 ||
            stat("sdmc:/switch/XboxNX/jit_simple.txt", &sj) == 0) {
            setenv("VM_SIN_PLANA", "1", 1);
            setenv("CPU_SIN_FASTMEM", "1", 1);
        }
    }
#ifdef XBOXNX_VULKAN
    {
        /* v0.18.93: el OpenGL de mesa sobre Vulkan (zink sobre NVK), para
         * probar si va más rápido que el de nouveau: crear gl_zink.txt */
        struct stat sz;
        if (stat("sdmc:/switch/XboxNX/gl_zink.txt", &sz) == 0) {
            setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
            setenv("GALLIUM_DRIVER", "zink", 1);
        }
        /* v0.21.1: sin el hilo que mesa agrega por su cuenta. El juego ya se
         * dibuja en su propio hilo, y con los dos la 0.20.0 se cerró dentro de
         * glGenerateMipmap con una imagen de textura escrita sobre memoria ya
         * liberada. Para volver a tenerlo: crear gl_hilo_mesa.txt */
        if (stat("sdmc:/switch/XboxNX/gl_hilo_mesa.txt", &sz) != 0) {
            setenv("mesa_glthread", "false", 1);
        }
    }
#endif
    { /* v0.20.19: el de la sesión anterior, aparte: abrir la gráfica escribe uno nuevo */
        struct stat sv;
        if (stat(DIR_APP "vulkan.txt", &sv) == 0) {
            remove(DIR_APP "vulkan_anterior.txt");
            rename(DIR_APP "vulkan.txt", DIR_APP "vulkan_anterior.txt");
        }
    }
#ifdef XBOXNX_VULKAN
    /* v0.20.33: Vulkan y la pantalla directa vienen encendidos: la primera vez
     * con esta versión se crean los dos archivos (después manda el menú). Si la
     * vez pasada se cerró al iniciar la gráfica con Vulkan, esta vez OpenGL. */
    if (!opt_file("vulkan_de_serie.txt")) {
        opt_file_set("vulkan_de_serie.txt", true);
        opt_file_set("vulkan_render.txt", true);
        opt_file_set("vulkan_directo.txt", true);
    }
#endif
    bool probar = gpu_check_previous(forzar);
#ifdef XBOXNX_VULKAN
    if (!probar && opt_file("vulkan_render.txt")) {
        opt_file_set("vulkan_render.txt", false);
        remove(GPU_FALLO);
        snprintf(g_ui.last_crash, sizeof(g_ui.last_crash), TR("Vulkan se cerró al abrir. Esta vez se usa OpenGL, más lento. Para volver a probar: menú, Pantalla, Dibujar con."));
        probar = true;
    }
#endif
    if (probar) {
        g_gpu_log = fopen(GPU_LOG, "w");
        gpu_log = gpu_log_line;
        gpu_log_line("v" APP_VER);
    }
    /* La pantalla de la app siempre es el framebuffer (lo que ya funcionaba);
     * el GPU dibuja el juego por dentro, sin ventana, y se copia a la RAM. */
    fb_open();
    if (probar) {
        if (gpu_init(NULL)) {
            gpu_log_line("activa");
            /* etapa 5: el dibujo en su propio hilo (núcleo 2); para probar sin
             * él: crear sdmc:/switch/XboxNX/gpu_un_hilo.txt */
            struct stat sb;
            if (stat("sdmc:/switch/XboxNX/gpu_un_hilo.txt", &sb) == 0) {
                gpu_log_line("hilo propio: no (gpu_un_hilo.txt)");
            } else {
                gpu_log_line(gpu_thread_start() ? "hilo propio: sí" : "hilo propio: no se pudo");
            }
        }
        gpu_log_line(gpu_info());
    }
    {
        /* v0.18.93: ¿el driver Vulkan (NVK) funciona en esta Switch? Si la vez
         * anterior se cerró aquí, no se vuelve a probar (sin_vulkan.txt
         * también lo salta) */
        static const char *mark = "sdmc:/switch/XboxNX/vulkan_probando.txt";
        struct stat sv;
        if (stat("sdmc:/switch/XboxNX/sin_vulkan.txt", &sv) == 0) {
            vk_probe_skip("no probado (sin_vulkan.txt)");
        } else if (gpu_vulkan()) {
            vk_probe_skip("en uso (dibuja el juego)"); /* v0.20.0: ya se sabe que anda */
        } else if (stat(mark, &sv) == 0) {
            vk_probe_skip("no probado: la vez anterior la app se cerró probándolo (borra vulkan_probando.txt para volver a probar)");
        } else {
            FILE *mf = fopen(mark, "w");
            if (mf) {
                fclose(mf);
            }
            if (probar) {
                gpu_log_line("Vulkan: probando...");
            }
            vk_probe();
            remove(mark);
        }
        if (probar) {
            char vl[224];
            snprintf(vl, sizeof(vl), "Vulkan: %s", vk_probe_info());
            gpu_log_line(vl);
        }
    }
    gfx_target(g_shadow, UI_W, UI_H, UI_W);

    /* La fuente del sistema de la Switch. */
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        PlFontData font;
        if (R_SUCCEEDED(plGetSharedFontByType(&font, PlSharedFontType_Standard))) {
            gfx_font_init(font.address, font.size);
        }
    }

    padConfigureInput(MANDOS, HidNpadStyleSet_NpadStandard);
    PadState pad; /* los menús, con cualquiera */
    padInitializeWithMask(&pad, MANDOS_TODOS);
    mandos_inicia();
    hidInitializeTouchScreen();
    apu_set_threaded(true); /* el audio en el núcleo 1 */
    clocks_raise(); /* CPU 1785 MHz, memoria 1600, GPU de juego (al salir, como estaban) */
    sound_init(); /* 3h: el audio del Xbox por la Switch */
    ui_thread_start(); /* etapa 5: la pantalla en el núcleo 2 mientras se juega */
    ajustes_leer(); ui_tema(g_tema); mkdir(DIR_FONDOS, 0777); fondo_aplica(); /* el reloj y los cuadros que dejaste la última vez */
    imagen_aplicar();
    g_idioma_switch = idioma_del_xbox(idioma_switch());
    idioma_aplicar(); /* v0.20.72; y v0.18.84: idioma, región y pantalla */
    s32 prev_touches = 0;

    g_ui.version = APP_VER;
    g_ui.cards = g_cards;
    g_ui.probe = &g_probe;
    usb_abre(); /* v0.20.79: lo que esté puesto entra en la biblioteca en un par de segundos */
    scan_games();
    AppletType at = appletGetAppletType(); /* v0.20.33 */
    g_ui.album = at != AppletType_Application && at != AppletType_SystemApplication;
    char aviso_vk[sizeof(g_ui.last_crash)];
    snprintf(aviso_vk, sizeof(aviso_vk), "%s", g_ui.last_crash);
    if (crash_last(g_ui.last_crash, sizeof(g_ui.last_crash))) {
        remove("sdmc:/switch/XboxNX/cierre.txt.ant");
        rename("sdmc:/switch/XboxNX/cierre.txt", "sdmc:/switch/XboxNX/cierre.txt.ant");
    }
    cierre_anterior(); /* después de cierre.txt: si hubo, ese manda */
    if (aviso_vk[0]) {
        snprintf(g_ui.last_crash, sizeof(g_ui.last_crash), "%s", aviso_vk);
    }
    env_init(DIR_APP, APP_VER); /* v0.20.19: con github_token.txt, los registros de la vez anterior a tu GitHub */
    bool dirty = true;
    { /* v0.20.16: ¿hay una versión nueva en GitHub? En otro hilo; sin Internet, nada */
        struct stat sn;
        size_t al = argc > 0 && argv[0] ? strlen(argv[0]) : 0;
        bool propia = al > 9 && !strncmp(argv[0], "sdmc:/", 6) && !strcmp(argv[0] + al - 4, ".nro") && stat(argv[0], &sn) == 0;
#ifdef XBOXNX_VULKAN
        const char *asset = "XboxNX_vulkan.nro";
#else
        const char *asset = "XboxNX.nro";
#endif
        act_init(propia ? argv[0] : "sdmc:/switch/XboxNX/XboxNX_vulkan.nro", asset, APP_VER);
        if (stat("sdmc:/switch/XboxNX/sin_buscar_version.txt", &sn) != 0) {
            act_buscar();
        }
    }

    if (opt_file("sin_guardar_modelos.txt")) { /* v0.20.26: nv2a_sw.c, para probar */
        setenv("XBOXNX_FIJOS", "0", 1);
    }
    parches_on = !opt_file("sin_parches.txt"); /* v0.20.27: parches.c, para probar */

    unsigned usb_visto = 0; /* v0.20.79 */
    g_toco = armGetSystemTick(); /* v0.20.81 */
    u64 usb_t = 0;
    while (!g_salir && appletMainLoop()) {
        clocks_hold(); /* v0.22.9 */
        while (g_ui.usb_falta && usb_vuelta()) { /* otro hilo espera a la memoria USB: aquí, el aviso */
        }
        if (g_usb_dejar && g_ui.screen == UI_RUN) {
            g_usb_dejar = false;
            detener();
            dirty = true;
        }
        if (usb_visto != memusb_cambios()) {
            usb_visto = memusb_cambios();
            usb_t = armGetSystemTick();
        } else if (usb_t && g_ui.screen == UI_LIBRARY && !g_ui.menu && !g_ui.cafe_aviso && armTicksToNs(armGetSystemTick() - usb_t) > 700000000ull) {
            usb_t = 0; /* (al despertar se va y vuelve: un solo cambio) */
            usb_cambio();
            dirty = true;
        }
        reloj_tick();
        padUpdate(&pad);
        u64 k = padGetButtonsDown(&pad);
        bool playing = g_ui.screen == UI_RUN && g_ui.run_screen;
        { /* v0.20.26: la vibración; en el menú, en pausa o con el juego detenido, quieta */
            for (unsigned j = 0; j < MANDOS; j++) {
                uint16_t vg = 0, vc = 0;
                if (playing && !g_ui.menu && g_run.state == RUN_ACTIVE) {
                    nc_pad_rumble(j, &vg, &vc);
                }
                vibra_tick(j, g_vibra, vg, vc);
            }
        }
        u64 atajo = mandos_lee(playing && !g_ui.menu); /* v0.20.60 */

        /* toque: posición del dedo al apoyarlo */
        int tx = -1, ty = -1;
        HidTouchScreenState ts = {0};
        if (hidGetTouchScreenStates(&ts, 1)) {
            if (ts.count > 0 && prev_touches == 0) {
                tx = (int)ts.touches[0].x;
                ty = (int)ts.touches[0].y;
            }
            prev_touches = ts.count;
        }

        /* v0.20.22: + sale y − es de cada pantalla, pero los dos juntos abren
         * el menú (como en el juego): fuera de él valen al soltarlos */
        {
            const u64 pm = HidNpadButton_Plus | HidNpadButton_Minus;
            static u64 armed;
            if (playing || g_ui.menu) {
                armed = 0;
            } else {
                u64 held = padGetButtons(&pad) & pm, down = k & pm;
                bool right;
                const char *b = tx >= 0 ? ui_hint_at(tx, ty, &right) : NULL;
                armed |= down;
                k = (k & ~pm) | (armed & ~held);
                armed &= held;
                if (armed == pm) {
                    armed = 0;
                    k |= pm;
                }
                if (b) {
                    k |= hint_button(b, right);
                    tx = ty = -1; /* ya se usó */
                }
                if (g_ui.cafe_aviso && (k & pm)) { /* v0.20.63: cualquiera de los dos solo lo cierra */
                    k = HidNpadButton_B;
                }
                if ((k & pm) == pm && (g_ui.screen == UI_CAFE || g_ui.screen == UI_RECIBIR || g_ui.screen == UI_INSIGNIA || g_ui.screen == UI_MANDAR || g_ui.screen == UI_PARTIDAS)) {
                    k = 0; /* v0.20.30: mientras se pasan juegos, no */
                } else if ((k & pm) == pm) {
                    g_ui.menu = true;
                    g_ui.menu_row = 0;
                    menu_build(0);
                    dirty = true;
                    k = 0;
                    tx = ty = -1;
                } else if (k & HidNpadButton_Plus) {
                    break;
                }
            }
        }

        /* v0.20.22: puesta la versión nueva, XboxNX se vuelve a abrir solo
         * (un momento después, para que se lea) */
        if (act_instalada() && !playing) {
            static u64 t_put;
            if (!t_put) {
                t_put = armGetSystemTick();
                dirty = true;
            } else if (armTicksToNs(armGetSystemTick() - t_put) > 1500000000ull) {
                g_reopen = true;
                break;
            }
        }

        static unsigned act_seen; /* v0.20.16: la búsqueda o la descarga avanzó */
        if (act_seen != act_cambios() && (g_ui.screen == UI_LIBRARY || g_ui.screen == UI_VERSIONS)) {
            act_seen = act_cambios();
            dirty = true;
        }
        static unsigned env_seen; /* v0.20.19 */
        if (env_seen != env_cambios() && g_ui.screen == UI_LIBRARY) {
            env_seen = env_cambios();
            dirty = true;
        }

        if (k || tx >= 0 || (padGetButtons(&pad) & ~(u64)0)) { /* v0.20.81 */
            g_toco = armGetSystemTick();
        }
        dirty |= anima_toca();
        dirty |= cafe_toca(); /* v0.20.63 */
        if (g_ui.cafe_aviso || g_ui.screen == UI_CAFE) { /* el humito, a unos 20 cuadros por segundo */
            unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - g_cafe_t) / 1000000u);
            if (ms - g_ui.cafe_ms >= 50) {
                g_ui.cafe_ms = ms;
                dirty = true;
            }
        }
        if (g_ui.cafe_aviso) {
            if (k & (HidNpadButton_A | HidNpadButton_B)) {
                g_ui.cafe_aviso = false;
                if (k & HidNpadButton_A) {
                    ver_cafe();
                }
                dirty = true;
            }
            if (dirty) {
                presenta();
                dirty = false;
            }
            svcSleepThread(5000000ull);
            continue;
        }

        if (g_ui.menu && g_ui.screen != UI_RUN) { /* v0.20.22: configuración, sin un juego */
            if (k || tx >= 0) {
                menu_input(k, padGetButtons(&pad), tx, ty);
                dirty = true;
            } else if (dirty) {
                menu_build(0); /* la búsqueda de versiones o el envío avanzaron */
            }
            if (dirty) {
                presenta();
                dirty = false;
            }
            svcSleepThread(5000000ull);
            continue;
        }

        switch (g_ui.screen) {
        case UI_LIBRARY: {
            int n = g_ncards;
            int sel = g_ui.sel;
            if (g_tema && n > 0) { /* v0.20.80: la rueda; arriba y abajo, de cinco en cinco */
                sel += (k & HidNpadButton_AnyRight) ? 1 : (k & HidNpadButton_AnyLeft) ? -1 : 0;
                sel = sel < 0 ? n - 1 : sel >= n ? 0 : sel;
                sel += (k & HidNpadButton_AnyDown) ? 5 : (k & HidNpadButton_AnyUp) ? -5 : 0;
                sel = sel < 0 ? 0 : sel >= n ? n - 1 : sel;
                dirty |= rueda_gira(sel);
            } else if (n > 0) {
                if (k & HidNpadButton_AnyRight) {
                    sel = sel + 1 < n ? sel + 1 : sel;
                }
                if (k & HidNpadButton_AnyLeft) {
                    sel = sel > 0 ? sel - 1 : sel;
                }
                if (k & HidNpadButton_AnyDown) {
                    sel = sel + UI_COLS < n ? sel + UI_COLS : sel;
                }
                if (k & HidNpadButton_AnyUp) {
                    sel = sel - UI_COLS >= 0 ? sel - UI_COLS : sel;
                }
            }
            if (sel != g_ui.sel) {
                g_ui.sel = sel;
                keep_visible();
                dirty = true;
            }
            int hit = tx >= 0 ? ui_card_at(&g_ui, tx, ty) : -1;
            if (hit >= 0 && hit != g_ui.sel) {
                g_ui.sel = hit;
                dirty = true;
            } else if ((hit >= 0 || (k & HidNpadButton_A)) && n > 0) {
                jugar();
                dirty = true;
            } else if ((k & HidNpadButton_A) && n == 0) {
                pasar_juegos();
                dirty = true;
            } else if (k & HidNpadButton_Y) {
                scan_games();
                dirty = true;
            } else if (k & HidNpadButton_Minus) { /* v0.20.16 */
                ver_versiones();
                dirty = true;
            }
            break;
        }
        case UI_DETAIL: {
            if (k & (HidNpadButton_R | HidNpadButton_ZR)) {
                g_ui.page = (g_ui.page + 1) % UI_PAGES;
                g_ui.scroll = 0;
                dirty = true;
            }
            if (k & (HidNpadButton_L | HidNpadButton_ZL)) {
                g_ui.page = (g_ui.page + UI_PAGES - 1) % UI_PAGES;
                g_ui.scroll = 0;
                dirty = true;
            }
            int max = detail_items() - ui_detail_rows();
            if ((k & HidNpadButton_AnyDown) && g_ui.scroll < max) {
                g_ui.scroll++;
                dirty = true;
            }
            if ((k & HidNpadButton_AnyUp) && g_ui.scroll > 0) {
                g_ui.scroll--;
                dirty = true;
            }
            if ((k & HidNpadButton_A) && g_cards[g_ui.sel].ok) {
                jugar();
                dirty = true;
            } else if (k & HidNpadButton_B) {
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            }
            break;
        }
        case UI_MEMORY: {
            int max = (int)g_load.nimports - ui_memory_rows();
            if ((k & HidNpadButton_AnyDown) && g_ui.load_scroll < max) {
                g_ui.load_scroll++;
                dirty = true;
            }
            if ((k & HidNpadButton_AnyUp) && g_ui.load_scroll > 0) {
                g_ui.load_scroll--;
                dirty = true;
            }
            if (k & (HidNpadButton_R | HidNpadButton_ZR)) {
                g_ui.load_scroll = g_ui.load_scroll + ui_memory_rows() < max ? g_ui.load_scroll + ui_memory_rows()
                                                                              : (max > 0 ? max : 0);
                dirty = true;
            }
            if (k & (HidNpadButton_L | HidNpadButton_ZL)) {
                g_ui.load_scroll = g_ui.load_scroll > ui_memory_rows() ? g_ui.load_scroll - ui_memory_rows() : 0;
                dirty = true;
            }
            if (k & HidNpadButton_B) { /* v0.20.29: aquí solo se llega si no se pudo cargar */
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            }
            break;
        }
        case UI_RUN: {
            /* En la pantalla del Xbox los botones son del juego (menos − y +
             * juntos); en el registro, del emulador. */
            if (g_ui.menu) { /* v0.20.0: el juego espera */
                if (k || tx >= 0) {
                    menu_input(k, padGetButtons(&pad), tx, ty);
                    dirty = true;
                }
                if (g_ui.menu) {
                    if (!dirty) {
                        svcSleepThread(10000000ull);
                    }
                    break;
                }
                k = 0;
            } else if (g_ui.run_screen) {
                const u64 held = atajo; /* los de un solo control: el − de uno y el + de otro no abren el menú */
                if ((held & HidNpadButton_Minus) && (held & HidNpadButton_Plus) && g_run.state == RUN_ACTIVE) {
                    g_ui.menu = true;
                    g_ui.menu_row = 0;
                    menu_build(0);
                    k = 0;
                    dirty = true;
                    break;
                }
                /* v0.22.1: − y L3 (apretar el stick izquierdo): capturar el
                 * cuadro que sigue sin salir del juego */
                static bool cap_held;
                bool cap_now = g_l3r3 && (held & HidNpadButton_Minus) && (held & HidNpadButton_StickL);
                if (cap_now && !cap_held && g_run.state == RUN_ACTIVE) {
                    capture_start(false);
                }
                cap_held = cap_now;
                if (cap_now) {
                    /* el juego no los ve */
                } else if ((g_l3r3 && (held & HidNpadButton_StickL) && (held & HidNpadButton_StickR)) ||
                    /* v0.20.32: jugando, un toque sin querer no hace nada (se elige en el menú) */
                    (tx >= 0 && (g_toque || g_run.state != RUN_ACTIVE) && ui_run_touch(&g_ui, tx, ty))) {
                    g_ui.run_screen = false;
                    if (g_run.state == RUN_ACTIVE && diag_on()) {
                        diag_full(&g_run, "se salió de la pantalla del juego");
                        snprintf(g_ui.toast, sizeof(g_ui.toast), TR("Informe listo: switch/XboxNX/diagnostico.txt%s · X: volver"),
                                 env_enviar("L3 y R3: se salió de la pantalla del juego") ? TR(" (y va a tu GitHub)") : "");
                        /* v0.20.49: y lo que se estaba viendo (con Insignia no: ver más abajo) */
                        if (env_hay() && !g_ram_live) {
                            capture_start(true);
                        } else if (env_hay()) {
                            snprintf(g_ui.toast, sizeof(g_ui.toast), TR("Van los registros, sin imagen: con Insignia encendido lleva datos "
                                                                     "de tu cuenta (menú +, Red: apagarla) · X: volver"));
                        }
                    }
                    if (g_game.other && g_run.state == RUN_ACTIVE) {
                        /* v0.20.7: un actualizador que parece pegado: en qué está */
                        parada();
                        snprintf(g_ui.toast, sizeof(g_ui.toast), TR("En qué está el programa: switch/XboxNX (parada...txt) · X: volver"));
                    }
                    dirty = true;
                } else {
                    if (tx >= 0) {
                        dirty = true; /* los datos se mostraron u ocultaron */
                    }
                }
                k = 0;
            } else {
                if (k & HidNpadButton_X) {
                    g_ui.run_screen = true;
                    dirty = true;
                    k = 0;
                }
            }
            if (g_run.state == RUN_ACTIVE) {
                /* intérprete entre dibujos de la pantalla (dibujarla cuesta):
                 * ~60 ms viendo la del Xbox, ~150 ms en el registro */
                u64 budget = g_ui.run_screen ? 60000000ull : 150000000ull;
                u64 spent = run_guarded(budget);
                g_run.ns += spent;
                diag_tick(&g_run, armTicksToNs(armGetSystemTick()));
                if (g_run.relaunch) {
                    relaunch();
                } else if (g_run.state != RUN_ACTIVE) {
                    /* v0.20.5: paró solo: el motivo a la vista, y en parada.txt */
                    parada();
                    diag_full(&g_run, g_run.end);
                    env_enviar("el programa se detuvo solo"); /* v0.20.19 */
                    g_ui.run_screen = false;
                    snprintf(g_ui.toast, sizeof(g_ui.toast), TR("El programa se detuvo: el motivo quedó en switch/XboxNX (parada...txt)"));
                }
                int cs = hw_capture_state();
                if (g_mira && !g_run.mira) {
                    mira_termina();
                }
                if (cs != g_cap_seen && !(cs == 3 && g_mira)) { /* se manda todo junto */
                    g_cap_seen = cs;
                    /* v0.20.20: con Insignia no: la RAM lleva la identidad de la consola */
                    bool va = cs == 3 && !g_ram_live && env_captura(g_cap_path);
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "%s",
                             cs == 2 ? TR("Capturando un cuadro entero... (sigue corriendo, puede tardar)")
                             : va ? TR("Cuadro capturado, y va a tu GitHub (tarda un poco)")
                             : cs == 3 && g_ram_live && env_hay() ? TR("Guardado en la SD. No se envió: con Insignia encendido lleva datos de tu cuenta (menú +, Red)")
                             : cs == 3 ? TR("Cuadro capturado: cuadro.bin y cuadro_ram.bin, en la carpeta del volcado")
                             : cs < 0 ? TR("No se pudo capturar el cuadro") : TR("Esperando el próximo cuadro para capturarlo..."));
                }
                dirty = true;
                if (k & HidNpadButton_B) {
                    detener();
                }
            } else if (k & HidNpadButton_A) {
                jugar();
                dirty = true;
            } else if (k & HidNpadButton_B) {
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            }
            int rows = ui_run_rows();
            int max = (int)runner_log_len(&g_run) - rows;
            int cur = g_ui.run_scroll >= 0 ? g_ui.run_scroll : (max > 0 ? max : 0);
            if (k & (HidNpadButton_AnyUp | HidNpadButton_L | HidNpadButton_ZL)) {
                int step = (k & HidNpadButton_AnyUp) ? 1 : rows;
                g_ui.run_scroll = cur > step ? cur - step : 0;
                dirty = true;
            }
            if (k & (HidNpadButton_AnyDown | HidNpadButton_R | HidNpadButton_ZR)) {
                int step = (k & HidNpadButton_AnyDown) ? 1 : rows;
                g_ui.run_scroll = cur + step >= max ? -1 : cur + step;
                dirty = true;
            }
            break;
        }
        case UI_STAGES: {
            int max = ui_stage_count() - ui_stage_rows();
            if ((k & HidNpadButton_AnyDown) && g_ui.stage_scroll < max) {
                g_ui.stage_scroll++;
                dirty = true;
            }
            if ((k & HidNpadButton_AnyUp) && g_ui.stage_scroll > 0) {
                g_ui.stage_scroll--;
                dirty = true;
            }
            if (k & HidNpadButton_B) {
                g_ui.screen = (UiScreen)g_ui.stage_back;
                dirty = true;
            }
            break;
        }
        case UI_VERSIONS: {
            int n = act_cuantas(), rows = ui_versions_rows(), hit = tx >= 0 ? ui_version_at(&g_ui, tx, ty) : -1, sel = g_ui.ver_sel;
            bool baja = act_estado() == ACT_BAJANDO, ok = (k & HidNpadButton_A) != 0;
            if (hit >= 0) {
                ok = hit == sel; /* el primer toque elige */
                sel = hit;
            }
            if ((k & HidNpadButton_AnyDown) && sel + 1 < n) {
                sel++;
            }
            if ((k & HidNpadButton_AnyUp) && sel > 0) {
                sel--;
            }
            if (sel != g_ui.ver_sel && !baja) {
                g_ui.ver_sel = sel;
                g_ui.ver_ask = ok = false;
            }
            g_ui.ver_first = g_ui.ver_sel < g_ui.ver_first ? g_ui.ver_sel :
                             g_ui.ver_sel >= g_ui.ver_first + rows ? g_ui.ver_sel - rows + 1 : g_ui.ver_first;
            if (ok && !baja && n) {
                if (g_ui.ver_ask) {
                    g_ui.ver_ask = false;
                    act_instalar(g_ui.ver_sel);
                } else {
                    g_ui.ver_ask = true;
                }
            } else if ((k & HidNpadButton_Y) && !baja) {
                g_ui.ver_sel = g_ui.ver_first = 0;
                g_ui.ver_ask = false;
                act_buscar();
            } else if (k & HidNpadButton_B) {
                if (baja) {
                    act_parar();
                } else if (g_ui.ver_ask) {
                    g_ui.ver_ask = false;
                } else {
                    g_ui.screen = UI_LIBRARY;
                }
            }
            if (k || tx >= 0) {
                dirty = true;
            }
            break;
        }
        case UI_RECIBIR: { /* v0.20.30 */
            static u64 visto;
            u64 ya = armGetSystemTick();
            if (k & HidNpadButton_B) {
                pasar_juegos_fin();
                dirty = true;
            } else if ((k & HidNpadButton_A) && g_ui.ncards && g_ui.rec.ip[0]) { /* v0.20.38 */
                g_ui.screen = UI_MANDAR;
                g_ui.man_dir = false;
                g_ui.man_sel = g_ui.sel < g_ui.ncards ? g_ui.sel : 0;
                g_ui.man_first = 0;
                mandar_paso(0, -1, -1, &dirty);
                dirty = true;
            } else if (armTicksToNs(ya - visto) > 500000000ull) {
                visto = ya;
                recibir_info(&g_ui.rec);
                char foto[200];
                if (recibir_fondo(foto, sizeof(foto))) { /* v0.20.81: llegó una imagen: ya es el fondo */
                    snprintf(g_fondo_img, sizeof(g_fondo_img), "%s", foto);
                    g_fondo = FONDOS_MIOS;
                    fondo_aplica();
                    ajustes_guardar();
                }
                dirty = true;
            }
            break;
        }
        case UI_MANDAR:
            mandar_paso(k, tx, ty, &dirty);
            break;
        case UI_CAFE: { /* v0.20.63 */
            const int n = cafe_vias(), t = tx >= 0 ? ui_cafe_at(tx, ty) : -1;
            if (k & HidNpadButton_B) {
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            } else if (t >= 0 || (k & (HidNpadButton_A | HidNpadButton_AnyRight | HidNpadButton_AnyLeft))) {
                g_ui.cafe_sel = t >= 0 ? t : (g_ui.cafe_sel + (k & HidNpadButton_AnyLeft ? n - 1 : 1)) % n;
                dirty = true;
            }
            break;
        }
        case UI_PARTIDAS: { /* v0.20.53 */
            int hit = tx >= 0 ? ui_partida_at(tx, ty) : -1;
            int sel = k & HidNpadButton_AnyLeft ? 0 : k & HidNpadButton_AnyRight ? 1 : hit >= 0 ? hit : g_ui.part_sel;
            bool otra = sel != g_ui.part_sel;
            g_ui.part_sel = sel;
            dirty |= otra;
            if (k & HidNpadButton_B) {
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            } else if ((k & HidNpadButton_A) || (hit >= 0 && !otra)) {
                if (g_ui.part.con == (g_ui.part_sel == 1) || kernel_partidas_cambia(HDD_ROOT, g_game.xbe.title_id)) {
                    kernel_partidas_elegida(HDD_ROOT, g_game.xbe.title_id);
                    arrancar();
                }
                dirty = true;
            }
            break;
        }
        case UI_INSIGNIA: { /* v0.20.33 */
            static u64 visto;
            static unsigned datos;
            u64 ya = armGetSystemTick();
            if (k & HidNpadButton_B) {
                pasar_juegos_fin();
                dirty = true;
            } else if ((k & HidNpadButton_A) && g_ui.hay.eeprom == 1 && g_ui.hay.cuenta == 1 && g_ui.hay.claves == 1) {
                net_set_mode(NET_LIVE);
                ajustes_guardar();
                g_ui.insignia_on = true;
                dirty = true;
            } else if (armTicksToNs(ya - visto) > 500000000ull) {
                visto = ya;
                recibir_info(&g_ui.rec);
                if (datos != g_ui.rec.datos) {
                    datos = g_ui.rec.datos;
                    g_ui.hay = kernel_live_hay(HDD_ROOT);
                }
                dirty = true;
            }
            break;
        }
        case UI_PROBE:
            if (k & HidNpadButton_Minus) {
                g_ui.stage_back = UI_PROBE;
                g_ui.stage_scroll = ui_stage_count() - ui_stage_rows(); /* v0.20.64: por lo que falta */
                g_ui.screen = UI_STAGES;
                dirty = true;
                break;
            }
            if ((k & HidNpadButton_A) && !g_ui.exc_tried) {
                g_ui.exc_ok = probe_exception(&g_ui.exc_desc, &g_ui.exc_far);
                g_ui.exc_tried = true;
                dirty = true;
            }
            if (k & HidNpadButton_B) {
                g_ui.screen = UI_LIBRARY;
                dirty = true;
            }
            break;
        default:
            break;
        }

        if (dirty) {
            presenta();
            dirty = false;
        } else if (g_run.state != RUN_ACTIVE) {
            svcSleepThread(5000000ull); /* v0.20.22: quieto, sin gastar batería */
        }
    }

    /* etapa 5: los hilos que leen la RAM del Xbox terminan antes de liberarla
     * (si no, al salir con + uno de ellos leía memoria ya liberada: error) */
    if (g_run.state == RUN_ACTIVE && diag_on()) {
        crash_step("el informe del juego");
        diag_full(&g_run, "se cerró XboxNX con +");
    }
    crash_step("devolver la ventana");
    direct_off(); /* v0.20.0 */
    crash_step("parar la pantalla");
    ui_thread_stop();
    crash_step("parar el muestreo");
    sampler_stop();
    hd_exit(); /* v0.20.74 */
    crash_step("terminar el hilo del push buffer");
    hw_pfifo_exit(); /* v0.18.81: que no toque la RAM del Xbox ni la GPU, y que termine (si no: error al salir) */
    crash_step("dejar de recibir juegos");
    mandar_para();
    recibir_cierra(); /* v0.20.30: lo que iba llegando queda a medias, para seguir otro día */
    crash_step("parar el actualizador");
    env_exit();
    act_exit();
    crash_step("parar la red");
    net_exit();
    crash_step("parar el audio del Xbox");
    apu_exit();
    crash_step("escribir lo pendiente en la SD");
    kio_exit(); /* lo que falte escribir en la SD, y su hilo termina */
    crash_step("parar los hilos de ayuda");
    workers_exit();
    crash_step("parar el sonido");
    for (unsigned j = 0; j < MANDOS; j++) {
        vibra_tick(j, VIBRA_NO, 0, 0);
    }
    sound_exit();
    clocks_restore();
    /* la GPU, en orden y antes de soltar la RAM del Xbox (si no, el driver lo
     * hacía por su cuenta al terminar el programa, ya sin la RAM) */
    crash_step("cerrar la GPU");
    gpu_exit();
    static char g_end_copy[160]; /* v0.18.87: por qué terminó el juego, para la caja negra */
    snprintf(g_end_copy, sizeof(g_end_copy), "%s", g_run.end);
    crash_step("resumen al salir");
    if (g_run.k) {
        ui_resumen_exit(&g_run);
    }
    crash_step("soltar el JIT");
    cpu_free(&g_run.cpu);
    cpu_jit_exit();
    crash_step("soltar la RAM del Xbox");
    gpu_ram_suelta(0, VM_RAM_SIZE);
    vm_free(&g_vm);
    crash_step("cerrar el juego");
    usb_apunta();
    game_close(&g_game);
    for (int i = 0; i < g_ncards; i++) {
        ui_card_free(&g_cards[i]);
    }
    crash_step("soltar la memoria USB");
    memusb_cierra();
    crash_step("cerrar la pantalla");
    fb_close();
    plExit();
    sampler_mark_clean(g_end_copy); /* la caja negra: esta vez salió bien (la SD sigue montada hasta después de main) */
    /* v0.20.9: volver al menú homebrew también cuando se abrió con un acceso
     * directo (sin decir qué sigue, ese cierra todo). v0.20.12: se le dice al
     * cargador al final, con el montón revisado (salida.c). */
    {
        static const char *const menus[] = {"sdmc:/hbmenu.nro", "sdmc:/switch/hbmenu.nro", "sdmc:/switch/hbmenu/hbmenu.nro",
                                            "sdmc:/switch/sphaira/sphaira.nro", "sdmc:/switch/sphaira.nro"};
        struct stat sr;
        const char *next = g_reopen && stat(act_path(), &sr) == 0 ? act_path() : NULL; /* v0.20.22: la versión recién puesta */
        for (unsigned i = 0; !next && i < sizeof(menus) / sizeof(menus[0]); i++) {
            struct stat sm;
            next = stat(menus[i], &sm) == 0 ? menus[i] : NULL;
        }
        salida_next(next);
    }
    crash_step("después de main (libnx/Mesa al terminar)");
    return 0;
}
