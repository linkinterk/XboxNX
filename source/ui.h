/*
 * XboxNX — pantallas (estilo de la app de hakuX: tema oscuro y verde).
 * Portable: la Switch dibuja con esto y la PC genera vistas previas.
 */
#ifndef XBOXNX_UI_H
#define XBOXNX_UI_H

#include "kernel.h"
#include "recibir.h"
#include "mandar.h"
#include "game.h"
#include "loader.h"
#include "probe.h"
#include "runner.h"

#define UI_W 1280
#define UI_H 720
#define UI_COLS 2
#define UI_ROWS_VISIBLE 3

typedef struct UiCard {
    char file[256];
    char title[64];
    uint32_t title_id;
    uint32_t region;
    uint32_t version;
    unsigned long long size;
    const char *kind;   /* "XISO", "Disco completo XGD2"... */
    XImage icon;
    bool ok;            /* se pudo leer el XBE */
    char error[128];
    char dir[224];      /* v0.20.79: la carpeta, si está en una memoria USB ("ums0:/juegos"); vacío: sd:/xbox */
} UiCard;

typedef enum { UI_LOADING, UI_LIBRARY, UI_DETAIL, UI_PROBE, UI_MEMORY, UI_RUN, UI_STAGES, UI_VERSIONS, UI_RECIBIR, UI_INSIGNIA, UI_MANDAR, UI_PARTIDAS, UI_CAFE } UiScreen;

/* v0.20.0: el menú encima del juego (main.c llena las filas). */
#define UI_MENU_TABS 6
#define UI_MENU_ROWS 11
typedef struct UiMenuRow {
    char label[64], value[160];
    bool on;     /* se puede cambiar o apretar */
    bool action; /* A la ejecuta (si no, ←/→ la cambian) */
} UiMenuRow;

/* v0.20.80: la apariencia: 0, moderna (la de siempre); 1, retro */
#define UI_TEMAS 2
#define UI_RUEDA 7 /* los que caben en la rueda; con más, da la vuelta */
void ui_tema(unsigned n);

typedef struct UiState {
    UiScreen screen;
    const char *version;
    char mandos[160];    /* v0.20.60: qué control tiene cada jugador ("1: Joy-Con · 2: Pro") */
    unsigned mandos_cambios;
    /* biblioteca */
    const UiCard *cards;
    int ncards;
    int sel;
    int first_row;      /* primera fila visible */
    /* cargando */
    int load_done, load_total;
    const char *load_name;
    /* detalle */
    const Game *game;
    int page;           /* 0 General, 1 Secciones, 2 Librerías, 3 Archivos */
    int scroll;
    /* etapa 2a: el juego en la memoria del Xbox */
    const LoadReport *load;
    int load_scroll;
    /* etapa 2c: ejecución en el intérprete */
    const Runner *run;
    int run_scroll;          /* -1: seguir la última llamada */
    int stage_scroll;        /* la tabla de etapas */
    unsigned prof[8];        /* el reparto del tiempo real (prof.h), en milésimas */
    CpuProfile pf;           /* el perfil del CPU (lo llena main.c en su hilo: recorre los bloques) */
    unsigned ui_ms;          /* lo que tardó el último dibujo de la pantalla (en el núcleo 1) */
    bool ui_async;           /* la pantalla se dibuja en otro hilo */
    int stage_back;          /* la pantalla a la que vuelve */
    bool run_screen;         /* X: ver la pantalla del Xbox en vez del registro */
    bool run_diag;           /* v0.18.68: los datos encima del juego (tocar la imagen) */
    bool touch;              /* v0.20.32: al jugar, tocar la pantalla muestra los datos (si no, no hace nada) */
    unsigned res_paso;       /* v0.20.51: la resolución que se usa ahora (resauto.h) */
    bool detalle;        /* v0.20.56: el filtro de las texturas, encendido */
    bool wide;               /* v0.18.84: la imagen estirada a 16:9 (toda la pantalla) */
    char console[160];        /* v0.18.84: idioma, región y pantalla (en la biblioteca) */
    bool menu;               /* v0.20.0: el menú encima del juego (el juego espera) */
    int menu_tab, menu_row, menu_n;
    UiMenuRow menu_rows[UI_MENU_ROWS];
    char menu_note[260];
    uint8_t fondo;           /* v0.20.81: fondo.h; el que toca */
    uint32_t ms;             /* v0.20.81: el reloj de las animaciones; 0: todo en su sitio, sin animar */
    uint32_t amb;            /* ...y el del fondo, que se detiene al rato de no tocar nada */
    float lanza;             /* de 0 a 1: la portada del juego elegido va al centro */
    float rueda;             /* v0.20.80: por dónde va la rueda de juegos (retro), hacia sel */
    volatile bool usb_falta; /* v0.20.79: el juego espera a que vuelva su memoria USB */
    unsigned usb_sale;       /* ...y cuánto llevan apretando B para dejarlo, de 0 a 100 */
    char toast[300];         /* un aviso en el registro (el volcado) */
    int ver_sel, ver_first;  /* v0.20.16: la pantalla de versiones */
    bool ver_ask;            /* A otra vez para confirmar */
    RecInfo rec;             /* v0.20.30: la pantalla de pasar juegos */
    /* v0.20.38: mandar un juego a otra Switch */
    ManInfo man;
    int man_sel, man_first;  /* el juego */
    char man_ip[24];         /* la consola elegida ("": ninguna) */
    char man_mano[24];       /* una dirección escrita a mano ("": no) */
    bool man_dir;            /* se está escribiendo */
    int man_num;             /* lo último de la dirección: 192.168.1.N */
    LiveHay hay;             /* v0.20.33: los datos de Insignia que ya están */
    bool insignia_on;        /* la red ya está en Insignia */
    Partidas part;           /* v0.20.53: dos partidas distintas, y la elegida (0 sin Insignia, 1 con) */
    int part_sel;
    bool cafe_aviso;         /* v0.20.63: "¿me invitas un cafecito?", encima de la biblioteca (una sola vez) */
    int cafe_sel;            /* la vía elegida (cafe.h) */
    unsigned cafe_ms;        /* desde que se abrió: el humito */
    bool album;              /* abierto desde el Álbum: poca memoria */
    char last_crash[400];    /* el cierre de la vez anterior (cierre.txt) */
    /* pruebas */
    const ProbeResult *probe;
    bool exc_tried, exc_ok;
    uint32_t exc_desc;
    uint64_t exc_far;
} UiState;

#define UI_PAGES 4

void ui_draw(const UiState *s);
/* v0.20.0: con el juego directo en la ventana (Vulkan) esta pantalla no se
 * dibuja: solo se miden los FPS y se escribe resumen.txt. */
void ui_direct_tick(const UiState *s, double *fps, double *speed);
/* La pestaña o la fila del menú que hay en (x, y): -1 si no hay; true si está dentro del menú. */
bool ui_menu_at(const UiState *s, int x, int y, int *tab, int *row);
bool ui_run_touch(UiState *s, int tx, int ty); /* jugando: true si el toque es para salir */
void ui_resumen_exit(Runner *r); /* al salir: las instrucciones lentas, a resumen.txt */
/* Filas visibles por página de la pantalla de detalle (para el scroll). */
int ui_detail_rows(void);
/* Filas visibles de la lista de importaciones de la etapa 2a. */
int ui_memory_rows(void);
/* v0.20.16: filas visibles de la lista de versiones, y la que se tocó (-1: ninguna). */
int ui_versions_rows(void);
int ui_version_at(const UiState *s, int x, int y);
/* v0.20.38: mandar a otra Switch: cuántos juegos se ven, qué se tocó (el juego,
 * UI_MAN_CONSOLA + n, o -1), cuántas consolas hay y cada una (true: a mano). */
#define UI_MAN_CONSOLA 10000
int ui_mandar_rows(const UiState *s);
int ui_mandar_at(const UiState *s, int x, int y);
int ui_mandar_consolas(const UiState *s);
bool ui_mandar_consola(const UiState *s, int i, RecOtra *o);
/* v0.20.22: el botón de la barra de abajo que hay en (x, y), como se dibujó
 * ("A", "+", "+ −"...), y si se tocó en la mitad derecha; NULL: ninguno. */
const char *ui_hint_at(int x, int y, bool *right);
/* La fila elegida del menú, tocada en x: ¿en el "<" de su valor? */
bool ui_menu_less(const UiState *s, int x);
/* Filas visibles del registro de llamadas de la etapa 2c. */
int ui_run_rows(void);
/* La tabla de etapas: cuántas hay y cuántas filas se ven. */
int ui_stage_count(void);
int ui_stage_rows(void);
/* Índice de la tarjeta bajo (x, y) en la biblioteca, o -1 (pantalla táctil). */
/* v0.20.81: ¿quedó algo moviéndose en el último dibujo? (hay que dibujar otra vez) */
bool ui_mueve(void);
int ui_card_at(const UiState *s, int x, int y);
/* v0.20.53: cuál de las dos partidas hay en (x, y), o -1. */
int ui_partida_at(int x, int y);
int ui_cafe_at(int x, int y); /* v0.20.63: la vía que hay en (x, y), o -1 */
void ui_fecha(int64_t t, char *o, size_t n); /* "27 dic, 4:37 p. m." */

/* Llena una tarjeta a partir de un juego ya abierto (copia la imagen). */
void ui_card_from_game(UiCard *c, const Game *g, const char *file, unsigned long long size, bool ok);
void ui_card_free(UiCard *c);

#endif
