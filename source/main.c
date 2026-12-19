/*
 * XboxNX — etapa 1: cargador, con interfaz gráfica.
 *
 * Biblioteca de juegos de sdmc:/xbox/ en tarjetas (con la imagen que trae
 * cada disco), detalle del juego y pruebas de hardware para la etapa 2.
 *
 * Basado en hakuX (https://github.com/rfandango/hakuX), GPL-3.0-or-later.
 */
#include <dirent.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <switch.h>

#include "game.h"
#include "gfx.h"
#include "kernel.h"
#include "loader.h"
#include "runner.h"
#include "dump.h"
#include "probe.h"
#include "crash.h"
#include "clocks.h"
#include "sound.h"
#include "sampler.h"
#include "gpu.h"
#include "vkprobe.h"
#include "hw.h"
#include "ui.h"
#include "usb/usb.h"
#include "prof.h"
#include "workers.h"
#include "apu/apu.h"
#include <time.h>

#define APP_VER   "0.18.96"
#define GAMES_DIR "sdmc:/xbox"
#define MAX_GAMES 128

static uint32_t g_shadow[UI_W * UI_H];
static Framebuffer g_fb;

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

static void load_into_memory(void);

/* Etapa 2c: memoria limpia y el hilo de arranque en el intérprete. */
/* El tiempo virtual por instrucción (Y en el registro): 2 ns es un
 * Pentium III de 733 MHz; más, y el juego avanza más por cada instrucción
 * (sus esperas activas terminan antes) aunque crea tener una CPU lenta. */
static unsigned g_nspi = 8; /* 8 ns: con lo que el juego corre más rápido (Y lo cambia; se guarda) */

/* Los ajustes que se recuerdan entre arranques (sdmc:/switch/XboxNX/ajustes.txt). */
#define AJUSTES "sdmc:/switch/XboxNX/ajustes.txt"

static bool g_pfifo_want = true; /* v0.18.79: el push buffer en su hilo (ajustes) */
/* v0.18.84: idioma y región de la consola, y la pantalla a 16:9 (ajustes) */
static unsigned g_lang = 5, g_region;
static bool g_wide;
/* v0.18.89 (de la 0.18.86.4): la imagen del juego */
static int g_brillo, g_contraste = 100, g_saturacion = 100, g_gamma = 100;

static void imagen_aplicar(void) { gfx_set_adjust(g_brillo, g_contraste, g_saturacion, g_gamma); }

static void console_apply(void)
{
    kernel_set_console(g_lang, g_region, g_wide);
    snprintf(g_ui.console, sizeof(g_ui.console), "Idioma: %s · Región: %s · %s", kernel_language_name(g_lang),
             kernel_region_name(g_region), g_wide ? "16:9" : "4:3");
    g_ui.wide = g_wide;
}

static void ajustes_guardar(void)
{
    g_pfifo_want = hw_pfifo_wanted();
    FILE *f = fopen(AJUSTES, "w");
    if (f) {
        fprintf(f, "ajustes=3\nreloj=%u\ncuadros=%u\nnucleo_push=%d\nidioma=%u\nregion=%u\nancha=%d\n", g_nspi,
                hw_frameskip(), g_pfifo_want ? 1 : 0, g_lang, g_region, g_wide ? 1 : 0);
        fprintf(f, "brillo=%d\ncontraste=%d\nsaturacion=%d\ngamma=%d\n", g_brillo, g_contraste, g_saturacion, g_gamma);
        fclose(f);
    }
}

static void ajustes_leer(void)
{
    FILE *f = fopen(AJUSTES, "r");
    if (!f) {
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
            g_nspi = v;
        } else if (v2 && sscanf(line, "cuadros=%u", &v) == 1 && v >= 1 && v <= 6) {
            hw_set_frameskip(v);
        } else if (v2 && sscanf(line, "nucleo_push=%u", &v) == 1) {
            g_pfifo_want = v != 0;
            hw_pfifo_set(g_pfifo_want);
        } else if (sscanf(line, "idioma=%u", &v) == 1 && v >= 1 && v <= 9) {
            g_lang = v;
        } else if (sscanf(line, "region=%u", &v) == 1 && (v == 0 || v == 1 || v == 2 || v == 4)) {
            g_region = v;
        } else if (sscanf(line, "ancha=%u", &v) == 1) {
            g_wide = v != 0;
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

/* El intérprete por budget ns. Si XboxNX falla (un acceso inválido en este
 * hilo o en un ayudante), el juego se detiene con el informe en pantalla en
 * vez de cerrarse la app. */
static u64 run_guarded(u64 budget)
{
    static jmp_buf jb;
    static int depth;
    static u64 t0;
    depth = prof_depth();
    t0 = armGetSystemTick();
    g_crash.valid = false;
    if (setjmp(jb) == 0) {
        crash_guard_push(&jb, false);
        u64 spent;
        do {
            runner_slice(&g_run, 100000);
            spent = armTicksToNs(armGetSystemTick() - t0);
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

static void start_run(void)
{
    load_into_memory();
    if (!g_load.ok) {
        return; /* se queda en la pantalla de memoria con el error */
    }
    g_kernel.ns_per_instr = g_nspi;
    runner_boot(&g_run, &g_vm, &g_kernel, &g_load);
    sampler_set_status(estado_linea);
    sampler_start(&g_run.cpu.jit_cur, &g_vm, APP_VER); /* etapa 5: perfil.txt y caja_negra.txt */
    crash_set_eip(&g_run.cpu.eip);
    g_ui.run = &g_run;
    g_ui.run_scroll = -1;
    g_ui.screen = UI_RUN;
}

/* Etapa 2a: memoria del Xbox limpia, kernel y el juego cargado. */
static void load_into_memory(void)
{
    g_ui.screen = UI_LOADING;
    g_ui.load_total = 0;
    g_ui.load_name = "Cargando en la memoria del Xbox...";
    present();
    hw_pfifo_detach(); /* v0.18.79: el hilo del push buffer suelta el juego anterior (antes de soltar su RAM) */
    vm_free(&g_vm);
    memset(&g_load, 0, sizeof(g_load));
    u64 t0 = armGetSystemTick();
    gpu_reset(); /* lo de la ejecución anterior ya no vale */
    if (!vm_init(&g_vm)) {
        snprintf(g_load.error, sizeof(g_load.error), "No hay RAM para los 64 MB del Xbox");
    } else if ((gpu_set_ram(g_vm.ram, VM_RAM_SIZE), crash_set_flat(g_vm.flat), !kernel_init(&g_kernel, &g_vm))) {
        snprintf(g_load.error, sizeof(g_load.error), "No se pudo preparar el área del kernel");
    } else {
        /* D: es la ISO; el disco duro del Xbox, carpetas en la SD */
        kio_set_media(&g_kernel, &g_game.disc, "sdmc:/switch/XboxNX/hdd");
        loader_load(&g_vm, &g_kernel, &g_game, &g_load);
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
        snprintf(g_ui.last_crash, sizeof(g_ui.last_crash), "La vez anterior se cerró sin aviso%s · último: %.150s",
                 atm ? " (informe de Atmosphère en cierre_atmosphere.txt)" : "", last);
    }
}

/* Dibujar la pantalla y mandarla a la Switch. */
static void present_body(void)
{
    u64 t0 = armGetSystemTick();
    {
        /* etapa 5: se dibuja directo en el búfer de libnx (antes en una copia
         * aparte y luego 3,7 MB más de memcpy por dibujo, por la caché L2 que
         * el núcleo 2 comparte con el juego) */
        u32 stride;
        u8 *dst = framebufferBegin(&g_fb, &stride);
        if (dst) {
            gfx_target((uint32_t *)(void *)dst, UI_W, UI_H, (int)(stride / 4));
        } else {
            gfx_target(g_shadow, UI_W, UI_H, UI_W);
        }
        ui_draw(&g_ui);
        framebufferEnd(&g_fb);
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

static void present(void)
{
    static unsigned last_flips;
    static u64 last_t;
    bool async = g_ui_thr_ok && g_ui.screen == UI_RUN && g_ui.run_screen;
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
    qsort(g_cards, (size_t)g_ncards, sizeof(g_cards[0]), cmp_cards);
    g_ui.load_name = NULL;
    g_ui.ncards = g_ncards;
    g_ui.sel = 0;
    g_ui.first_row = 0;
    g_ui.screen = UI_LIBRARY;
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
    snprintf(path, sizeof(path), GAMES_DIR "/%s", g_cards[g_ui.sel].file);
    game_close(&g_game);
    game_open(&g_game, path);
    g_ui.game = &g_game;
    g_ui.page = 0;
    g_ui.scroll = 0;
    g_ui.screen = UI_DETAIL;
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

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* 4c: OpenGL en la ventana; si no se puede, el framebuffer de siempre
     * y el dibujo por software. Si el intento anterior cerró la app a medias
     * (gpu.txt sin "listo"), esta vez no se intenta: queda gpu_fallo.txt.
     * Para volver a probar: borrar gpu_fallo.txt o abrir con ZR apretado. */
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad0;
    padInitializeDefault(&pad0);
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
    }
#endif
    bool probar = gpu_check_previous(forzar);
    if (probar) {
        g_gpu_log = fopen(GPU_LOG, "w");
        gpu_log = gpu_log_line;
        gpu_log_line("v" APP_VER);
    }
    /* La pantalla de la app siempre es el framebuffer (lo que ya funcionaba);
     * el GPU dibuja el juego por dentro, sin ventana, y se copia a la RAM. */
    framebufferCreate(&g_fb, nwindowGetDefault(), UI_W, UI_H, PIXEL_FORMAT_RGBA_8888, 2);
    framebufferMakeLinear(&g_fb);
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

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();
    apu_set_threaded(true); /* el audio en el núcleo 1 */
    clocks_raise(); /* CPU 1785 MHz, memoria 1600, GPU de juego (al salir, como estaban) */
    sound_init(); /* 3h: el audio del Xbox por la Switch */
    ui_thread_start(); /* etapa 5: la pantalla en el núcleo 2 mientras se juega */
    ajustes_leer(); /* el reloj y los cuadros que dejaste la última vez */
    imagen_aplicar();
    console_apply(); /* v0.18.84: idioma, región y pantalla */
    s32 prev_touches = 0;

    g_ui.version = APP_VER;
    g_ui.cards = g_cards;
    g_ui.probe = &g_probe;
    scan_games();
    if (crash_last(g_ui.last_crash, sizeof(g_ui.last_crash))) {
        remove("sdmc:/switch/XboxNX/cierre.txt.ant");
        rename("sdmc:/switch/XboxNX/cierre.txt", "sdmc:/switch/XboxNX/cierre.txt.ant");
    }
    cierre_anterior(); /* después de cierre.txt: si hubo, ese manda */
    bool dirty = true;

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 k = padGetButtonsDown(&pad);
        bool playing = g_ui.screen == UI_RUN && g_ui.run_screen;
        if ((k & HidNpadButton_Plus) && !playing) {
            break;
        }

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

        switch (g_ui.screen) {
        case UI_LIBRARY: {
            int n = g_ncards;
            int sel = g_ui.sel;
            if (n > 0) {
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
                open_detail();
                dirty = true;
            } else if (k & HidNpadButton_Y) {
                scan_games();
                dirty = true;
            } else if (k & (HidNpadButton_R | HidNpadButton_L | HidNpadButton_ZR)) {
                /* v0.18.84: R idioma, L región, ZR pantalla 4:3 / 16:9 (se recuerdan;
                 * el juego los lee al arrancar) */
                if (k & HidNpadButton_R) {
                    g_lang = g_lang >= 9 ? 1 : g_lang + 1;
                }
                if (k & HidNpadButton_L) {
                    g_region = g_region == 0 ? 1 : g_region == 1 ? 2 : g_region == 2 ? 4 : 0;
                }
                if (k & HidNpadButton_ZR) {
                    g_wide = !g_wide;
                }
                console_apply();
                ajustes_guardar();
                dirty = true;
            } else if (k & HidNpadButton_Minus) {
                g_ui.stage_back = UI_LIBRARY;
                g_ui.screen = UI_STAGES;
                dirty = true;
            } else if (k & HidNpadButton_X) {
                if (!g_probe_done) {
                    probe_run(&g_probe);
                    g_probe_done = true;
                }
                g_ui.screen = UI_PROBE;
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
            if ((k & HidNpadButton_Y) && g_cards[g_ui.sel].ok) {
                load_into_memory();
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
            if ((k & HidNpadButton_A) && g_load.ok) {
                start_run();
                dirty = true;
            } else if (k & HidNpadButton_B) {
                g_ui.screen = UI_DETAIL;
                dirty = true;
            }
            break;
        }
        case UI_RUN: {
            /* En la pantalla del Xbox los botones son del juego (L3 + R3
             * juntos vuelven al registro); en el registro, del emulador. */
            if (g_ui.run_screen) {
                u64 held = padGetButtons(&pad);
                NcPadState ps = {0};
                if (((held & HidNpadButton_StickL) && (held & HidNpadButton_StickR)) ||
                    (tx >= 0 && ui_run_touch(&g_ui, tx, ty))) {
                    g_ui.run_screen = false;
                    dirty = true;
                } else {
                    if (tx >= 0) {
                        dirty = true; /* los datos se mostraron u ocultaron */
                    }
                    pad_to_xbox(&pad, held, &ps);
                }
                nc_pad_set(0, &ps);
                k = 0;
            } else {
                NcPadState none = {0};
                nc_pad_set(0, &none);
                if (k & HidNpadButton_X) {
                    g_ui.run_screen = true;
                    dirty = true;
                    k = 0;
                }
                if (k & HidNpadButton_Minus) {
                    /* volcado para depurar: RAM, páginas, hilos, llamadas, default.xbe */
                    /* v0.18.89 (de la 0.18.86.4): cada uno en volcados/<juego>_<TitleID>_<n> */
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "Guardando volcado de %s...",
                             g_game.xbe_rc == XBE_OK && g_game.xbe.title_name[0] ? g_game.xbe.title_name : "(sin nombre)");
                    present();
                    hw_pfifo_hold(true); /* v0.18.79: el hilo del push buffer, quieto mientras tanto */
                    gpu_flush_all(); /* lo que está en la GPU, a la RAM */
                    static char vdir[256];
                    bool vok = dump_game(&g_run, &g_game, g_cards[g_ui.sel].file, "sdmc:/switch/XboxNX/volcados", vdir,
                                         sizeof(vdir), g_ui.toast, sizeof(g_ui.toast));
                    /* y el cuadro siguiente entero, para repetirlo en la PC */
                    hw_capture_arm(vok || vdir[0] ? vdir : "sdmc:/switch/XboxNX/volcado");
                    hw_pfifo_hold(false);
                    g_cap_seen = 1;
                    dirty = true;
                }
                u64 held_lr = padGetButtons(&pad);
                if ((held_lr & (HidNpadButton_L | HidNpadButton_R)) &&
                    (k & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight | HidNpadButton_AnyUp | HidNpadButton_AnyDown))) {
                    /* v0.18.89 (de la 0.18.86.4): L + flechas contraste (←/→) y
                     * brillo (↑/↓); R + ←/→ saturación, R + ↑/↓ gamma */
                    int dx = (k & HidNpadButton_AnyRight) ? 1 : (k & HidNpadButton_AnyLeft) ? -1 : 0;
                    int dy = (k & HidNpadButton_AnyUp) ? 1 : (k & HidNpadButton_AnyDown) ? -1 : 0;
                    if (held_lr & HidNpadButton_L) {
                        g_contraste += dx * 10;
                        g_brillo += dy * 5;
                    } else {
                        g_saturacion += dx * 10;
                        g_gamma += dy * 10;
                    }
                    g_brillo = g_brillo < -50 ? -50 : g_brillo > 50 ? 50 : g_brillo;
                    g_contraste = g_contraste < 50 ? 50 : g_contraste > 200 ? 200 : g_contraste;
                    g_saturacion = g_saturacion < 0 ? 0 : g_saturacion > 200 ? 200 : g_saturacion;
                    g_gamma = g_gamma < 50 ? 50 : g_gamma > 200 ? 200 : g_gamma;
                    imagen_aplicar();
                    ajustes_guardar();
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "Imagen · B%+d C%d%% S%d%% G%d%%", g_brillo, g_contraste,
                             g_saturacion, g_gamma);
                    dirty = true;
                    k &= ~(u64)(HidNpadButton_AnyLeft | HidNpadButton_AnyRight | HidNpadButton_AnyUp | HidNpadButton_AnyDown);
                }
                if (k & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) { /* saltar cuadros: dibujar 1 de cada n */
                    unsigned n = hw_frameskip();
                    n = (k & HidNpadButton_AnyRight) ? (n >= 6 ? 6 : n + 1) : (n <= 1 ? 1 : n - 1);
                    hw_set_frameskip(n);
                    ajustes_guardar();
                    if (n == 1) {
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "Dibujar todos los cuadros (más lento)");
                    } else {
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "Saltar hasta %u cuadros seguidos si la GPU va atrasada", n - 1);
                    }
                    dirty = true;
                }
                if (k & HidNpadButton_StickR) { /* R3: JIT sí/no (para saber si un fallo es del JIT) */
                    g_run.cpu.jit_hot = g_run.cpu.jit_hot ? 0 : 4;
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "JIT %s", g_run.cpu.jit_hot ? "activado" : "apagado (más lento)");
                    dirty = true;
                }
                if (k & HidNpadButton_StickL) { /* L3: dibujo por GPU (4c) o por software */
                    if (!gpu_ready()) {
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "Sin GPU: %s", gpu_info());
                    } else if (gpu_enabled()) {
                        hw_pfifo_hold(true);
                        gpu_flush_all();
                        gpu_enable(false);
                        hw_pfifo_hold(false);
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "Dibujo por software (CPU)");
                    } else {
                        hw_pfifo_hold(true);
                        gpu_reset();
                        gpu_enable(true);
                        hw_pfifo_hold(false);
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "Dibujo por GPU (etapa 4c)");
                    }
                    dirty = true;
                }
                {
                    u64 held = padGetButtons(&pad);
                    if ((k & (HidNpadButton_ZL | HidNpadButton_ZR)) && (held & HidNpadButton_ZL) && (held & HidNpadButton_ZR)) {
                        /* v0.18.79: ZL + ZR: el push buffer en su hilo sí/no */
                        hw_pfifo_set(!hw_pfifo_wanted());
                        ajustes_guardar();
                        snprintf(g_ui.toast, sizeof(g_ui.toast), "%s",
                                 hw_pfifo_wanted() ? "Push buffer en su propio núcleo (más rápido)"
                                               : "Push buffer en el hilo del juego (como antes)");
                        dirty = true;
                        k &= ~(u64)(HidNpadButton_ZL | HidNpadButton_ZR);
                    }
                }
                if (k & HidNpadButton_Y) {
                    g_nspi = g_nspi >= 8 ? 1 : g_nspi * 2;
                    g_kernel.ns_per_instr = g_nspi;
                    ajustes_guardar(); /* para la próxima vez */
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "Reloj %u ns (se recuerda)", g_nspi);
                    dirty = true;
                }
            }
            if (g_run.state == RUN_ACTIVE) {
                /* intérprete entre dibujos de la pantalla (dibujarla cuesta):
                 * ~60 ms viendo la del Xbox, ~150 ms en el registro */
                u64 budget = g_ui.run_screen ? 60000000ull : 150000000ull;
                u64 spent = run_guarded(budget);
                g_run.ns += spent;
                int cs = hw_capture_state();
                if (cs != g_cap_seen) {
                    g_cap_seen = cs;
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "%s",
                             cs == 2 ? "Capturando un cuadro entero... (sigue corriendo, puede tardar)"
                             : cs == 3 ? "Cuadro capturado: cuadro.bin y cuadro_ram.bin, en la carpeta del volcado"
                             : cs < 0 ? "No se pudo capturar el cuadro" : "Esperando el próximo cuadro para capturarlo...");
                }
                dirty = true;
                if (k & HidNpadButton_A) { /* 3h: sonido sí/no */
                    sound_set_on(!sound_on());
                    snprintf(g_ui.toast, sizeof(g_ui.toast), "Sonido %s", sound_on() ? "encendido" : "apagado");
                }
                if (k & HidNpadButton_B) {
                    g_run.state = RUN_CPU_STOP;
                    snprintf(g_run.end, sizeof(g_run.end), "Detenido por ti");
                }
            } else if (k & HidNpadButton_A) {
                start_run();
                dirty = true;
            } else if (k & HidNpadButton_B) {
                g_ui.screen = UI_MEMORY;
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
        case UI_PROBE:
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
            present();
            dirty = false;
        }
    }

    /* etapa 5: los hilos que leen la RAM del Xbox terminan antes de liberarla
     * (si no, al salir con + uno de ellos leía memoria ya liberada: error) */
    crash_step("parar la pantalla");
    ui_thread_stop();
    crash_step("parar el muestreo");
    sampler_stop();
    crash_step("terminar el hilo del push buffer");
    hw_pfifo_exit(); /* v0.18.81: que no toque la RAM del Xbox ni la GPU, y que termine (si no: error al salir) */
    crash_step("parar el audio del Xbox");
    apu_exit();
    crash_step("escribir lo pendiente en la SD");
    kio_exit(); /* lo que falte escribir en la SD, y su hilo termina */
    crash_step("parar los hilos de ayuda");
    workers_exit();
    crash_step("parar el sonido");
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
    vm_free(&g_vm);
    crash_step("cerrar el juego");
    game_close(&g_game);
    for (int i = 0; i < g_ncards; i++) {
        ui_card_free(&g_cards[i]);
    }
    crash_step("cerrar la pantalla");
    framebufferClose(&g_fb);
    plExit();
    sampler_mark_clean(g_end_copy); /* la caja negra: esta vez salió bien (la SD sigue montada hasta después de main) */
    crash_step("después de main (libnx/Mesa al terminar)");
    return 0;
}
