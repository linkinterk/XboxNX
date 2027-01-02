/*
 * XboxNX — vistas previas de las pantallas en la PC (PNG).
 * Uso: preview fuente.ttf prueba.iso carpeta_salida
 * Usa juegos de ejemplo inventados y la ISO de prueba de tests/mkxiso.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../source/idioma.h"
#include "../source/gfx.h"
#include "../source/fondo.h"
#include "../source/ui.h"
#include "../source/hw.h"
#include "../source/actualizar.h"
#include "../source/enviar.h"
#include "../source/cafe.h"
#include <unistd.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

static uint32_t fb[UI_W * UI_H];

static void save(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.png", dir, name);
    stbi_write_png(path, UI_W, UI_H, 4, fb, UI_W * 4);
    printf("%s\n", path);
}

/* Imagen inventada: degradado con un círculo, para ver cómo queda una carátula. */
static void fake_icon(XImage *im, int seed)
{
    im->w = im->h = 128;
    im->px = malloc(128 * 128 * 4);
    for (int y = 0; y < 128; y++) {
        for (int x = 0; x < 128; x++) {
            uint8_t *p = im->px + (y * 128 + x) * 4;
            int dx = x - 64, dy = y - 70, d = dx * dx + dy * dy;
            int ring = d < 40 * 40 && d > 28 * 28;
            p[0] = (uint8_t)(ring ? 240 : (seed * 70 + x) % 256 / 2);
            p[1] = (uint8_t)(ring ? 240 : (seed * 30 + y) % 256 / 2 + 40);
            p[2] = (uint8_t)(ring ? 240 : (seed * 110 + x + y) % 256 / 2 + 60);
            p[3] = 255;
        }
    }
}

static unsigned char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(*len);
    if (fread(b, 1, *len, f) != *len) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

static Game g_game;

#ifndef PREVIEW_VER
#define PREVIEW_VER "0.20.81" /* la del Makefile: -DPREVIEW_VER */
#endif

/* Una sección del menú: {nombre, valor, "" si se puede cambiar y "-" si no}; como menu_build de main.c */
static void seccion(UiState *s, int tab, int row, const char *const (*m)[3], int n, const char *nota)
{
    s->menu = true, s->menu_tab = tab, s->menu_row = row, s->menu_n = n;
    for (int i = 0; i < n; i++) {
        snprintf(s->menu_rows[i].label, sizeof(s->menu_rows[i].label), "%s", m[i][0]);
        snprintf(s->menu_rows[i].value, sizeof(s->menu_rows[i].value), "%s", m[i][1]);
        s->menu_rows[i].on = m[i][2][0] != '-';
        s->menu_rows[i].action = m[i][2][0] == '!';
    }
    snprintf(s->menu_note, sizeof(s->menu_note), "%s", nota);
    ui_draw(s);
}

/* v0.20.72: PREVIEW_IDIOMA=1..5 (idioma.h); con PREVIEW_FALTA, lo que quedó sin traducir va a stderr */
static const char *(*g_tr)(const char *);
static const char *mira(const char *t)
{
    const char *r = g_tr(t);
    if (r == t) {
        fprintf(stderr, "FALTA %s\n", t);
    }
    return r;
}

int main(int argc, char **argv)
{
    if (getenv("PREVIEW_IDIOMA")) {
        idioma_poner(atoi(getenv("PREVIEW_IDIOMA")));
        if (getenv("PREVIEW_FALTA") && g_traduce) {
            g_tr = g_traduce, g_traduce = mira;
        }
    }
    if (argc < 4) {
        return 2;
    }
    size_t flen;
    unsigned char *ttf = read_file(argv[1], &flen);
    if (!ttf || !gfx_font_init(ttf, flen)) {
        fprintf(stderr, "fuente?\n");
        return 1;
    }
    gfx_target(fb, UI_W, UI_H, UI_W);

    static UiCard cards[5];
    const char *titles[] = {"Juego de Prueba", "Aventura Espacial", "Carreras Extremas 3", "Liga de Futbol 2005",
                            "Un juego con un nombre larguisimo que no cabe en la tarjeta"};
    for (int i = 0; i < 5; i++) {
        UiCard *c = &cards[i];
        snprintf(c->file, sizeof(c->file), "%s.iso", titles[i]);
        snprintf(c->title, sizeof(c->title), "%s", titles[i]);
        c->title_id = 0x58580001u + (uint32_t)i;
        c->region = i % 2 ? 1 : 5;
        c->version = (uint32_t)i + 1;
        c->size = (unsigned long long)(i + 2) * 1100 * 1024 * 1024;
        c->kind = i == 2 ? "Disco completo XGD2" : "XISO";
        c->ok = i != 3;
        if (!c->ok) {
            snprintf(c->error, sizeof(c->error), "La imagen no tiene default.xbe");
        }
        if (i != 1 && i != 3) {
            fake_icon(&c->icon, i);
        }
        if (i == 1 || i == 2) { /* v0.20.79 */
            snprintf(c->dir, sizeof(c->dir), "ums0:/juegos");
        }
    }

    UiState s = {0};
    s.fondo = FONDO_ONDAS; /* v0.20.81 */
    s.version = PREVIEW_VER;
    snprintf(s.console, sizeof(s.console), "Idioma: Español · Región: la del juego · 16:9");
    s.cards = cards;

    s.screen = UI_LOADING;
    s.load_done = 2;
    s.load_total = 5;
    s.load_name = "Carreras Extremas 3.iso";
    ui_draw(&s);
    save(argv[3], "1_cargando");

    if (getenv("ACTUALIZAR")) { /* v0.20.16: con la lista de verdad, de Internet */
        act_init("/tmp/nada.nro", "XboxNX_vulkan.nro", PREVIEW_VER);
        s.version = PREVIEW_VER;
        act_buscar();
        while (act_estado() == ACT_BUSCANDO) usleep(20000);
        s.screen = UI_VERSIONS;
        ui_draw(&s);
        save(argv[3], "20_versiones");
        s.ver_sel = 3, s.ver_ask = true;
        ui_draw(&s);
        save(argv[3], "21_versiones_pregunta");
    }
    { /* v0.20.30: pasar juegos */
        RecInfo *r = &s.rec;
        s.screen = UI_RECIBIR;
        ui_draw(&s);
        save(argv[3], "22_pasar_sin_red");
        snprintf(r->ip, sizeof(r->ip), "192.168.1.7");
        r->libre = 61203283968ull;
        ui_draw(&s);
        save(argv[3], "23_pasar");
        r->n = 5;
        r->item[0] = (RecItem){.nombre = "Conker - Live & Reloaded.iso", .total = 7825162240ull, .hecho = 2310000000ull, .mbs = 17.4};
        r->item[1] = (RecItem){.nombre = "Un juego con un nombre bastante largo (USA) (En,Fr,Es) (v1.01) Rev 2.iso", .hecho = 910000000ull, .mbs = 11.2};
        r->item[2] = (RecItem){.nombre = "Halo 2.iso", .total = 4697620480ull, .hecho = 4697620480ull, .estado = REC_LISTO};
        r->item[3] = (RecItem){.nombre = "Juego cortado.iso", .total = 3000000000ull, .hecho = 1200000000ull, .estado = REC_CORTADO};
        r->item[4] = (RecItem){.nombre = "Otro.iso", .total = 3000000000ull, .hecho = 1200000000ull, .estado = REC_MAL, .nota = "La tarjeta SD está llena"};
        ui_draw(&s);
        save(argv[3], "24_pasando");
        s.screen = UI_MANDAR; /* v0.20.38 */
        s.ncards = 5;
        snprintf(r->nombre, sizeof(r->nombre), "Switch de Ana");
        ui_draw(&s);
        save(argv[3], "29_mandar_buscando");
        r->notras = 2;
        r->otra[0] = (RecOtra){"192.168.1.23", "La Switch de mi hermano", "0.20.38", 8080};
        r->otra[1] = (RecOtra){"192.168.1.31", "Switch Lite", "0.20.38", 8080};
        snprintf(s.man_ip, sizeof(s.man_ip), "192.168.1.23");
        snprintf(s.man_mano, sizeof(s.man_mano), "192.168.1.50");
        s.man_sel = 1;
        ui_draw(&s);
        save(argv[3], "30_mandar");
        s.man = (ManInfo){MAN_YENDO, "Conker - Live & Reloaded.iso", 7825162240ull, 2310000000ull, 21.4, ""};
        ui_draw(&s);
        save(argv[3], "31_mandando");
        s.man_dir = true, s.man_num = 23, s.man.estado = MAN_NADA;
        ui_draw(&s);
        save(argv[3], "32_mandar_direccion");
        s.man_dir = false;
        s.screen = UI_RECIBIR, r->n = 0;
        ui_draw(&s);
        save(argv[3], "33_pasar_y_otra");
        s.ncards = 0;
        s.ncards = 5, s.sel = 0, s.screen = UI_PARTIDAS; /* v0.20.53 */
        s.part = (Partidas){.preguntar = true, .de_ahora = 1798324620, .de_otra = 1798341180};
        ui_draw(&s);
        save(argv[3], "34_partidas");
        s.ncards = 0;
        s.screen = UI_INSIGNIA; /* v0.20.33 */
        s.hay = (LiveHay){.eeprom = 1, .cuenta = 0, .claves = -1};
        ui_draw(&s);
        save(argv[3], "26_insignia_falta");
        s.hay = (LiveHay){1, 1, 1, true};
        ui_draw(&s);
        save(argv[3], "27_insignia");
        { /* v0.20.63: el cafecito, con direcciones que no son de nadie */
            static const CafeVia ej[] = {{"PayPal", "", "paypal.me/ejemplo", "https://"},
                                         {"Bitcoin", "red Bitcoin", "bc1qejemploejemploejemploejemploejemplo00", "bitcoin:"},
                                         {"USDT", "red TRC20 (Tron)", "TEjemploEjemploEjemploEjemplo00000", ""},
                                         {"USDC", "red Polygon", "0x0000000000000000000000000000000000000000", ""}};
            cafe_pon(ej, 4);
            s.screen = UI_LIBRARY, s.ncards = 5, s.cafe_aviso = true;
            for (int i = 0; i < 60; i++) {
                char nom[32];
                snprintf(nom, sizeof(nom), "40_cafe_%02d", i);
                s.cafe_ms = (unsigned)i * 66;
                ui_draw(&s);
                if (i == 30 || getenv("CAFE_VIDEO")) {
                    save(argv[3], nom);
                }
            }
            s.cafe_aviso = false, s.screen = UI_CAFE;
            for (s.cafe_sel = 0; s.cafe_sel < 4; s.cafe_sel++) {
                char nom[32];
                snprintf(nom, sizeof(nom), "41_cafe_via%d", s.cafe_sel);
                ui_draw(&s);
                save(argv[3], nom);
            }
            s.cafe_sel = 0;
            cafe_pon(NULL, 0); /* y con las de verdad */
            for (; s.cafe_sel < cafe_vias(); s.cafe_sel++) {
                char nom[32];
                snprintf(nom, sizeof(nom), "42_cafe_%s", cafe_via(s.cafe_sel)->nombre);
                ui_draw(&s);
                save(argv[3], nom);
            }
            s.cafe_sel = 0;
        }
        s.screen = UI_LIBRARY;
        s.ncards = 0;
        ui_draw(&s);
        save(argv[3], "25_sin_juegos");
        s.album = true;
        ui_draw(&s);
        save(argv[3], "28_album");
        s.album = false;
    }
    s.screen = UI_LIBRARY;
    s.ncards = 5;
    s.sel = 0;
    ui_draw(&s);
    save(argv[3], "2_biblioteca");
    s.usb_falta = true, s.usb_sale = 40; /* v0.20.79 */
    ui_draw(&s);
    save(argv[3], "43_usb_falta");
    s.usb_falta = false, s.usb_sale = 0;
    ui_tema(1), s.fondo = FONDO_NEON; /* v0.20.80 */
    for (int i = 0; i < 5; i++) {
        char nom[40];
        s.sel = i, s.rueda = (float)i;
        ui_draw(&s);
        snprintf(nom, sizeof(nom), "50_retro_%d", i);
        save(argv[3], nom);
    }
    s.sel = 2, s.rueda = 1.4f;
    ui_draw(&s);
    save(argv[3], "50_retro_girando");
    s.ncards = 0;
    ui_draw(&s);
    save(argv[3], "51_retro_vacia");
    s.ncards = 5;
    s.screen = UI_LOADING;
    ui_draw(&s);
    save(argv[3], "52_retro_cargando");
    s.screen = UI_LIBRARY;
    s.sel = 0;
    if (!getenv("RETRO")) {
        ui_tema(0), s.fondo = FONDO_ONDAS;
    }
    if (getenv("ANIMA")) { /* v0.20.81: cuadro por cuadro, para verlo en un video */
        int q = 0;
        for (int tema = 0; tema < 2; tema++) {
            ui_tema((unsigned)tema), s.fondo = tema ? FONDO_NEON : FONDO_ONDAS;
            s.screen = UI_LOADING, s.ms = 0, s.sel = 0, s.rueda = 0;
            ui_draw(&s);
            s.screen = UI_LIBRARY;
            for (int f = 0; f < 270; f++, q++) {
                char nom[40];
                s.ms = 1000u + (unsigned)(tema * 20000 + f * 33), s.amb = (unsigned)f * 33;
                s.sel = f < 50 ? 0 : f < 70 ? 1 : f < 90 ? 3 : f < 120 ? 4 : 2;
                s.rueda += ((float)s.sel - s.rueda) * 0.36f;
                s.menu = f >= 150 && f < 215, s.menu_tab = f < 190 ? 0 : 2, s.menu_n = 8, s.menu_row = f < 165 ? 0 : f < 175 ? 1 : f < 185 ? 2 : 3;
                for (int i = 0; i < 8; i++) {
                    static const char *const m[][2] = {{"Pasar juegos por Wi-Fi", "pulsa A"}, {"Apariencia", "Moderna"}, {"Fondo", "El de la apariencia"}, {"Idioma de XboxNX", "Español"},
                                                       {"Idioma del Xbox", "Español"}, {"Región del Xbox", "la del juego"}, {"Actualizar XboxNX", "tienes la " PREVIEW_VER}, {"Datos del juego elegido", "pulsa A"}};
                    snprintf(s.menu_rows[i].label, sizeof(s.menu_rows[i].label), "%s", m[i][0]);
                    snprintf(s.menu_rows[i].value, sizeof(s.menu_rows[i].value), "%s", i == 1 && tema ? "Retro" : m[i][1]);
                    s.menu_rows[i].on = true;
                }
                s.lanza = f < 255 ? 0 : (float)(f - 254) / 16;
                ui_draw(&s);
                snprintf(nom, sizeof(nom), "a%04d", q);
                save(argv[3], nom);
            }
        }
        return 0;
    }
    { /* v0.20.22: la configuración (+ y −), y dónde se toca la barra de abajo */
        static const char *const m[][2] = {{"Pasar juegos por Wi-Fi", "pulsa A"}, {"Apariencia", "Moderna"}, {"Fondo", "El de la apariencia"}, {"Idioma de XboxNX", "Español"}, {"Idioma del Xbox", "Español"}, {"Región del Xbox", "la del juego"},
                                           {"Actualizar XboxNX", "tienes la " PREVIEW_VER}, {"Datos del juego elegido", "pulsa A"},
                                           {"Pruebas de la consola", "pulsa A"}, {"Invitar un cafecito", "pulsa A"}};
        bool d;
        for (int x = 0; x < UI_W; x += 40) {
            const char *b = ui_hint_at(x, 680, &d);
            printf("%s%s", b ? b : ".", x + 40 < UI_W ? " " : "\n");
        }
        s.menu = true, s.menu_tab = 0, s.menu_n = 8, s.menu_row = 7;
        for (int i = 0; i < 8; i++) {
            snprintf(s.menu_rows[i].label, sizeof(s.menu_rows[i].label), "%s", m[i][0]);
            snprintf(s.menu_rows[i].value, sizeof(s.menu_rows[i].value), "%s", m[i][1]);
            s.menu_rows[i].on = true, s.menu_rows[i].action = i > 3;
        }
        ui_draw(&s);
        save(argv[3], "2d_configuracion");
        { /* v0.20.67: todas las secciones, desde la biblioteca */
            static const char *const co[][3] = {{"Controles conectados", "1: consola", "-"}, {"A y B del Xbox", "B y A", "-"}, {"X del Xbox", "Y", "-"}, {"Y del Xbox", "X", "-"},
                                                {"Negro y blanco", "R y L", "-"}, {"Gatillos", "ZL y ZR", "-"}, {"Start y Back", "+ y -", "-"}, {"Este menú", "- y + juntos", "-"},
                                                {"Cambiar los botones", "pendiente", "-"}, {"Vibración", "Normal", ""}, {"Halo 2: agacharse caminando", "Sí", ""}};
            static const char *const pa[][3] = {{"Resolución interna", "Automática (ahora 1920x1080)", ""}, {"Texturas", "HD, y guardar las del juego", ""}, {"Filtro de imagen", "Natural", ""},
                                                {"Dibujar con", "Vulkan, directo a la pantalla", ""}, {"Formato", "16:9", ""}, {"Saltar cuadros", "no", ""}, {"Contador de FPS", "sí", ""}, {"Brillo", "+0", ""},
                                                {"Contraste", "100%", ""}, {"Saturación", "100% (no en pantalla directa)", ""}, {"Gamma", "100%", ""}};
            static const char *const au[][3] = {{"Sonido", "encendido", ""}, {"Volumen", "con los botones de la Switch", "-"}, {"Si el juego va lento", "el sonido sigue normal", ""}};
            static const char *const re[][3] = {{"Red del Xbox", "Insignia y System Link", ""}, {"Estado", "arranca con el juego", "-"}, {"Xbox Live", "se mira al arrancar un juego", "-"},
                                                {"Preparar Insignia, paso a paso", "pulsa A", "!"}};
            static const char *const si[][3] = {{"Vértices en la gráfica", "sí", ""}, {"Procesador y gráfica", "automático (ahora 1224 y 384 MHz)", ""}, {"EEPROM", "se lee al arrancar un juego", "-"}, {"Gráficos", "Vulkan (vkr de h2nx)", "-"},
                                                {"Versión", PREVIEW_VER, "-"}, {"Enviar los registros a tu GitHub", "pulsa A", "!"}, {"Capturar un cuadro", "pulsa A", "-"}};
            seccion(&s, 1, 9, co, 11, "Cada control es el jugador que marca su luz. Para cambiar el orden: botón HOME, Controles.");
            save(argv[3], "2e_controles");
            seccion(&s, 2, 0, pa, 11, "El formato que ve el juego cambia al arrancarlo otra vez. 2x y 3x se ven mejor pero pueden bajar los FPS.");
            save(argv[3], "2f_pantalla");
            seccion(&s, 3, 0, au, 3, "Si en una escena lenta las voces se adelantan a la imagen, cámbialo.");
            save(argv[3], "2g_audio");
            seccion(&s, 4, 0, re, 4, "Vale al volver a abrir el juego. Tus partidas son las mismas con Insignia o sin él.");
            save(argv[3], "2h_red");
            seccion(&s, 5, 5, si, 7, "");
            save(argv[3], "2i_sistema");
            s.menu_note[0] = 0, s.menu_tab = 0;
        }
        s.menu = false, s.menu_row = 0;
    }

    if (getenv("REGISTROS")) { /* v0.20.19: una carpeta con github_token.txt */
        env_init(getenv("REGISTROS"), "0.20.19");
        while (env_estado() == ENV_ENVIANDO) usleep(20000);
        ui_draw(&s);
        save(argv[3], "2b_biblioteca_registros");
        snprintf(s.last_crash, sizeof(s.last_crash), "tipo 0x101 (acceso a memoria inválido) · pc +0x123456 · parte GPU");
        ui_draw(&s);
        save(argv[3], "2c_biblioteca_cierre");
        s.last_crash[0] = 0;
    }
    s.ncards = 0;
    ui_draw(&s);
    save(argv[3], "3_vacia");
    s.stage_scroll = ui_stage_count() - ui_stage_rows();
    s.screen = UI_STAGES;
    ui_draw(&s);
    save(argv[3], "3b_etapas");
    s.screen = UI_LIBRARY;
    s.ncards = 5;

    if (!game_open(&g_game, argv[2])) {
        fprintf(stderr, "iso: %s\n", g_game.error);
        return 1;
    }
    ui_card_free(&cards[0]);
    ui_card_from_game(&cards[0], &g_game, "Juego de Prueba.iso", 2200ull * 1024 * 1024, true);
    s.screen = UI_DETAIL;
    s.game = &g_game;
    s.sel = 0;
    const char *names[] = {"4_detalle_general", "5_detalle_secciones", "6_detalle_librerias", "7_detalle_archivos"};
    for (int p = 0; p < UI_PAGES; p++) {
        s.page = p;
        ui_draw(&s);
        save(argv[3], names[p]);
    }

    /* etapa 2a */
    static Vm vm;
    static Kernel k;
    static LoadReport lr;
    vm_init(&vm);
    kernel_init(&k, &vm);
    loader_load(&vm, &k, &g_game, &lr);
    s.screen = UI_MEMORY;
    s.load = &lr;
    ui_draw(&s);
    save(argv[3], "10_memoria");
    LoadReport bad = lr;
    bad.ok = false;
    snprintf(bad.error, sizeof(bad.error), "Sin memoria para la sección .data");
    s.load = &bad;
    ui_draw(&s);
    save(argv[3], "11_memoria_error");
    /* etapa 2c */
    static Runner run;
    runner_boot(&run, &vm, &k, &lr);
    runner_slice(&run, 100000);
    run.ns = 1000000;
    /* hilos de ejemplo para ver el panel lleno */
    run.state = RUN_ACTIVE;
    for (int i = 0, n = 0; i < K_MAX_THREADS && n < 4; i++) {
        KThread *t = &k.threads[i];
        if (t->state != KT_FREE) {
            continue;
        }
        t->state = n == 3 ? KT_DEAD : n == 2 ? KT_READY : KT_WAITING;
        t->id = (uint32_t)(10 + n) * 4;
        t->priority = 8 + n;
        t->nwait = 1;
        t->wait_obj[0] = 0x80012340;
        t->has_deadline = n == 1;
        t->ctx.r[R_ESP] = run.cpu.r[R_ESP];
        t->exit_status = 1;
        t->instructions = 12345678;
        n++;
    }
    s.screen = UI_RUN;
    s.run = &run;
    s.run_scroll = -1;
    ui_draw(&s);
    save(argv[3], "12_ejecucion");
    /* la pantalla del Xbox con un degradado de ejemplo */
    for (uint32_t y = 0; y < 480; y++) {
        for (uint32_t x = 0; x < 640; x++) {
            uint32_t *p = (uint32_t *)(vm.ram + 0x02000000u + y * 2560 + x * 4);
            *p = 0xFF000000u | (x * 255 / 639) << 16 | (y * 255 / 479) << 8 | 0x40;
        }
    }
    hw_set_display(&k, 0x1E, 2560, 0x02000000u);
    s.run_screen = true;
    ui_draw(&s);
    save(argv[3], "13_pantalla");
    { /* v0.20.0: el menú encima del juego */
        static const char *const m[][2] = {{"Resolución interna", "Automática (ahora 1920x1080)"}, {"Texturas nítidas a lo lejos", "Automático"}, {"Dibujar con Vulkan", "sí"}, {"Pantalla directa", "sí (al reabrir XboxNX)"},
                                           {"Formato", "16:9"}, {"Saltar cuadros", "no"}, {"Contador de FPS", "sí"}, {"Brillo", "+0"},
                                           {"Contraste", "100%"}, {"Saturación", "100% (no en pantalla directa)"}, {"Gamma", "100%"}};
        s.menu = true, s.menu_tab = 2, s.menu_n = 11;
        for (int i = 0; i < (int)(sizeof(m) / sizeof(m[0])); i++) {
            snprintf(s.menu_rows[i].label, sizeof(s.menu_rows[i].label), "%s", m[i][0]);
            snprintf(s.menu_rows[i].value, sizeof(s.menu_rows[i].value), "%s", m[i][1]);
            s.menu_rows[i].on = i != 5;
        }
        snprintf(s.menu_note, sizeof(s.menu_note), "El formato que ve el juego cambia al arrancarlo otra vez. 2x y 3x se ven mejor pero pueden bajar los FPS.");
        ui_draw(&s);
        save(argv[3], "13c_menu");
        { /* v0.20.62: General, jugando */
            static const char *const c[][2] = {{"Seguir jugando", ""}, {"Mandar captura de lo que se ve", "pulsa A"}, {"Datos al tocar la pantalla", "No"},
                                               {"Datos al apretar L3 y R3", "No"}, {"Límite de FPS de este juego", "Automático (ahora 30)"},
                                               {"Ver el registro del emulador", ""}, {"Detener el juego", ""}};
            s.menu_tab = 0, s.menu_row = 1, s.menu_n = 7, s.menu_note[0] = 0;
            for (int i = 0; i < 7; i++) {
                snprintf(s.menu_rows[i].label, sizeof(s.menu_rows[i].label), "%s", c[i][0]);
                snprintf(s.menu_rows[i].value, sizeof(s.menu_rows[i].value), "%s", c[i][1]);
                s.menu_rows[i].on = true;
            }
            ui_draw(&s);
            save(argv[3], "13e_general");
            s.menu_n = 11, s.menu_row = 0;
        }
        { /* v0.20.60: los controles */
            static const char *const c[][2] = {{"Controles conectados", "1: consola y Pro · 2: Pro · 3: Joy-Con · 4: Pro"}, {"A y B del Xbox", "B y A"}, {"X del Xbox", "Y"}, {"Y del Xbox", "X"},
                                               {"Negro y blanco", "R y L"}, {"Gatillos", "ZL y ZR"}, {"Start y Back", "+ y -"}, {"Este menú", "- y + juntos"},
                                               {"Cambiar los botones", "pendiente"}, {"Vibración", "Normal"}, {"Halo 2: agacharse caminando", "Sí"}};
            s.menu_tab = 1, s.menu_row = 9;
            for (int i = 0; i < 11; i++) {
                snprintf(s.menu_rows[i].label, sizeof(s.menu_rows[i].label), "%s", c[i][0]);
                snprintf(s.menu_rows[i].value, sizeof(s.menu_rows[i].value), "%s", c[i][1]);
                s.menu_rows[i].on = i > 8;
            }
            snprintf(s.menu_note, sizeof(s.menu_note), "Cada control es el jugador que marca su luz. Para cambiar el orden: botón HOME, Controles.");
            ui_draw(&s);
            save(argv[3], "13d_controles");
            s.menu_row = 0;
        }
        s.menu = false;
    }
    s.run_diag = true; /* v0.18.68: con los datos encima (tocar la imagen) */
    ui_draw(&s);
    save(argv[3], "13b_pantalla_datos");
    s.run_diag = false;
    s.run_screen = false;
    vm_free(&vm);

    ProbeResult pr = {0};
    pr.applet_mode = false;
    pr.mem_total = 3285ull << 20;
    pr.mem_used = 12ull << 20;
    pr.biggest_alloc = 3200ull << 20;
    pr.jit_ok = true;
    pr.jit_value = 42;
    pr.va4g_ok = true;
    s.screen = UI_PROBE;
    s.probe = &pr;
    ui_draw(&s);
    save(argv[3], "8_pruebas");
    s.exc_tried = true;
    s.exc_ok = true;
    s.exc_desc = 0x101;
    s.exc_far = 0x10;
    ui_draw(&s);
    save(argv[3], "9_pruebas_hechas");

    game_close(&g_game);
    return 0;
}
