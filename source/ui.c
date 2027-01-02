/*
 * XboxNX — pantallas.
 *
 * Colores del tema oscuro de hakuX (ui/theme/Theme.kt): fondo casi negro,
 * superficies grises y el verde de la época de Xbox aclarado para leerse.
 */
#include "resauto.h"
#include "idioma.h"
#include "net.h"
#include "qr.h"
#include "cafe.h"
#include "ui.h"
#include "actualizar.h"
#include "enviar.h"
#include "crash.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fondo.h"
#include "gfx.h"
#include "hd.h"
#include "hw.h"
#include "gpu.h"
#include "vkprobe.h"
#include "clocks.h"
#include "sound.h"
#include "apu/apu.h"
#include "nv2a_sw.h"
#include "prof.h"
#include "parches.h"
#include "sampler.h"
#include "usb/usb.h"

/* v0.20.80: los colores de cada apariencia (ui_tema). Los nombres son los de la
 * primera: "green" es el color que resalta. */
typedef struct Tema {
    uint32_t bg, surf, surf_hi, surf_top, variant, on, on_var, outline, green, green_dk, green_mid, on_green, green_bg, error, error_bg, warn, warn_bg;
} Tema;

static const Tema k_temas[UI_TEMAS] = {
    { /* moderna */
        .bg = HEX(0x121212), .surf = HEX(0x1F1F1F), .surf_hi = HEX(0x262626), .surf_top = HEX(0x2F2F2F),
        .variant = HEX(0x2B2B2B), .on = HEX(0xE6E6E6), .on_var = HEX(0xB4B8BC), .outline = HEX(0x3A3A3A),
        .green = HEX(0x81C784), .green_dk = HEX(0x1B5E20), .green_mid = HEX(0x2E7D32), .on_green = HEX(0x003A0B),
        .green_bg = HEX(0x23392A), .error = HEX(0xEF9A9A), .error_bg = HEX(0x3B2222), .warn = HEX(0xFFD54F),
        .warn_bg = HEX(0x3A3320),
    },
    { /* retro: una noche de neón */
        .bg = HEX(0x0F0A24), .surf = HEX(0x1C1440), .surf_hi = HEX(0x281C58), .surf_top = HEX(0x35266F),
        .variant = HEX(0x2C2060), .on = HEX(0xF3EEFF), .on_var = HEX(0xB9AEE0), .outline = HEX(0x47378C),
        .green = HEX(0x4DE3F5), .green_dk = HEX(0x5A1B7A), .green_mid = HEX(0xB036C9), .on_green = HEX(0x04202A),
        .green_bg = HEX(0x173B58), .error = HEX(0xFF9AA8), .error_bg = HEX(0x47183A), .warn = HEX(0xFFC45C),
        .warn_bg = HEX(0x44301F),
    },
};
static const Tema *T = &k_temas[0];

#define C_BG        (T->bg)
#define C_SURF      (T->surf)
#define C_SURF_HI   (T->surf_hi)
#define C_SURF_TOP  (T->surf_top)
#define C_VARIANT   (T->variant)
#define C_ON        (T->on)
#define C_ON_VAR    (T->on_var)
#define C_OUTLINE   (T->outline)
#define C_GREEN     (T->green)
#define C_GREEN_DK  (T->green_dk)
#define C_GREEN_MID (T->green_mid)
#define C_ON_GREEN  (T->on_green)
#define C_GREEN_BG  (T->green_bg)
#define C_ERROR     (T->error)
#define C_ERROR_BG  (T->error_bg)
#define C_WARN      (T->warn)
#define C_WARN_BG   (T->warn_bg)

static bool retro(void) { return T == &k_temas[1]; }

void ui_tema(unsigned n) { T = &k_temas[n < UI_TEMAS ? n : 0]; }

/* rejilla de la biblioteca */
#define GRID_X   40
#define GRID_Y   104
#define CARD_W   590
#define CARD_H   150
#define GAP      20
#define TOPBAR_H 84
#define BOTBAR_Y 656

/* ---- v0.20.81: animaciones ----
 * Cada cosa que se mueve va desde donde está hacia donde toca, según el tiempo que
 * pasó (UiState.ms). Con ms en 0 (al cargar, las vistas previas) nada se anima. */
static struct {
    uint32_t ms, antes;
    float dt;                  /* ms desde el dibujo anterior */
    bool mueve;
    uint32_t clave, t_clave;   /* qué pantalla es, y desde cuándo */
    uint32_t *previo;          /* lo que se veía antes de cambiar */
    bool funde, era_juego;
    UiScreen pantalla;
    uint32_t t_pantalla;
    int sel;
    uint32_t t_sel;
    bool menu, lanza;          /* lanza: la portada del elegido anda suelta, camino al centro */
    uint32_t t_menu;
    float marco_x, marco_y, fila, menu_y, tab_y;
    bool marco;                /* ya tiene dónde estar */
} A;

#define FUNDE_MS 190.0f

static float suave(float t) { return t <= 0 ? 0 : t >= 1 ? 1 : 1 - (1 - t) * (1 - t) * (1 - t); }

/* De 0 a 1: cuánto va de algo que empezó en desde, con esa espera y esa duración */
static float avance(uint32_t desde, float espera, float dura)
{
    if (!A.ms) {
        return 1;
    }
    const float t = ((float)(A.ms - desde) - espera) / dura;
    A.mueve |= t < 1;
    return suave(t);
}

static void hacia(float *v, float a, float tau)
{
    const float d = a - *v;
    if (!A.ms || (d < 0.4f && d > -0.4f)) {
        *v = a;
        return;
    }
    *v += d * (1 - expf(-A.dt / tau));
    A.mueve = true;
}

bool ui_mueve(void) { return A.mueve; }

static uint32_t clave_de(const UiState *s)
{
    return (uint32_t)s->screen | (uint32_t)s->menu << 8 | (uint32_t)s->usb_falta << 9 | (uint32_t)s->cafe_aviso << 10 |
           (uint32_t)(s->screen == UI_DETAIL ? s->page & 15 : 0) << 12 | (uint32_t)(s->menu ? s->menu_tab & 15 : 0) << 16;
}

/* Al empezar un dibujo: el tiempo, y si cambió la pantalla, una copia de la anterior
 * (todavía está en el búfer) para pasar de una a otra. */
static void anima_empieza(const UiState *s, bool juego)
{
    A.ms = juego ? 0 : s->ms;
    A.dt = A.ms && A.antes ? (float)(A.ms - A.antes) : 16;
    A.dt = A.dt > 50 ? 16 : A.dt; /* estaba quieto */
    A.mueve = false;
    A.lanza = s->lanza > 0;
    const uint32_t k = clave_de(s);
    if (k != A.clave) {
        A.funde = false;
        if (A.ms && !A.era_juego) {
            const Gfx *g = gfx_get();
            A.previo = A.previo ? A.previo : malloc((size_t)UI_W * UI_H * 4);
            for (int y = 0; A.previo && y < UI_H; y++) {
                memcpy(A.previo + (size_t)y * UI_W, g->px + (size_t)y * (size_t)g->stride, UI_W * 4);
            }
            A.funde = A.previo != NULL;
        }
        A.clave = k;
        A.t_clave = A.ms;
    }
    if (s->menu != A.menu) {
        A.menu = s->menu;
        A.t_menu = A.ms;
    }
    if (s->screen != A.pantalla || A.era_juego != juego) {
        A.pantalla = s->screen;
        A.t_pantalla = A.ms;
        A.marco = false;
    }
    if (s->sel != A.sel) {
        A.sel = s->sel;
        A.t_sel = A.ms;
    }
    A.antes = A.ms;
    A.era_juego = juego;
}

/* Y al terminar: lo de antes se va desvaneciendo encima */
static void anima_termina(void)
{
    if (!A.funde) {
        return;
    }
    const float t = avance(A.t_clave, 0, FUNDE_MS);
    if (t >= 1) {
        A.funde = false;
        return;
    }
    const uint32_t a = (uint32_t)((1 - t) * 256), b = 256 - a;
    const Gfx *g = gfx_get();
    for (int y = 0; y < UI_H; y++) {
        uint32_t *p = g->px + (size_t)y * (size_t)g->stride;
        const uint32_t *q = A.previo + (size_t)y * UI_W;
        for (int x = 0; x < UI_W; x++) {
            p[x] = ((((p[x] & 0xFF00FF) * b + (q[x] & 0xFF00FF) * a) >> 8) & 0xFF00FF) | ((((p[x] & 0xFF00) * b + (q[x] & 0xFF00) * a) >> 8) & 0xFF00) |
                   0xFF000000u;
        }
    }
}

/* ---- piezas ---- */

static void app_logo(int x, int y, int s)
{
    gfx_rrect(x, y, s, s, s / 5, C_GREEN_MID);
    gfx_rrect(x, y + s / 2, s, s - s / 2, s / 5, C_GREEN_DK);
    gfx_rect(x, y + s / 2, s, s / 5, C_GREEN_DK);
    gfx_rrect(x, y, s, s / 2 + 2, s / 5, WITH_ALPHA(C_GREEN, 70));
    int fs = s * 46 / 100;
    gfx_text_center(x, s, y + (s - fs) / 2 - s / 30, fs, HEX(0xFFFFFF), "NX");
}

typedef struct Hint {
    const char *btn, *label; /* btn: el botón, o dos juntos ("+ −") */
} Hint;

/* v0.20.22: los botones de la barra de abajo también se tocan: dónde quedó
 * cada uno la última vez que se dibujó. */
#define HINT_MAX 8
#define HINT_H 48
static struct {
    int x, w;
    const char *btn;
} g_hit[HINT_MAX];
static int g_nhit;

static int icon_w(const char *btn) { return btn[0] && btn[1] == ' ' ? 54 : 30; }
static int hint_w(const Hint *h) { return 9 + icon_w(h->btn) + 9 + gfx_text_width(21, h->label) + 18; }

/* El botón del control (círculo claro con la letra) y lo que hace, sobre una pastilla. */
static void button_hint(int x, int y, int w, const Hint *h, bool hot)
{
    int iw = icon_w(h->btn);
    gfx_rrect(x, y, w, HINT_H, HINT_H / 2, hot ? C_GREEN : C_SURF_HI);
    gfx_rrect(x + 9, y + 9, iw, 30, 15, hot ? C_ON_GREEN : C_ON);
    gfx_text_center(x + 9, iw, y + 13, 21, hot ? C_GREEN : C_BG, h->btn);
    gfx_text(x + 9 + iw + 9, y + 12, 21, hot ? C_ON_GREEN : C_ON, h->label);
}

/* hot: el botón resaltado (-1: ninguno) */
static void bottom_bar_hot(const Hint *h, int n, int hot)
{
    gfx_rect(0, BOTBAR_Y, UI_W, 1, C_OUTLINE);
    int total = 0, gap = 12;
    n = n > HINT_MAX ? HINT_MAX : n;
    for (int i = 0; i < n; i++) {
        total += hint_w(&h[i]);
    }
    int x = UI_W - 40 - total - gap * (n - 1); /* pegados a la derecha, como en la Switch */
    for (int i = 0; i < n; i++) {
        int w = hint_w(&h[i]);
        button_hint(x, BOTBAR_Y + 8, w, &h[i], i == hot);
        g_hit[i].x = x, g_hit[i].w = w, g_hit[i].btn = h[i].btn;
        x += w + gap;
    }
    g_nhit = n;
}

static void bottom_bar(const Hint *h, int n) { bottom_bar_hot(h, n, -1); }

const char *ui_hint_at(int x, int y, bool *right)
{
    for (int i = 0; y >= BOTBAR_Y && i < g_nhit; i++) {
        if (x >= g_hit[i].x - 6 && x < g_hit[i].x + g_hit[i].w + 6) {
            *right = x >= g_hit[i].x + g_hit[i].w / 2;
            return g_hit[i].btn;
        }
    }
    return NULL;
}

static void top_bar(const UiState *s, const char *subtitle)
{
    if (s->fondo == FONDO_LISO) {
        gfx_vgradient(0, 0, UI_W, TOPBAR_H, HEX(0x1A1A1A), C_BG);
    }
    app_logo(40, 18, 48);
    gfx_text(104, 16, 30, C_ON, "XboxNX");
    char chip[48];
    snprintf(chip, sizeof(chip), "v%s", s->version);
    int w = gfx_text_width(18, chip) + 32;
    if (subtitle) {
        gfx_text_fit(104, 52, 18, UI_W - 40 - w - 24 - 104, C_ON_VAR, subtitle);
    }
    gfx_rrect(UI_W - 40 - w, 26, w, 34, 17, C_GREEN_BG);
    gfx_text(UI_W - 40 - w + 16, 33, 18, C_GREEN, chip);
}

static void chip(int x, int y, const char *text, uint32_t bg, uint32_t fg)
{
    int w = gfx_text_width(16, text) + 20;
    gfx_rrect(x, y, w, 26, 13, bg);
    gfx_text(x + 10, y + 3, 16, fg, text);
}

static int chip_w(const char *text) { return gfx_text_width(16, text) + 20; }

static void fmt_size(unsigned long long b, char *out, size_t cap)
{
    if (b >= (1ull << 30)) {
        snprintf(out, cap, "%.2f GB", (double)b / (1ull << 30));
    } else if (b >= (1ull << 20)) {
        snprintf(out, cap, "%.1f MB", (double)b / (1ull << 20));
    } else {
        snprintf(out, cap, "%llu KB", b >> 10);
    }
}

static void region_text(uint32_t r, char *out, size_t cap)
{
    out[0] = 0;
    if (r & 1) {
        strncat(out, "NA ", cap - strlen(out) - 1);
    }
    if (r & 2) {
        strncat(out, "JP ", cap - strlen(out) - 1);
    }
    if (r & 4) {
        strncat(out, "PAL ", cap - strlen(out) - 1);
    }
    size_t n = strlen(out);
    if (n && out[n - 1] == ' ') {
        out[n - 1] = 0;
    }
    if (!out[0]) {
        snprintf(out, cap, "—");
    }
}

/* Miniatura: la imagen del juego, o sus iniciales sobre gris. */
static void thumb(const XImage *img, const char *title, int x, int y, int s, int r)
{
    if (img && img->px) {
        gfx_rrect(x, y, s, s, r, HEX(0x000000));
        gfx_image(img, x, y, s, s, r);
        return;
    }
    gfx_rrect(x, y, s, s, r, C_VARIANT);
    char ini[3] = {0};
    int n = 0;
    for (const char *p = title; *p && n < 2; p++) {
        if ((p == title || p[-1] == ' ') && ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                                             (*p >= '0' && *p <= '9'))) {
            ini[n++] = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
        }
    }
    if (!n) {
        ini[0] = '?';
    }
    int fs = s * 2 / 5;
    gfx_text_center(x, s, y + (s - fs) / 2 - fs / 12, fs, C_ON_VAR, ini);
}

/* Insignia de estado: OK / FALLA / PENDIENTE. */
static int badge(int x, int y, int state)
{
    static const char *txt[] = {"OK", "FALLA", "PENDIENTE", "?"};
    uint32_t bg = state == 0 ? C_GREEN_BG : state == 1 ? C_ERROR_BG : C_WARN_BG;
    uint32_t fg = state == 0 ? C_GREEN : state == 1 ? C_ERROR : C_WARN;
    int w = 130;
    gfx_rrect(x, y, w, 30, 15, bg);
    gfx_text_center(x, w, y + 4, 18, fg, txt[state]);
    return w;
}

/* ---- cargando ---- */

static void draw_loading(const UiState *s)
{
    top_bar(s, "Emulador de Xbox original para Nintendo Switch");
    if (s->load_total <= 0 && s->load_name && s->sel < s->ncards) { /* v0.20.81: un juego: su portada, donde va a seguir */
        const UiCard *c = &s->cards[s->sel];
        thumb(&c->icon, c->title[0] ? c->title : c->file, UI_W / 2 - 80, 210, 160, 20);
        gfx_text_center(0, UI_W, 396, 30, C_ON, c->title[0] ? c->title : c->file);
        gfx_text_center(0, UI_W, 442, 22, C_GREEN, s->load_name);
        return;
    }
    app_logo(UI_W / 2 - 60, 220, 120);
    const char *head = s->load_total > 0 || !s->load_name ? "Leyendo tus juegos..." : s->load_name;
    gfx_text_center(0, UI_W, 370, 30, C_ON, head);
    int bw = 520, bx = (UI_W - bw) / 2, by = 430;
    gfx_rrect(bx, by, bw, 12, 6, C_SURF_HI);
    if (s->load_total > 0) {
        int fw = bw * s->load_done / s->load_total;
        if (fw > 0) {
            gfx_rrect(bx, by, fw < 12 ? 12 : fw, 12, 6, C_GREEN);
        }
    }
    if (s->load_name && s->load_total > 0) {
        char line[300];
        snprintf(line, sizeof(line), TR("%d de %d  ·  %s"), s->load_done + 1, s->load_total, s->load_name);
        gfx_text_center(0, UI_W, 462, 20, C_ON_VAR, line);
    }
}

/* ---- biblioteca ---- */

static void card_rect(int i, int first_row, int *x, int *y)
{
    int row = i / UI_COLS - first_row, col = i % UI_COLS;
    *x = GRID_X + col * (CARD_W + GAP);
    *y = GRID_Y + row * (CARD_H + GAP);
}

/* ---- v0.20.80: la apariencia retro ----
 * Los juegos en una rueda, sobre una noche de neón: el elegido al frente y los
 * demás a los lados, cada vez más lejos. */

#define RUEDA_LADOS 3

/* A cuántos puestos del frente está el juego i (negativo: a la izquierda). Con
 * muchos juegos, la rueda da la vuelta. */
static float rueda_d(const UiState *s, int i)
{
    float d = (float)i - s->rueda;
    const float n = (float)s->ncards;
    if (s->ncards > UI_RUEDA) {
        d += d > n / 2 ? -n : d < -n / 2 ? n : 0;
    }
    return d;
}

static float seno(const UiState *s, float cada_ms) { return s->ms ? sinf((float)(s->amb % 3600000u) * 6.2831853f / cada_ms) : 0; }

static void rueda_pos(float d, int *x, int *y, int *lado)
{
    static const float cx[] = {0, 262, 448, 578, 690}, tam[] = {256, 172, 122, 86, 60}, pie[] = {430, 408, 394, 384, 378};
    float a = d < 0 ? -d : d;
    a = a > 3.999f ? 3.999f : a;
    const int i = (int)a;
    const float f = a - (float)i;
    const float c = cx[i] + (cx[i + 1] - cx[i]) * f, t = tam[i] + (tam[i + 1] - tam[i]) * f, p = pie[i] + (pie[i + 1] - pie[i]) * f;
    *lado = (int)t;
    *x = (int)((float)UI_W / 2 + (d < 0 ? -c : c) - t / 2);
    *y = (int)(p - t);
}

/* Lo de arriba, al revés y desvaneciéndose, como en un piso que brilla */
static void reflejo(int x, int de_y, int y, int w, int alto, unsigned fuerza)
{
    const Gfx *g = gfx_get();
    for (int i = 0; i < alto && y + i < g->h && de_y - 1 - i >= 0; i++) {
        const uint32_t a = fuerza * (unsigned)(alto - i) / (unsigned)alto;
        const uint32_t *de = g->px + (size_t)(de_y - 1 - i) * (size_t)g->stride;
        uint32_t *a_donde = g->px + (size_t)(y + i) * (size_t)g->stride;
        for (int k = x < 0 ? 0 : x; k < x + w && k < g->w; k++) {
            const uint32_t s = de[k], d = a_donde[k];
            const uint32_t rb = (((s & 0xFF00FF) * a + (d & 0xFF00FF) * (256 - a)) >> 8) & 0xFF00FF;
            const uint32_t v = (((s & 0xFF00) * a + (d & 0xFF00) * (256 - a)) >> 8) & 0xFF00;
            a_donde[k] = rb | v | 0xFF000000u;
        }
    }
}

static void draw_rueda(const UiState *s)
{
    const float abre = 1 + 2.6f * (1 - avance(A.t_pantalla, 0, 620)); /* al entrar, cada uno viene de más lejos */
    const int flota = (int)(seno(s, 3800) * 5.0f), brillo = (int)(seno(s, 2300) * 45.0f);
    for (int vuelta = 2 * (RUEDA_LADOS + 1); vuelta >= 0; vuelta--) { /* del más lejano al del frente */
        for (int i = 0; i < s->ncards; i++) {
            const float d = rueda_d(s, i) * abre, a = d < 0 ? -d : d;
            if (a >= (float)RUEDA_LADOS + 0.6f || (int)(a * 2 + 0.5f) != vuelta) {
                continue;
            }
            if (A.lanza && i == s->sel) {
                continue;
            }
            const UiCard *c = &s->cards[i];
            int x, y, t;
            rueda_pos(d, &x, &y, &t);
            const int r = t / 9, piso = y + t;
            y += a < 1 ? (int)((float)(flota - 6) * (1 - a)) : 0;
            const unsigned sombra = a >= 3 ? 190 : (unsigned)(a * 62);
            if (i == s->sel) {
                for (int k = 4; k > 0; k--) {
                    gfx_rrect_outline(x - 3 * k, y - 3 * k, t + 6 * k, t + 6 * k, r + 3 * k, 3, WITH_ALPHA(C_GREEN, (unsigned)(150 + brillo) / (unsigned)k));
                }
            }
            thumb(&c->icon, c->title[0] ? c->title : c->file, x, y, t, r);
            if (sombra) {
                gfx_rrect(x, y, t, t, r, WITH_ALPHA(HEX(0x120A2E), sombra));
            }
            reflejo(x - 1, y + t, piso + (i == s->sel ? 12 : 2), t + 2, t / 4, a < 1 ? 90 : 60);
        }
    }
    const UiCard *c = &s->cards[s->sel];
    char l[128], reg[24], sz[24];
    gfx_text_fit((UI_W - 1000) / 2 + (1000 - (gfx_text_width(36, c->title[0] ? c->title : c->file) > 1000 ? 1000 : gfx_text_width(36, c->title[0] ? c->title : c->file))) / 2,
                 512, 36, 1000, C_ON, c->title[0] ? c->title : c->file);
    if (c->ok) {
        region_text(c->region, reg, sizeof(reg));
        snprintf(l, sizeof(l), "%08X  ·  %s  ·  v%u", (unsigned)c->title_id, reg, (unsigned)c->version);
        gfx_text_center(0, UI_W, 562, 19, C_ON_VAR, l);
    } else {
        gfx_text_center(0, UI_W, 562, 19, C_ERROR, c->error[0] ? c->error : "No se pudo leer");
    }
    fmt_size(c->size, sz, sizeof(sz));
    int w = chip_w(sz) + (c->kind ? chip_w(c->kind) + 8 : 0) + (c->dir[0] ? chip_w("USB") + 8 : 0), x = (UI_W - w) / 2;
    if (c->kind) {
        chip(x, 600, c->kind, C_GREEN_BG, C_GREEN);
        x += chip_w(c->kind) + 8;
    }
    chip(x, 600, sz, C_VARIANT, C_ON_VAR);
    if (c->dir[0]) {
        chip(x + chip_w(sz) + 8, 600, "USB", C_VARIANT, C_ON);
    }
    snprintf(l, sizeof(l), "%d / %d", s->sel + 1, s->ncards);
    gfx_text(UI_W - 40 - gfx_text_width(18, l), 606, 18, C_ON_VAR, l);
}

int ui_card_at(const UiState *s, int px, int py)
{
    if (s->screen != UI_LIBRARY) {
        return -1;
    }
    if (retro()) { /* el que está más al frente */
        int mejor = -1;
        float md = (float)RUEDA_LADOS + 0.6f;
        for (int i = 0; i < s->ncards; i++) {
            const float d = rueda_d(s, i), a = d < 0 ? -d : d;
            int x, y, t;
            rueda_pos(d, &x, &y, &t);
            if (a < md && px >= x && px < x + t && py >= y && py < y + t) {
                md = a, mejor = i;
            }
        }
        return mejor;
    }
    for (int i = s->first_row * UI_COLS; i < s->ncards && i < (s->first_row + UI_ROWS_VISIBLE) * UI_COLS; i++) {
        int x, y;
        card_rect(i, s->first_row, &x, &y);
        if (px >= x && px < x + CARD_W && py >= y && py < y + CARD_H) {
            return i;
        }
    }
    return -1;
}

static void draw_card(const UiCard *c, int x, int y, bool sel, bool vidrio)
{
    gfx_rrect(x, y, CARD_W, CARD_H, 18, WITH_ALPHA(sel ? C_SURF_TOP : C_SURF, vidrio ? 222 : 255));
    int ts = CARD_H - 30;
    if (!sel || !A.lanza) {
        thumb(&c->icon, c->title[0] ? c->title : c->file, x + 15, y + 15, ts, 14);
    }
    int tx = x + 15 + ts + 20, tw = CARD_W - (tx - x) - 20;
    const char *title = c->title[0] ? c->title : c->file;
    gfx_text_fit(tx, y + 18, 27, tw, C_ON, title);
    if (c->ok) {
        char reg[24], line[96];
        region_text(c->region, reg, sizeof(reg));
        snprintf(line, sizeof(line), "%08X  ·  %s  ·  v%u", (unsigned)c->title_id, reg, (unsigned)c->version);
        gfx_text_fit(tx, y + 56, 19, tw, C_ON_VAR, line);
    } else {
        gfx_text_fit(tx, y + 56, 19, tw, C_ERROR, c->error[0] ? c->error : "No se pudo leer");
    }
    char sz[24];
    fmt_size(c->size, sz, sizeof(sz));
    int cx = tx;
    if (c->kind) {
        chip(cx, y + CARD_H - 44, c->kind, C_GREEN_BG, C_GREEN);
        cx += chip_w(c->kind) + 8;
    }
    chip(cx, y + CARD_H - 44, sz, C_VARIANT, C_ON_VAR);
    if (c->dir[0]) { /* v0.20.79 */
        chip(cx + chip_w(sz) + 8, y + CARD_H - 44, "USB", C_VARIANT, C_ON);
    }
}

/* v0.20.22: abrir, buscar, versiones (o la nueva, resaltada), el menú y salir */
static void library_bar(bool games)
{
    /* v0.20.30: sin juegos, A abre la pantalla para pasarlos */
    const char *nv = act_nueva();
    char t[48];
    snprintf(t, sizeof(t), nv ? TR("Actualizar a la %s") : TR("Versiones"), nv);
    Hint h[] = {{"A", games ? "Jugar" : "Pasar juegos"}, {"Y", "Buscar"}, {"−", t}, {"+ −", "Configuración"}, {"+", "Salir"}};
    bottom_bar_hot(h, 5, nv ? 2 : -1);
}

static void draw_library(const UiState *s)
{
    char sub[192];
    snprintf(sub, sizeof(sub), TR("%d %s en sd:/xbox/  ·  %s"), s->ncards, s->ncards == 1 ? TR("juego") : TR("juegos"),
             s->console);
    int usb = 0; /* v0.20.79 */
    for (int i = 0; i < s->ncards; i++) {
        usb += s->cards[i].dir[0] != 0;
    }
    if (usb) {
        snprintf(sub, sizeof(sub), TR("%d en sd:/xbox/ y %d en USB  ·  %s"), s->ncards - usb, usb, s->console);
    }
    top_bar(s, s->ncards ? sub : "Emulador de Xbox original para Nintendo Switch");

    if (s->ncards == 0) {
        int px = (UI_W - 760) / 2, py = 170;
        gfx_rrect(px, py, 760, 380, 24, C_SURF);
        gfx_circle(UI_W / 2, py + 90, 48, C_GREEN_BG);
        gfx_text_center(px, 760, py + 62, 46, C_GREEN, "+");
        gfx_text_center(px, 760, py + 160, 30, C_ON, "No hay juegos todavía");
        gfx_text_center(px, 760, py + 210, 21, C_ON_VAR, "Copia tu ISO (.iso o .xiso, de un disco tuyo) a");
        gfx_text_center(px, 760, py + 240, 21, C_GREEN, "sd:/xbox/");
        gfx_text_center(px, 760, py + 274, 18, C_ON_VAR, "o conecta una memoria USB que ya la tenga,");
        gfx_text_center(px, 760, py + 302, 18, C_ON_VAR, "o pulsa A para pasarla por Wi-Fi, desde la computadora o el teléfono.");
        library_bar(false);
        return;
    }

    if (retro()) { /* v0.20.80 */
        draw_rueda(s);
        library_bar(true);
        return;
    }
    { /* v0.20.81: entran una tras otra, la lista se desliza y el marco va de una a otra */
        const Gfx g = *gfx_get();
        const int arriba = TOPBAR_H + 2, alto = BOTBAR_Y - 2 - arriba;
        int mx, my;
        card_rect(s->sel, s->first_row, &mx, &my);
        hacia(&A.fila, (float)s->first_row * (CARD_H + GAP), 70);
        const int corre = (int)A.fila - s->first_row * (CARD_H + GAP);
        gfx_target(g.px + (size_t)arriba * (size_t)g.stride, g.w, alto, g.stride); /* lo que se sale, no se dibuja */
        for (int i = 0; i < s->ncards; i++) {
            int x, y;
            card_rect(i, s->first_row, &x, &y);
            y += -corre - arriba;
            const int k = i - s->first_row * UI_COLS;
            y += (int)(120 * (1 - avance(A.t_pantalla, (float)(k < 0 || k > 7 ? 0 : k * 45), 330)));
            if (y + CARD_H + 6 < 0 || y > alto + 6) {
                continue;
            }
            draw_card(&s->cards[i], x, y, i == s->sel, s->fondo != FONDO_LISO);
            const float d = i == s->sel ? avance(A.t_sel, 60, 520) : 1;
            for (int q = 4; d < 1 && q < CARD_H - 4; q++) { /* un destello que la cruza */
                int a = x + (int)(d * (CARD_W + 260)) - 200 + q / 2, b = a + 70;
                a = a < x + 4 ? x + 4 : a, b = b > x + CARD_W - 4 ? x + CARD_W - 4 : b;
                if (b > a) {
                    gfx_rect(a, y + q, b - a, 1, WITH_ALPHA(HEX(0xFFFFFF), (unsigned)(26 * (1 - d))));
                }
            }
        }
        if (!A.marco) {
            A.marco_x = (float)mx, A.marco_y = (float)my, A.marco = true;
        }
        hacia(&A.marco_x, (float)mx, 48);
        hacia(&A.marco_y, (float)my, 48);
        if (avance(A.t_pantalla, 0, 430) >= 1) {
            gfx_rrect_outline((int)A.marco_x - 4, (int)A.marco_y - 4 - corre - arriba, CARD_W + 8, CARD_H + 8, 22, 4, C_GREEN);
        }
        gfx_target(g.px, g.w, g.h, g.stride);
    }
    /* barra de desplazamiento */
    int rows = (s->ncards + UI_COLS - 1) / UI_COLS;
    if (rows > UI_ROWS_VISIBLE) {
        int th = 3 * CARD_H + 2 * GAP;
        int bh = th * UI_ROWS_VISIBLE / rows, by = GRID_Y + (th - bh) * s->first_row / (rows - UI_ROWS_VISIBLE);
        gfx_rrect(UI_W - 18, GRID_Y, 6, th, 3, C_SURF_HI);
        gfx_rrect(UI_W - 18, by, 6, bh, 3, C_GREEN);
    }
    library_bar(true);
}

/* ---- detalle ---- */

static const char *k_pages[UI_PAGES] = {"General", "Secciones", "Librerías", "Archivos"};

#define PANEL_X 440
#define PANEL_Y 168
#define PANEL_W (UI_W - PANEL_X - 40)
#define PANEL_H (BOTBAR_Y - PANEL_Y - 20)
#define ROW_H   38

int ui_detail_rows(void) { return (PANEL_H - 70) / ROW_H; }

static void kv(int *y, const char *k, const char *v, uint32_t vc)
{
    gfx_text(PANEL_X + 28, *y, 20, C_ON_VAR, k);
    gfx_text_fit(PANEL_X + 250, *y, 20, PANEL_W - 280, vc, v);
    *y += 33;
}

static void page_general(const UiState *s)
{
    const Game *g = s->game;
    const XbeInfo *x = &g->xbe;
    char b[96];
    int y = PANEL_Y + 24;
    snprintf(b, sizeof(b), TR("%s  (partición en +0x%llX)"), xdisc_kind(&g->disc), (unsigned long long)g->disc.part_off);
    kv(&y, "Imagen", b, C_ON);
    snprintf(b, sizeof(b), TR("%u bytes"), (unsigned)g->xbe_file.size);
    kv(&y, "default.xbe", b, C_ON);
    kv(&y, "Claves", x->debug_keys ? "Debug (kit de desarrollo)" : "Retail", C_ON);
    snprintf(b, sizeof(b), "0x%08X  ·  %u KB en RAM", (unsigned)x->base, (unsigned)(x->sizeof_image >> 10));
    kv(&y, "Base", b, C_ON);
    snprintf(b, sizeof(b), "0x%08X", (unsigned)x->entry);
    kv(&y, "Punto de entrada", b, C_ON);
    snprintf(b, sizeof(b), TR("%u funciones (ordinal más alto %u de 366)"), g->kernel_imports, (unsigned)g->max_ordinal);
    kv(&y, "Kernel", b, C_ON);
    unsigned xdk = game_xdk_build(g);
    if (xdk) {
        snprintf(b, sizeof(b), "%u", xdk);
        kv(&y, "Versión del XDK", b, C_ON);
    }
    snprintf(b, sizeof(b), TR("%u secciones  ·  %u librerías"), x->nsections, x->nlibs);
    kv(&y, "Contenido", b, C_ON);

    y += 10;
    gfx_rect(PANEL_X + 28, y, PANEL_W - 56, 1, C_OUTLINE);
    y += 16;
    gfx_text(PANEL_X + 28, y, 22, C_ON, "Revisión de etapa 1");
    y += 38;
    struct {
        const char *what;
        int st;
    } checks[] = {
        {"Disco leído", g->disc_ok ? 0 : 1},
        {"Ejecutable de Xbox válido", g->xbe_rc == XBE_OK ? 0 : 1},
        {"Cabe en los 64 MB", x->sizeof_image <= 64u * 1024 * 1024 ? 0 : 1},
        {"Tabla del kernel encontrada", g->kernel_imports ? 0 : 2},
    };
    for (unsigned i = 0; i < 4; i++) {
        int col = (int)(i % 2), row = (int)(i / 2);
        int cx = PANEL_X + 28 + col * (PANEL_W - 56) / 2, cy = y + row * 42;
        badge(cx, cy, checks[i].st);
        gfx_text_fit(cx + 144, cy + 3, 20, (PANEL_W - 56) / 2 - 156, C_ON, checks[i].what);
    }
}

static void table_header(int y, const char *const *cols, const int *xs, int n)
{
    gfx_rect(PANEL_X, y - 6, PANEL_W, 40, C_SURF_HI);
    for (int i = 0; i < n; i++) {
        gfx_text(PANEL_X + xs[i], y + 2, 18, C_ON_VAR, cols[i]);
    }
}

static void page_sections(const UiState *s)
{
    const XbeInfo *x = &s->game->xbe;
    static const char *cols[] = {"Nombre", "Dirección", "Tamaño", "En disco", "Permisos"};
    static const int xs[] = {28, 190, 340, 450, 560};
    int y = PANEL_Y + 20;
    table_header(y, cols, xs, 5);
    y += 46;
    for (int i = s->scroll; i < (int)x->nsections && i < s->scroll + ui_detail_rows(); i++) {
        const XbeSection *sec = &x->sections[i];
        if ((i - s->scroll) % 2) {
            gfx_rect(PANEL_X, y - 5, PANEL_W, ROW_H, HEX(0x232323));
        }
        char b[32];
        gfx_text_fit(PANEL_X + xs[0], y, 19, 150, C_ON, sec->name);
        snprintf(b, sizeof(b), "0x%08X", (unsigned)sec->va);
        gfx_text(PANEL_X + xs[1], y, 19, C_ON_VAR, b);
        snprintf(b, sizeof(b), "%u KB", (unsigned)((sec->vsize + 1023) >> 10));
        gfx_text(PANEL_X + xs[2], y, 19, C_ON_VAR, b);
        snprintf(b, sizeof(b), "%u KB", (unsigned)((sec->raw_size + 1023) >> 10));
        gfx_text(PANEL_X + xs[3], y, 19, C_ON_VAR, b);
        int cx = PANEL_X + xs[4];
        if (sec->flags & XBE_SEC_EXECUTABLE) {
            chip(cx, y - 2, "código", C_GREEN_BG, C_GREEN);
            cx += chip_w("código") + 6;
        }
        if (sec->flags & XBE_SEC_WRITABLE) {
            chip(cx, y - 2, "escribe", C_VARIANT, C_ON_VAR);
            cx += chip_w("escribe") + 6;
        }
        if (sec->flags & XBE_SEC_PRELOAD) {
            chip(cx, y - 2, "carga", C_VARIANT, C_ON_VAR);
        }
        y += ROW_H;
    }
}

static void page_libs(const UiState *s)
{
    const XbeInfo *x = &s->game->xbe;
    static const char *cols[] = {"Librería", "Versión", "Nota"};
    static const int xs[] = {28, 260, 460};
    int y = PANEL_Y + 20;
    table_header(y, cols, xs, 3);
    y += 46;
    for (int i = s->scroll; i < (int)x->nlibs && i < s->scroll + ui_detail_rows(); i++) {
        const XbeLib *l = &x->libs[i];
        if ((i - s->scroll) % 2) {
            gfx_rect(PANEL_X, y - 5, PANEL_W, ROW_H, HEX(0x232323));
        }
        char b[48];
        gfx_text(PANEL_X + xs[0], y, 19, C_ON, l->name);
        snprintf(b, sizeof(b), "%u.%u.%u%s", l->major, l->minor, l->build, l->debug_build ? TR(" debug") : "");
        gfx_text(PANEL_X + xs[1], y, 19, C_ON_VAR, b);
        if (!strncmp(l->name, "D3D8", 4)) {
            chip(PANEL_X + xs[2], y - 2, "gráficos · etapa 4", C_GREEN_BG, C_GREEN);
        } else if (!strncmp(l->name, "DSOUND", 6)) {
            chip(PANEL_X + xs[2], y - 2, "audio · etapa 3", C_VARIANT, C_ON_VAR);
        } else if (!strncmp(l->name, "XAPILIB", 7)) {
            chip(PANEL_X + xs[2], y - 2, "sistema · etapa 3", C_VARIANT, C_ON_VAR);
        }
        y += ROW_H;
    }
}

static void page_files(const UiState *s)
{
    const Game *g = s->game;
    static const char *cols[] = {"Raíz del disco", "Tamaño"};
    static const int xs[] = {28, 600};
    int y = PANEL_Y + 20;
    table_header(y, cols, xs, 2);
    y += 46;
    for (int i = s->scroll; i < (int)g->nroot && i < s->scroll + ui_detail_rows(); i++) {
        const GameRootEntry *e = &g->root[i];
        if ((i - s->scroll) % 2) {
            gfx_rect(PANEL_X, y - 5, PANEL_W, ROW_H, HEX(0x232323));
        }
        if (e->is_dir) {
            gfx_rrect(PANEL_X + 28, y + 2, 22, 17, 4, C_GREEN);
            gfx_rrect(PANEL_X + 28, y - 1, 11, 8, 3, C_GREEN);
            gfx_text_fit(PANEL_X + 62, y, 19, 520, C_ON, e->name);
            gfx_text(PANEL_X + xs[1], y, 19, C_ON_VAR, "carpeta");
        } else {
            char b[24];
            fmt_size(e->size, b, sizeof(b));
            gfx_text_fit(PANEL_X + 62, y, 19, 520, C_ON, e->name);
            gfx_text(PANEL_X + xs[1], y, 19, C_ON_VAR, b);
        }
        y += ROW_H;
    }
}

static void draw_detail(const UiState *s)
{
    const Game *g = s->game;
    const UiCard *c = &s->cards[s->sel];
    top_bar(s, c->file);

    /* panel izquierdo: imagen y datos */
    gfx_rrect(40, 104, 376, BOTBAR_Y - 124, 22, C_SURF);
    thumb(&c->icon, c->title[0] ? c->title : c->file, 88, 132, 280, 20);
    const char *title = c->title[0] ? c->title : c->file;
    gfx_text_fit(64, 432, 28, 328, C_ON, title);
    if (c->ok) {
        char b[64], reg[24];
        const XbeInfo *x = &g->xbe;
        snprintf(b, sizeof(b), "%c%c-%03u  ·  %08X", (char)(x->title_id >> 24), (char)(x->title_id >> 16),
                 (unsigned)(x->title_id & 0xFFFF), (unsigned)x->title_id);
        gfx_text_fit(64, 474, 19, 328, C_ON_VAR, b);
        region_text(x->region, reg, sizeof(reg));
        snprintf(b, sizeof(b), TR("Región %s  ·  versión %u"), reg, (unsigned)x->version);
        gfx_text_fit(64, 502, 19, 328, C_ON_VAR, b);
        chip(64, 548, xdisc_kind(&g->disc), C_GREEN_BG, C_GREEN);
        chip(64, 584, "A: jugar", C_GREEN_BG, C_GREEN);
    }

    /* pestañas */
    int tx = PANEL_X;
    int r = 15;
    gfx_circle(tx + r, 116 + r, r, C_ON);
    gfx_text_center(tx, 2 * r, 120, 20, C_BG, "L");
    tx += 2 * r + 14;
    for (int i = 0; i < UI_PAGES; i++) {
        int w = gfx_text_width(21, k_pages[i]) + 36;
        bool on = i == s->page;
        gfx_rrect(tx, 110, w, 42, 21, on ? C_GREEN : C_SURF);
        gfx_text(tx + 18, 119, 21, on ? C_ON_GREEN : C_ON_VAR, k_pages[i]);
        tx += w + 10;
    }
    gfx_circle(tx + 4 + r, 116 + r, r, C_ON);
    gfx_text_center(tx + 4, 2 * r, 120, 20, C_BG, "R");

    gfx_rrect(PANEL_X, PANEL_Y, PANEL_W, PANEL_H, 22, C_SURF);
    if (!c->ok) {
        gfx_text(PANEL_X + 28, PANEL_Y + 28, 22, C_ERROR, g->error[0] ? g->error : c->error);
        if (s->page == 3 && g->disc_ok) {
            page_files(s);
        }
    } else {
        switch (s->page) {
        case 0: page_general(s); break;
        case 1: page_sections(s); break;
        case 2: page_libs(s); break;
        default: page_files(s); break;
        }
    }
    Hint h[] = {{"A", "Jugar"}, {"L", "Pestaña"}, {"R", "Pestaña"}, {"B", "Volver"}, {"+", "Salir"}};
    Hint hbad[] = {{"L", "Pestaña"}, {"R", "Pestaña"}, {"B", "Volver"}, {"+", "Salir"}};
    if (c->ok) {
        bottom_bar(h, 5);
    } else {
        bottom_bar(hbad, 4);
    }
}

/* ---- etapa 2a: el juego en la memoria del Xbox ---- */

#define MEM_LIST_Y 330
#define MEM_ROW_H  36

int ui_memory_rows(void) { return (BOTBAR_Y - 20 - (MEM_LIST_Y + 60)) / MEM_ROW_H; }

static void stat_tile(int x, int y, int w, const char *title, const char *value, const char *sub, int st)
{
    gfx_rrect(x, y, w, 120, 20, C_SURF);
    gfx_text(x + 22, y + 16, 18, C_ON_VAR, title);
    uint32_t vc = st == 0 ? C_GREEN : st == 1 ? C_ERROR : st == 2 ? C_WARN : C_ON;
    gfx_text_fit(x + 22, y + 42, 30, w - 44, vc, value);
    gfx_text_fit(x + 22, y + 84, 17, w - 44, C_ON_VAR, sub);
}

static void draw_memory(const UiState *s)
{
    const UiCard *c = &s->cards[s->sel];
    const LoadReport *r = s->load;
    char sub[320];
    snprintf(sub, sizeof(sub), TR("%s en la memoria del Xbox"), c->title[0] ? c->title : c->file);
    top_bar(s, sub);

    if (!r || !r->ok) {
        gfx_rrect(40, 110, UI_W - 80, 120, 20, C_ERROR_BG);
        gfx_text(70, 130, 26, C_ERROR, "No se pudo cargar");
        gfx_text_fit(70, 172, 20, UI_W - 140, C_ON, r ? r->error : "sin datos");
        Hint h[] = {{"B", "Volver"}, {"+", "Salir"}};
        bottom_bar(h, 2);
        return;
    }

    /* fila de resúmenes */
    char v[64], d[96];
    int tw = (UI_W - 80 - 3 * 16) / 4, x = 40, y = 104;
    snprintf(v, sizeof(v), "%.1f MB", r->ram_used_kb / 1024.0);
    snprintf(d, sizeof(d), TR("de 64 MB  ·  imagen %u KB"), (unsigned)r->backed_kb);
    stat_tile(x, y, tw, "Memoria usada", v, d, 3);
    x += tw + 16;
    snprintf(v, sizeof(v), TR("%u de %u"), r->sections_loaded, r->sections_total);
    snprintf(d, sizeof(d), TR("%u las carga el juego después"), r->sections_later);
    stat_tile(x, y, tw, "Secciones cargadas", v, d, 0);
    x += tw + 16;
    snprintf(v, sizeof(v), TR("%u de %u"), r->sha_ok, r->sections_loaded);
    snprintf(d, sizeof(d), "%s", r->sha_bad ? TR("Algunas no coinciden con su firma") : TR("Coinciden con su firma"));
    stat_tile(x, y, tw, "Verificación SHA-1", v, d, r->sha_bad ? (r->sha_ok ? 2 : 1) : 0);
    x += tw + 16;
    snprintf(v, sizeof(v), "%u", r->nimports);
    snprintf(d, sizeof(d), TR("entrada 0x%08X"), (unsigned)r->entry);
    stat_tile(x, y, tw, "Llamadas al kernel", v, d, 3);

    /* barra: listas / datos / faltan */
    y = 244;
    gfx_rrect(40, y, UI_W - 80, 70, 20, C_SURF);
    int bx = 64, bw = 560, by = y + 22;
    unsigned tot = r->nimports ? r->nimports : 1;
    int wi = (int)(bw * r->n_impl / tot), wd = (int)(bw * r->n_data / tot), wp = (int)(bw * r->n_partial / tot);
    gfx_rrect(bx, by, bw, 26, 13, HEX(0x3B3320));
    gfx_rrect(bx, by, wi + wp + wd, 26, 13, HEX(0x37474F));
    gfx_rrect(bx, by, wi + wp, 26, 13, HEX(0x8D7A2E));
    gfx_rrect(bx, by, wi, 26, 13, C_GREEN_MID);
    char lg[64];
    int lx = bx + bw + 30;
    gfx_circle(lx + 8, by + 13, 8, C_GREEN_MID);
    snprintf(lg, sizeof(lg), TR("%u listas"), r->n_impl);
    lx += 24 + gfx_text(lx + 24, by + 1, 19, C_ON, lg) + 28;
    gfx_circle(lx + 8, by + 13, 8, HEX(0x8D7A2E));
    snprintf(lg, sizeof(lg), TR("%u parciales"), r->n_partial);
    lx += 24 + gfx_text(lx + 24, by + 1, 19, C_ON, lg) + 28;
    gfx_circle(lx + 8, by + 13, 8, HEX(0x78909C));
    snprintf(lg, sizeof(lg), TR("%u datos"), r->n_data);
    lx += 24 + gfx_text(lx + 24, by + 1, 19, C_ON, lg) + 28;
    gfx_circle(lx + 8, by + 13, 8, C_WARN);
    snprintf(lg, sizeof(lg), "%u %s", r->n_todo, r->n_todo == 1 ? TR("falta") : TR("faltan"));
    gfx_text(lx + 24, by + 1, 19, C_ON, lg);

    /* lista de importaciones */
    int px = 40, pw = 820;
    gfx_rrect(px, MEM_LIST_Y, pw, BOTBAR_Y - 20 - MEM_LIST_Y, 20, C_SURF);
    gfx_rect(px, MEM_LIST_Y + 10, pw, 40, C_SURF_HI);
    gfx_text(px + 24, MEM_LIST_Y + 18, 18, C_ON_VAR, "Ordinal");
    gfx_text(px + 120, MEM_LIST_Y + 18, 18, C_ON_VAR, "Función del kernel");
    gfx_text(px + 470, MEM_LIST_Y + 18, 18, C_ON_VAR, "Estado");
    gfx_text(px + 640, MEM_LIST_Y + 18, 18, C_ON_VAR, "Dirección");
    int ly = MEM_LIST_Y + 60;
    for (int i = s->load_scroll; i < (int)r->nimports && i < s->load_scroll + ui_memory_rows(); i++) {
        const LoadImport *im = &r->imports[i];
        if ((i - s->load_scroll) % 2) {
            gfx_rect(px, ly - 5, pw, MEM_ROW_H, HEX(0x232323));
        }
        char b[24];
        snprintf(b, sizeof(b), "%u", im->ordinal);
        gfx_text(px + 24, ly, 18, C_ON_VAR, b);
        gfx_text_fit(px + 120, ly, 18, 340, C_ON, im->name);
        if (im->kind == KX_IMPL) {
            chip(px + 470, ly - 2, "lista", C_GREEN_BG, C_GREEN);
        } else if (im->kind == KX_DATA) {
            chip(px + 470, ly - 2, "dato", HEX(0x263238), HEX(0xB0BEC5));
        } else if (im->kind == KX_PARTIAL) {
            chip(px + 470, ly - 2, "parcial (etapa 3)", HEX(0x3B3320), HEX(0xE0C060));
        } else {
            chip(px + 470, ly - 2, "falta (etapa 3)", C_WARN_BG, C_WARN);
        }
        snprintf(b, sizeof(b), "0x%08X", (unsigned)im->target);
        gfx_text(px + 640, ly, 18, C_ON_VAR, b);
        ly += MEM_ROW_H;
    }
    int rows = (int)r->nimports;
    if (rows > ui_memory_rows()) {
        int th = BOTBAR_Y - 20 - MEM_LIST_Y - 70;
        int bh = th * ui_memory_rows() / rows;
        int yy = MEM_LIST_Y + 60 + (th - bh) * s->load_scroll / (rows - ui_memory_rows());
        gfx_rrect(px + pw - 14, yy, 6, bh, 3, C_GREEN);
    }

    /* panel derecho: primeras instrucciones y siguiente paso */
    int rx = px + pw + 20, rw = UI_W - 40 - rx;
    gfx_rrect(rx, MEM_LIST_Y, rw, BOTBAR_Y - 20 - MEM_LIST_Y, 20, C_SURF);
    gfx_text(rx + 22, MEM_LIST_Y + 18, 20, C_ON, "Primeras instrucciones");
    gfx_text(rx + 22, MEM_LIST_Y + 46, 16, C_ON_VAR, "x86 en el punto de entrada");
    for (int row = 0; row < 4; row++) {
        char hex[32];
        snprintf(hex, sizeof(hex), "%02X %02X %02X %02X", r->entry_bytes[row * 4], r->entry_bytes[row * 4 + 1],
                 r->entry_bytes[row * 4 + 2], r->entry_bytes[row * 4 + 3]);
        gfx_text(rx + 22, MEM_LIST_Y + 80 + row * 28, 20, C_GREEN, hex);
    }
    gfx_rect(rx + 22, MEM_LIST_Y + 200, rw - 44, 1, C_OUTLINE);
    gfx_text(rx + 22, MEM_LIST_Y + 214, 18, C_ON, "Etapa 2c");
    gfx_text_fit(rx + 22, MEM_LIST_Y + 242, 16, rw - 44, C_ON_VAR, "A: ejecutar este código x86");
    gfx_text_fit(rx + 22, MEM_LIST_Y + 264, 16, rw - 44, C_ON_VAR, "en el intérprete.");

    Hint h[] = {{"B", "Volver"}, {"+", "Salir"}};
    bottom_bar(h, 2);
}

/* ---- etapa 2c: ejecución ---- */

#define RUN_LIST_Y 236
#define RUN_ROW_H  34

int ui_run_rows(void) { return (BOTBAR_Y - 20 - (RUN_LIST_Y + 56)) / RUN_ROW_H; }

static const char *run_state_text(RunState st, uint32_t *bg, uint32_t *fg)
{
    switch (st) {
    case RUN_ACTIVE: *bg = C_GREEN_BG; *fg = C_GREEN; return "Ejecutando";
    case RUN_THREAD_END: *bg = C_GREEN_BG; *fg = C_GREEN; return "Hilos terminados";
    case RUN_DEADLOCK: *bg = C_WARN_BG; *fg = C_WARN; return "Bloqueo";
    case RUN_CALL_LIMIT: *bg = C_WARN_BG; *fg = C_WARN; return "Límite de llamadas";
    case RUN_CPU_STOP: *bg = C_WARN_BG; *fg = C_WARN; return "Detenido";
    default: *bg = C_ERROR_BG; *fg = C_ERROR; return "Detenido por el juego";
    }
}

/* Las direcciones de vuelta en la pila de un hilo: valores dentro de la
 * imagen del XBE con una instrucción CALL justo antes. Dicen desde dónde
 * se llegó al código en el que está (para ver qué espera un juego). */
static bool is_ret_addr(const Vm *vm, uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo + 8 || v >= hi) {
        return false;
    }
    uint8_t b[8];
    if (!vm_read(vm, v - 7, b, 7)) {
        return false;
    }
    /* b[6] = v-1 ... b[0] = v-7 */
    if (b[2] == 0xE8) {
        return true; /* call rel32 */
    }
    if (b[1] == 0xFF && (b[2] & 0x38) == 0x10 && (b[2] & 0xC0) == 0x80) {
        return true; /* call [reg+disp32] */
    }
    if (b[1] == 0xFF && b[2] == 0x15) {
        return true; /* call [abs] */
    }
    if (b[4] == 0xFF && (b[5] & 0x38) == 0x10 && (b[5] & 0xC0) == 0x40) {
        return true; /* call [reg+disp8] */
    }
    if (b[5] == 0xFF && (b[6] & 0xF8) == 0xD0) {
        return true; /* call reg */
    }
    if (b[5] == 0xFF && (b[6] & 0x38) == 0x10 && (b[6] & 0xC0) == 0) {
        return true; /* call [reg] */
    }
    return false;
}

static int call_chain(const Kernel *k, const Vm *vm, uint32_t esp, uint32_t *out, int max)
{
    if (!k || !k->xbe_base) {
        return 0;
    }
    uint32_t lo = k->xbe_base, hi = lo + vm_rd32(vm, lo + 0x10C);
    int n = 0;
    for (int i = 0; i < 512 && n < max; i++) {
        uint32_t v;
        if (!vm_read(vm, esp + (uint32_t)i * 4, &v, 4)) {
            break;
        }
        if (is_ret_addr(vm, v, lo, hi)) {
            out[n++] = v;
        }
    }
    return n;
}

static const char *obj_kind(const Vm *vm, uint32_t o)
{
    uint8_t t = 0xFF;
    vm_read(vm, o, &t, 1);
    switch (t) {
    case 0: return "evento";
    case 1: return "evento s";
    case 2: return "mutex";
    case 5: return "semáforo";
    case 6: return "hilo";
    case 8:
    case 9: return "timer";
    default: return "obj";
    }
}

/* Cuadros del juego (flips) por segundo real y a qué velocidad va su reloj
 * (1.0 = como en un Xbox), medidos cada segundo. */
static void game_rate(const Runner *r, double *fps, double *speed)
{
    static struct timespec t0;
    static unsigned f0;
    static uint64_t g0;
    static double cf, cs;
    const HwStats *hs = hw_stats();
    uint64_t g = r && r->k ? r->k->now_ns : 0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    double dt = (double)(t.tv_sec - t0.tv_sec) + (double)(t.tv_nsec - t0.tv_nsec) / 1e9;
    if (t0.tv_sec == 0 || hs->flips < f0 || g < g0 || dt > 10.0) {
        t0 = t, f0 = hs->flips, g0 = g;
        cf = cs = 0;
    } else if (dt >= 1.0) {
        cf = (double)(hs->flips - f0) / dt;
        cs = (double)(g - g0) / 1e9 / dt;
        t0 = t, f0 = hs->flips, g0 = g;
    }
    *fps = cf;
    *speed = cs;
}

/* La pantalla del Xbox: lo que hay en la memoria de video que muestra. */
/* ---- el registro de rendimiento: cada ~5 s, lo mismo que se ve en la
 * pantalla del juego va a sdmc:/switch/XboxNX/rendimiento.txt (se empieza de
 * nuevo en cada arranque). Así se puede ver qué falla sin fotos. */
#ifdef __SWITCH__
#define DIAG_FILE "sdmc:/switch/XboxNX/rendimiento.txt"
#else
#define DIAG_FILE "rendimiento.txt"
#endif
static char g_diag[12000];
static size_t g_diag_n;
static bool g_diag_go; /* este dibujo se guarda */

static void diag_add(const char *t)
{
    if (!g_diag_go) {
        return;
    }
    size_t l = strlen(t);
    if (g_diag_n + l + 2 < sizeof(g_diag)) {
        memcpy(g_diag + g_diag_n, t, l);
        g_diag_n += l;
        g_diag[g_diag_n++] = '\n';
        g_diag[g_diag_n] = 0;
    }
}

static bool g_ovl_draw = true; /* sin los datos en pantalla, solo van al archivo */

static void ovl_text(int y, uint32_t col, const char *t)
{
    if (g_ovl_draw) {
        gfx_text_fit(24, y, 16, UI_W - 48, col, t);
    }
    diag_add(t);
}

static void diag_prof(const UiState *s)
{
    if (!g_diag_go) {
        return;
    }
    char t[200];
    int o = snprintf(t, sizeof(t), "Tiempo (%s):", clocks_short());
    for (int i = 0; i < PROF_N && o < (int)sizeof(t) - 20; i++) {
        o += snprintf(t + o, sizeof(t) - (size_t)o, "%s %s %u%%", i ? " ·" : "", prof_name((ProfPart)i),
                      (s->prof[i] + 5) / 10);
    }
    if (s->ui_async && o < (int)sizeof(t) - 40) {
        snprintf(t + o, sizeof(t) - (size_t)o, " · la pantalla aparte (núcleo 2): %u ms por dibujo", s->ui_ms);
    }
    diag_add(t);
}

/* Al empezar el dibujo: ¿toca guardar? */
static void diag_begin(void)
{
    static time_t last;
    time_t now = time(NULL);
    g_diag_go = now - last >= 5;
    if (g_diag_go) {
        last = now;
        g_diag_n = 0;
        g_diag[0] = 0;
    }
}

/* Al terminar: lo de este dibujo al archivo. */
static void diag_end(const UiState *s)
{
    if (!g_diag_go || !g_diag_n) {
        g_diag_go = false;
        return;
    }
    g_diag_go = false;
    static bool started;
    static long total;
    FILE *f = fopen(DIAG_FILE, started && total < (2l << 20) ? "a" : "w");
    if (!f) {
        return;
    }
    if (!started || total >= (2l << 20)) {
        total = 0;
        total += fprintf(f, "XboxNX v%s · registro de rendimiento (cada ~5 s)\n", s->version ? s->version : "?");
    }
    started = true;
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char ts[32] = "?";
    if (tm) {
        strftime(ts, sizeof(ts), "%H:%M:%S", tm);
    }
    total += fprintf(f, "\n=== %s ===\n%s", ts, g_diag);
    fclose(f);
}

/* ---- resumen.txt: una línea cada ~30 s con lo principal (para mandar
 * solo este archivo en vez de rendimiento.txt y perfil.txt) */
#ifdef __SWITCH__
#define SUM_FILE "sdmc:/switch/XboxNX/resumen.txt"
#else
#define SUM_FILE "resumen.txt"
#endif

/* v0.18.74: un contador que volvió a empezar (juego reiniciado) da su valor, no un número enorme. */
#define RDELTA(cur, prev) ((cur) >= (prev) ? (cur) - (prev) : (cur))

/* v0.20.24: cada tirón (más de 70 ms entre dos cuadros), y qué se hizo mientras */
typedef struct {
    uint64_t t, game, kf, sd, dec, pb, gpu, qw, ups, pbw, carga, esd, fren, fuera;
    unsigned cpuv, splits, draws, dpc;
} Foto;
static const Runner *g_tir_run;
static struct {
    time_t at;
    Foto d;
    char que[200]; /* v0.20.25: los de más de 250 ms, qué hacía el juego */
    struct { uint16_t ord, veces; uint32_t us; } sis[3]; /* v0.20.43: y las llamadas al sistema que más tardaron */
} g_tir[24];
static volatile unsigned g_tir_n, g_tir_mas;

static void tiron_flip(void)
{
    static Foto p;
    static uint64_t kns[K_ORDINAL_MAX]; /* v0.20.43 */
    static uint32_t kn[K_ORDINAL_MAX];
    const Runner *r = g_tir_run;
    const GpuStats *gs = gpu_stats();
    if (!r || !r->k) {
        p.t = 0;
        return;
    }
    uint64_t runs, waits;
    Foto f = {.t = prof_now_ns(), .game = r->k->now_ns, .kf = r->kfast, .sd = r->kns[219], .dec = r->cpu.st_t_dec, .gpu = gs->ns_busy,
              .qw = gs->ns_qwait, .ups = gs->upload_bytes, .cpuv = gs->vs_wait, .splits = gs->splits, .draws = gs->draws,
              .dpc = r->k->isrs_dpc, .carga = r->k->carga_ns, .esd = kio_async_waited(), .fren = hw_paced_ns(), .fuera = r->fuera_ns};
    hw_pfifo_stats(&runs, &f.pb, &waits, &f.pbw);
    if (p.t && f.t - p.t > 70000000u && f.t - p.t < 60000000000ull && f.game >= p.game) {
        unsigned n = g_tir_n;
        if (n < sizeof(g_tir) / sizeof(g_tir[0])) {
            g_tir[n].at = time(NULL);
            g_tir[n].d = (Foto){f.t - p.t, f.game - p.game, f.kf - p.kf, f.sd - p.sd, f.dec - p.dec, f.pb - p.pb, f.gpu - p.gpu, f.qw - p.qw,
                                f.ups - p.ups, f.pbw - p.pbw, f.carga - p.carga, f.esd - p.esd, f.fren - p.fren, f.fuera - p.fuera, f.cpuv - p.cpuv, f.splits - p.splits, f.draws - p.draws, f.dpc - p.dpc};
            g_tir[n].que[0] = 0;
            memset(g_tir[n].sis, 0, sizeof g_tir[n].sis);
            for (unsigned o = 0; o < K_ORDINAL_MAX; o++) {
                uint64_t us = (r->kns[o] - kns[o]) / 1000u;
                if (us >= 5000u && us < 60000000u) {
                    unsigned j = 0;
                    for (unsigned l = 1; l < 3; l++) {
                        j = g_tir[n].sis[l].us < g_tir[n].sis[j].us ? l : j;
                    }
                    if (us > g_tir[n].sis[j].us) {
                        uint32_t v = (uint32_t)(r->counts[o] - kn[o]);
                        g_tir[n].sis[j].ord = (uint16_t)o, g_tir[n].sis[j].us = (uint32_t)us;
                        g_tir[n].sis[j].veces = (uint16_t)(v < 65535u ? v : 65535u);
                    }
                }
            }
            if (f.t - p.t > 250000000u) {
                sampler_reciente((unsigned)((f.t - p.t) / 1000000u), g_tir[n].que, sizeof g_tir[n].que);
            }
            g_tir_n = n + 1;
        } else {
            g_tir_mas++;
        }
    }
    p = f;
    memcpy(kns, r->kns, sizeof(kns));
    for (unsigned o = 0; o < K_ORDINAL_MAX; o++) {
        kn[o] = (uint32_t)r->counts[o];
    }
}

static void tirones(FILE *f, double tps)
{
    unsigned n = g_tir_n, mas = g_tir_mas;
    if (n) {
        fprintf(f, "Tirones (más de 70 ms entre cuadros): %u\n", n + mas);
    }
    for (unsigned i = 0; i < n; i++) {
        const Foto *d = &g_tir[i].d;
        struct tm *tm = localtime(&g_tir[i].at);
        char ts[16] = "?";
        if (tm) {
            strftime(ts, sizeof(ts), "%H:%M:%S", tm);
        }
        fprintf(f, "  %s %4.0f ms · el juego avanzó %.0f ms · %u dibujos · push buffer %.0f ms (lo esperó %.0f) · hilo GPU %.0f ms (lo esperaron %.0f) · SD %.0f ms · "
                   "traducir %.0f ms · la hora %llu veces · texturas %.1f MB · %u dibujos sin pipeline · %u partes · %u ISR en un DPC · reloj adelantado %.0f ms · esperando a la SD %.0f, frenado %.0f, fuera del juego %.0f\n",
                ts, d->t / 1e6, d->game / 1e6, d->draws, d->pb / 1e6, d->pbw / 1e6, d->gpu / 1e6, d->qw / 1e6, d->sd / 1e6, (double)d->dec / tps * 1e3,
                (unsigned long long)d->kf, d->ups / 1048576.0, d->cpuv, d->splits, d->dpc, d->carga / 1e6, d->esd / 1e6, d->fren / 1e6, d->fuera / 1e6);
        if (g_tir[i].que[0]) {
            fprintf(f, "      %s\n", g_tir[i].que);
        }
        for (unsigned j = 0, ya = 0; j < 3; j++) {
            const KExport *e = g_tir[i].sis[j].us ? kernel_export(g_tir[i].sis[j].ord) : NULL;
            if (e) {
                fprintf(f, "%s %s %.0f ms (%u)", ya++ ? " ·" : "      sistema:", e->name, g_tir[i].sis[j].us / 1e3, g_tir[i].sis[j].veces);
            }
            if (j == 2 && ya) {
                fputc('\n', f);
            }
        }
    }
    g_tir_n = g_tir_mas = 0;
}

static void resumen_tick(const UiState *s, double fps, double spd)
{
    g_tir_run = s->run;
    hw_flip_hook = tiron_flip;
    static time_t last;
    static bool started;
    static uint64_t p_get, p_dec, p_all, p_kfast, p_rd, p_rdns, p_busy, p_sfl, p_sflns, p_why[5], p_cc, p_wait;
    static uint64_t p_af, p_abusy, p_askip, p_dn, p_dt;
    static unsigned p_flushes;
    static double fps_sum, spd_sum, fps_min = 1e9;
    static unsigned n;
    fps_sum += fps, spd_sum += spd, n++;
    if (fps < fps_min) {
        fps_min = fps;
    }
    time_t now = time(NULL);
    if (!last) {
        last = now;
    }
    if (now - last < 30) {
        return;
    }
    double dt = (double)(now - last);
    last = now;
    const Runner *r = s->run;
    const Cpu *c = &r->cpu;
    CpuJitStats js;
    cpu_jit_stats(&js);
    const GpuStats *gs = gpu_stats();
    uint64_t get = RDELTA(c->st_t_get, p_get), dec = RDELTA(c->st_t_dec, p_dec), all = RDELTA(c->st_t_all, p_all);
    uint64_t kf = RDELTA(r->kfast, p_kfast), rd = RDELTA(r->counts[219], p_rd), rdns = RDELTA(r->kns[219], p_rdns);
    uint64_t busy = RDELTA(gs->ns_busy, p_busy), sfl = RDELTA(gs->sflushes, p_sfl), sflns = RDELTA(gs->ns_sflush, p_sflns);
    p_get = c->st_t_get, p_dec = c->st_t_dec, p_all = c->st_t_all, p_kfast = r->kfast;
    p_rd = r->counts[219], p_rdns = r->kns[219], p_busy = gs->ns_busy, p_sfl = gs->sflushes, p_sflns = gs->ns_sflush;
    unsigned fl = RDELTA(js.flushes, p_flushes);
    p_flushes = js.flushes;
    uint64_t why[5], cc = RDELTA(c->st_ccall, p_cc), wait = RDELTA((gs->ns_qwait + gs->ns_sync), p_wait);
    for (int k = 0; k < 5; k++) {
        why[k] = RDELTA(gs->sfl_why[k], p_why[k]);
        p_why[k] = gs->sfl_why[k];
    }
    p_cc = c->st_ccall, p_wait = gs->ns_qwait + gs->ns_sync;
    const ApuStats *as = apu_stats();
    uint64_t af = RDELTA(as->frames, p_af), abusy = RDELTA(as->ns_busy, p_abusy), askip = RDELTA(as->skipped, p_askip);
    p_af = as->frames, p_abusy = as->ns_busy, p_askip = as->skipped;
    static unsigned p_draws, p_ups, p_merged;
    static uint64_t p_upb, p_nstex, p_nscall, p_mips;
    unsigned g_draws = RDELTA(gs->draws, p_draws), g_ups = RDELTA(gs->uploads, p_ups);
    unsigned g_merged = RDELTA(gs->merged, p_merged); /* v0.18.90 */
    p_merged = gs->merged;
    uint64_t g_upb = RDELTA(gs->upload_bytes, p_upb), g_ns_tex = RDELTA(gs->ns_tex, p_nstex), g_ns_call = RDELTA(gs->ns_call, p_nscall),
             g_mips = RDELTA(gs->mipmaps, p_mips);
    p_draws = gs->draws, p_ups = gs->uploads, p_upb = gs->upload_bytes, p_nstex = gs->ns_tex, p_nscall = gs->ns_call,
    p_mips = gs->mipmaps;
    char pfs[240];
    {
        static uint64_t p_busy, p_wait, p_t;
        uint64_t runs, busy, waits, waited, now = prof_now_ns();
        hw_pfifo_stats(&runs, &busy, &waits, &waited);
        double span = p_t && now > p_t ? (double)(now - p_t) : 30e9;
        if (hw_pfifo_on()) {
            static uint64_t p_sk, p_wk, p_pace;
            uint64_t sk = r->k ? r->k->skip_busy_total : 0;
            snprintf(pfs, sizeof(pfs), "su hilo %.0f%% ocupado, el juego lo esperó %.0f ms (y siguió sin esperarlo %.0f ms suyos), despertarlo %u veces · frenado %.0f ms",
                     100.0 * (double)RDELTA(busy, p_busy) / span, RDELTA(waited, p_wait) / 1e6, RDELTA(sk, p_sk) / 1e6,
                     (unsigned)RDELTA(hw_pfifo_wakes(), p_wk), RDELTA(hw_paced_ns(), p_pace) / 1e6);
            p_pace = hw_paced_ns();
            p_sk = sk;
            p_wk = hw_pfifo_wakes();
        } else {
            snprintf(pfs, sizeof(pfs), "en el hilo del juego");
        }
        p_busy = busy, p_wait = waited, p_t = now;
        (void)runs, (void)waits;
    }
    static unsigned p_skip, p_flips;
    unsigned g_skip = RDELTA(hw_stats()->frames_skipped, p_skip), g_flips = RDELTA(hw_stats()->flips, p_flips);
    p_skip = hw_stats()->frames_skipped, p_flips = hw_stats()->flips;
    static uint64_t p_rwait, p_rcopy;
    uint64_t g_ns_rwait = RDELTA(gs->ns_rwait, p_rwait), g_ns_rcopy = RDELTA(gs->ns_rcopy, p_rcopy);
    p_rwait = gs->ns_rwait, p_rcopy = gs->ns_rcopy;
    static unsigned p_fxb, p_fxc;
    static uint64_t p_fxd;
    unsigned g_fxb = RDELTA(gs->fsx_built, p_fxb), g_fxc = RDELTA(gs->fsx_cached, p_fxc);
    uint64_t g_fxd = RDELTA(gs->fsx_draws, p_fxd);
    p_fxb = gs->fsx_built, p_fxc = gs->fsx_cached, p_fxd = gs->fsx_draws;
    char gprof[480];
    gpu_prof_text(gprof, sizeof(gprof));
    static unsigned p_progs, p_pre;
    static uint64_t p_nsdraw, p_nsvbuf, p_nslink, p_nsread;
    unsigned g_progs = RDELTA(gs->vs_progs, p_progs), g_pre = RDELTA(gs->vs_pre, p_pre); /* v0.18.91 */
    p_pre = gs->vs_pre;
    uint64_t g_ns_draw = RDELTA(gs->ns_draw, p_nsdraw), g_ns_vbuf = RDELTA(gs->ns_vbuf, p_nsvbuf),
             g_ns_link = RDELTA(gs->ns_link, p_nslink), g_ns_read = RDELTA(gs->ns_read + gs->ns_rp, p_nsread);
    p_progs = gs->vs_progs, p_nsdraw = gs->ns_draw, p_nsvbuf = gs->ns_vbuf, p_nslink = gs->ns_link,
    p_nsread = gs->ns_read + gs->ns_rp;
    static uint64_t p_avp, p_spin, p_idle, p_ard;
    uint64_t a_now = kio_async_count(), ard = a_now >= p_ard ? RDELTA(a_now, p_ard) : a_now;
    p_ard = a_now;
    uint64_t avp = RDELTA(as->ns_vp, p_avp), spin = RDELTA(r->spin_skips, p_spin), idle = RDELTA(r->idle_skips, p_idle);
    p_avp = as->ns_vp, p_spin = r->spin_skips, p_idle = r->idle_skips;
    uint64_t dn = RDELTA(js.decodes, p_dn), dtk = RDELTA(js.dec_ticks, p_dt);
    p_dn = js.decodes, p_dt = js.dec_ticks;
    static uint64_t p_rch, p_rcm;
    uint64_t rc_ram, rc_hit, rc_miss;
    kio_cache_stats(&rc_ram, &rc_hit, &rc_miss);
    uint64_t rch = RDELTA(rc_hit, p_rch), rcm = RDELTA(rc_miss, p_rcm);
    p_rch = rc_hit, p_rcm = rc_miss;
    static uint64_t p_dcl, p_dcd, p_abn, p_abt; /* v0.20.66: abrir archivos del disco */
    uint64_t dcl, dcd, abn, abt;
    kio_nombres(&dcl, &dcd);
    kio_abrir_stats(&abn, &abt);
    const uint64_t ddl = RDELTA(dcl, p_dcl), ddd = RDELTA(dcd, p_dcd), dan = RDELTA(abn, p_abn), dat = RDELTA(abt, p_abt);
    p_dcl = dcl, p_dcd = dcd, p_abn = abn, p_abt = abt;
    double tps = js.ticks_per_s ? (double)js.ticks_per_s : 1e9;
    static char parche[320]; /* v0.20.27 */
    FILE *f = fopen(SUM_FILE, started ? "a" : "w");
    if (f) {
        if (!started) {
            fprintf(f, "XboxNX v%s · resumen (cada ~30 s: promedios de esos 30 s)\n", s->version ? s->version : "?");
            fprintf(f, "GPU: %s · Vulkan: %s\n", gpu_info(), vk_probe_info()); /* v0.18.93 */
            fprintf(f, "EEPROM: %s\n", kernel_eeprom_info());                  /* v0.20.0 */
            { /* v0.23.0 */
                char st[160];
                net_status(st, sizeof(st));
                fprintf(f, "Red: %s · Xbox Live: %s\n", st, kernel_live_info());
            }
            fprintf(f, "Relojes: %s\n", clocks_info()); /* v0.22.9 */
            fprintf(f, "Controles: %s (cambiaron %u veces) · enchufados en el Xbox: %X\n", s->mandos[0] ? s->mandos : "ninguno", s->mandos_cambios, usb_pads_puestos()); /* v0.20.60 */
            fprintf(f, "Pantalla directa: %s\n", gpu_direct_live() ? "sí" : gpu_direct_ready() ? "lista, todavía no" : "no");
        }
        started = true;
        if (strcmp(parche, parches_nota())) {
            snprintf(parche, sizeof(parche), "%s", parches_nota());
            fprintf(f, "%s\n", parche[0] ? parche : "(sin cambios en el código del juego)");
        }
        static unsigned clave = ~0u; /* v0.20.43 */
        bool color = s->run && s->run->k && s->run->k->video_color;
        unsigned ahora = hw_flip_min() * 2 + color;
        if (ahora != clave) {
            clave = ahora;
            fprintf(f, "Límite de FPS: %s · color de los videos: %s\n", hw_flip_min() >= 2 ? "30" : "no", color ? "de XboxNX" : "del juego");
        }
        { /* v0.20.47: la curva de brillo que pone el juego */
            static unsigned veces = ~0u;
            uint8_t c[768];
            unsigned v = hw_gamma(c);
            if (v != veces) {
                veces = v;
                fprintf(f, "Curva de brillo del juego: 64 sale %u, 128 sale %u, 192 sale %u (cambios: %u)\n", c[64 * 3 + 1], c[128 * 3 + 1], c[192 * 3 + 1], v);
            }
        }
        { /* v0.20.44: la caché del disco de este juego: si la perdió, la copia otra vez */
            static int antes = -1;
            bool vacia;
            int part = kio_cache(&vacia), cl = part * 2 + vacia;
            if (part && cl != antes) {
                fprintf(f, "Caché del juego en el disco: partición %d de %d%s\n", part - 2, K_CACHES, vacia ? ", vacía al abrir (es la primera vez, o llegaron otros juegos)" : ", la de antes");
            }
            antes = cl;
        }
        struct tm *tm = localtime(&now);
        char ts[16] = "?";
        if (tm) {
            strftime(ts, sizeof(ts), "%H:%M:%S", tm);
        }
        fprintf(f, "%s · %.1f FPS (mín %.1f) · juego %.0f%% · hilo del juego: CPU %u%% kernel %u%% audio %u%% GPU %u%% · "
                   "buscar bloque %.1f%% (decodificar %.1f%%) · JIT vaciado %u, código %.0f + %.0f MB%s · bloques %llu (%llu compartiendo) · "
                   "hilo GPU %.0f%% · leídas al momento %llu (%.0f ms; textura %llu software %llu todo %llu tamaño %llu sin lugar %llu) · "
                   "esperando a la GPU %.1f%% · lecturas %llu (%.1f ms c/u) · hora rápida %.0f/s · C desde el JIT %.0fk/s · rehechos %u (memoria), %u (x87), %u (flags) · prioridad rápida %llu · "
                   "pantalla %u ms · decodificados %llu (%.1f us c/u) · sonido: %.0f cuadros/s, ocupado %.0f%%, atrasado %.0f ms, "
                   "saltados %llu (voces %.0f%%, órdenes en cola %llu) · caché de lecturas: %.0f MB de la RAM y %.0f MB de la SD (%.0f MB guardados) · "
                   "archivos abiertos %llu (%.0f ms), carpetas leídas %llu (sin leerlas %llu) · "
                   "esperas acortadas %llu (por la hora %llu) · lecturas en segundo plano %llu · "
                   "push buffer: %s · cuadros sin dibujar %u de %u · GPU: %u dibujos (+%u juntados, %.0f ms en total, %.0f en GL, %.0f vértices), %u texturas subidas (%.0f MB, %.0f ms), %llu mipmaps, "
                   "%u programas nuevos (%u de los guardados, %.0f ms compilando), leer cuadros %.0f ms (esperando a la GPU %.0f, copiando %.0f), "
                   "shaders a la medida %u nuevos y %u de la SD (%.0f%% de los dibujos)\n%s%s",
                ts, n ? fps_sum / n : 0.0, fps_min < 1e8 ? fps_min : 0.0, n ? 100.0 * spd_sum / n : 0.0,
                (s->prof[PROF_CPU] + 5) / 10, (s->prof[PROF_KERNEL] + 5) / 10, (s->prof[PROF_APU] + 5) / 10,
                (s->prof[PROF_GPU] + 5) / 10, all ? 100.0 * (double)get / (double)all : 0.0,
                all ? 100.0 * (double)dec / (double)all : 0.0, fl, js.corre / 1048576.0, js.aparte / 1048576.0,
                js.grandes ? " en páginas grandes" : "", (unsigned long long)js.blocks,
                (unsigned long long)js.chained, 100.0 * (double)busy / (dt * 1e9), (unsigned long long)sfl, sflns / 1e6,
                (unsigned long long)why[0], (unsigned long long)why[1], (unsigned long long)why[2],
                (unsigned long long)why[3], (unsigned long long)why[4], 100.0 * (double)wait / (dt * 1e9), (unsigned long long)rd,
                rd ? rdns / 1e6 / (double)rd : 0.0, (double)kf / dt, (double)cc / dt / 1000.0,
                c->st_nogrp, c->st_x87miss, c->st_flret, (unsigned long long)r->kfast_ps, s->ui_ms,
                (unsigned long long)dn, dn ? (double)dtk / tps * 1e6 / (double)dn : 0.0, (double)af / dt,
                100.0 * (double)abusy / (dt * 1e9), as->lag_ns / 1e6, (unsigned long long)askip,
                100.0 * (double)avp / (dt * 1e9), (unsigned long long)as->queued, rch / 1048576.0, rcm / 1048576.0, rc_ram / 1048576.0,
                (unsigned long long)dan, dat / 1e6, (unsigned long long)ddl, (unsigned long long)ddd,
                (unsigned long long)idle, (unsigned long long)spin, (unsigned long long)ard, pfs, g_skip, g_flips, g_draws, g_merged,
                g_ns_draw / 1e6, g_ns_call / 1e6, g_ns_vbuf / 1e6, g_ups, g_upb / 1048576.0, g_ns_tex / 1e6,
                (unsigned long long)g_mips, g_progs, g_pre, g_ns_link / 1e6, g_ns_read / 1e6, g_ns_rwait / 1e6, g_ns_rcopy / 1e6,
                g_fxb, g_fxc, g_draws ? 100.0 * (double)g_fxd / g_draws : 0.0, gprof, gprof[0] ? "\n" : "");
        {
            /* v0.18.94: las funciones del kernel más llamadas en estos 30 s
             * (la intro iba a 5 FPS con el juego en el kernel ~40%) */
            static uint32_t prev[K_ORDINAL_MAX];
            const Runner *rr = s->run;
            if (rr) {
                unsigned best[8] = {0};
                uint32_t bn[8] = {0};
                for (unsigned o = 1; o < K_ORDINAL_MAX; o++) {
                    uint32_t d = RDELTA(rr->counts[o], prev[o]);
                    prev[o] = rr->counts[o];
                    for (int j = 0; j < 8; j++) {
                        if (d > bn[j]) {
                            memmove(&best[j + 1], &best[j], (size_t)(7 - j) * sizeof(best[0]));
                            memmove(&bn[j + 1], &bn[j], (size_t)(7 - j) * sizeof(bn[0]));
                            best[j] = o, bn[j] = d;
                            break;
                        }
                    }
                }
                if (bn[0]) {
                    fprintf(f, "kernel en estos 30 s:");
                    for (int j = 0; j < 8 && bn[j]; j++) {
                        const KExport *ke = kernel_export(best[j]);
                        fprintf(f, " %s×%u", ke ? ke->name : "?", bn[j]);
                    }
                    static unsigned pwz, pde;
                    static uint64_t pdn;
                    unsigned wz = rr->k ? rr->k->waits_zero : 0, de = rr->k ? rr->k->dsp_esperas : 0;
                    uint64_t dn = rr->k ? rr->k->dsp_ns : 0;
                    if (de < pde || dn < pdn) {
                        pde = 0, pdn = 0; /* otro juego */
                    }
                    fprintf(f, " · esperas de plazo 0 sin cumplir %u · esperas a la GPU preguntando: %u · al DSP del sonido: %u (%llu ms)\n", wz - pwz, rr->k ? rr->k->sondeos : 0, de - pde, (unsigned long long)((dn - pdn) / 1000000u));
                    pwz = wz, pde = de, pdn = dn;
                }
                if (rr->k) { /* v0.20.35: en qué hilo se va el tiempo, y dónde esperan */
                    static uint64_t p_ins[K_MAX_THREADS];
                    static const char *const ks[] = {"libre", "listo", "corre", "espera", "terminó"};
                    fprintf(f, "Hilos (millones de instrucciones):");
                    for (int i = 0; i < K_MAX_THREADS; i++) {
                        const KThread *t = &rr->k->threads[i];
                        uint64_t d = RDELTA(t->instructions, p_ins[i]);
                        p_ins[i] = t->instructions;
                        if (t->state != KT_FREE && !t->system && (d > 1000000u || t->state == KT_READY)) {
                            fprintf(f, " h%d (prioridad %d, inicio %08X, %s) %.0f;", i + 1, t->priority, (unsigned)t->start,
                                    (unsigned)t->state < 5 ? ks[t->state] : "?", d / 1e6);
                        }
                    }
                    fprintf(f, " · dan vueltas en:");
                    for (int j = 0; j < 8; j++) {
                        if (rr->spin_cnt[j]) {
                            fprintf(f, " %08X (h%u)×%u", (unsigned)rr->spin_who[j], rr->spin_th[j], (unsigned)rr->spin_cnt[j]);
                        }
                    }
                    fprintf(f, "\n");
                    static uint32_t dicho[8]; /* el código de cada sitio, una vez */
                    for (int j = 0; j < 8; j++) {
                        if (rr->spin_cnt[j] < 100 || dicho[j] == rr->spin_who[j]) {
                            continue;
                        }
                        dicho[j] = rr->spin_who[j];
                        fprintf(f, "  %08X:", (unsigned)dicho[j]);
                        for (uint32_t b = 0; b < 64; b++) {
                            const uint8_t *h = vm_host(rr->cpu.vm, dicho[j] - 16 + b);
                            fprintf(f, h ? "%s%02X" : "%s??", b == 16 ? " | " : "", h ? *h : 0);
                        }
                        fprintf(f, "\n");
                    }
                }
            }
        }
        if (s->run && s->run->k) { /* v0.20.77: cuánto pasa el juego preguntando si ya toca, y cómo terminan esas preguntas */
            static uint64_t p_pn, p_sn;
            static unsigned p_po, p_ps, p_pp, p_pj;
            const Kernel *kk = s->run->k;
            fprintf(f, "Esperando a preguntas: %.1f s de estos 30 · había otro hilo %u, leyendo la SD %u, el push buffer en marcha %u, saltó al próximo aviso %u (%.1f s del juego)\n",
                    (double)RDELTA(kk->pregunta_ns, p_pn) / 1e9, RDELTA(kk->preg_otro, p_po), RDELTA(kk->preg_sd, p_ps), RDELTA(kk->preg_pb, p_pp),
                    RDELTA(kk->preg_salto, p_pj), (double)RDELTA(kk->salto_ns, p_sn) / 1e9);
            p_pn = kk->pregunta_ns, p_sn = kk->salto_ns, p_po = kk->preg_otro, p_ps = kk->preg_sd, p_pp = kk->preg_pb, p_pj = kk->preg_salto;
        }
        if (gpu_vulkan()) { /* v0.21.0 */
            static unsigned p_ru, p_rk;
            unsigned ru = RDELTA(sw_pk_reused(), p_ru), rk = RDELTA(gs->vk_reused, p_rk);
            p_ru = sw_pk_reused(), p_rk = gs->vk_reused;
            fprintf(f, "Relojes: %s\n", clocks_info()); /* v0.22.9 */
            fprintf(f, "Controles: %s (cambiaron %u veces) · enchufados en el Xbox: %X\n", s->mandos[0] ? s->mandos : "ninguno", s->mandos_cambios, usb_pads_puestos()); /* v0.20.60 */
            tirones(f, tps);
            char gp[512]; /* v0.20.22 */
            gpu_perf_text(gp, sizeof(gp));
            if (gp[0]) {
                fprintf(f, "%s\n", gp);
            }
            { /* v0.20.23 */
                static unsigned p_tc, p_fr;
                static uint64_t p_tb;
                unsigned fr = RDELTA(hw_stats()->flips, p_fr), tc = RDELTA(gs->tex_checks, p_tc);
                uint64_t tb = RDELTA(gs->tex_check_bytes, p_tb);
                p_fr = hw_stats()->flips, p_tc = gs->tex_checks, p_tb = gs->tex_check_bytes;
                fprintf(f, "Texturas revisadas por cuadro: %.0f, %.1f MB\n", (double)tc / (fr ? fr : 1), tb / 1048576.0 / (fr ? fr : 1));
            }
            fprintf(f, "Vértices repetidos en el cuadro: %u dibujos ya los tenían armados, %u ya en la GPU · dibujos de mapas de sombras (todavía no se hacen): %u\n",
                    ru, rk, sw_sombras());
            { /* v0.20.29 */
                static SoundStats p;
                static uint64_t p_dm, p_yh; /* v0.20.67 */
                SoundStats q;
                sound_stats(&q);
                double seg = RDELTA(q.salio, p.salio) / 48000.0;
                fprintf(f, "Sonido: %.1f s con sonido y %.1f callado · repetido %.1f%%, saltado %.1f%% · %u empalmes, %u de apuro · tocado %.1f%% más despacio · perdido %.0f ms · por su cuenta %.0f ms, ya hechos %.0f ms\n", seg,
                        RDELTA(q.callado, p.callado) / 48000.0, seg > 0 ? RDELTA(q.repetido, p.repetido) / 480.0 / seg : 0.0,
                        seg > 0 ? RDELTA(q.saltado, p.saltado) / 480.0 / seg : 0.0, RDELTA(q.empalmes, p.empalmes),
                        RDELTA(q.forzados, p.forzados), seg > 0 ? (double)(q.alargado - p.alargado) / 480.0 / seg : 0.0,
                        RDELTA(q.perdido, p.perdido) / 48.0, RDELTA(apu_stats()->de_mas, p_dm) / 1.5, RDELTA(apu_stats()->ya_hechos, p_yh) / 1.5);
                ApuPicos pk; /* v0.20.68 */
                apu_picos(&pk);
                fprintf(f, "Sonido, los picos: %.1f s con el volumen bajado para que quepa (el más alto, %.2f veces el máximo) · huecos en una voz: %u · veces que se esperó a que el juego la soltara: %u\n",
                        pk.bajados / 1500.0, pk.pico / 100.0, pk.huecos, pk.esperas);
                static unsigned p_vid; /* v0.20.69 */
                if (hw_stats()->videos != p_vid) {
                    fprintf(f, "Capa de video: %u imágenes\n", RDELTA(hw_stats()->videos, p_vid));
                    p_vid = hw_stats()->videos;
                }
                p_dm = apu_stats()->de_mas, p_yh = apu_stats()->ya_hechos;
                p = q;
            }
            { /* v0.20.26 */
                static unsigned p_fh, p_fp, p_fc, p_vib, p_ced, p_vm, p_vsk, p_ham, p_imp, p_pas;
                unsigned fp, fc, fh = sw_fijos(&fp, &fc), vib = nc_pad_rumble_n(), ced = s->run && s->run->k ? s->run->k->cedidos : 0;
                unsigned ham = s->run && s->run->k ? s->run->k->hambrientos : 0, imp = s->run && s->run->k ? s->run->k->impulsos : 0;
                unsigned pas = s->run && s->run->k ? s->run->k->pasadas : 0;
                unsigned vm = nc_pad_rumble_msgs();
                uint16_t vg = 0, vc = 0;
                nc_pad_rumble(0, &vg, &vc);
                fprintf(f, "Modelos que no cambian: %u dibujos sin convertirlos, %u guardados, %u cambiados · turnos cedidos mientras esperaba a la GPU: %u; a hilos que llevaban mucho sin correr: %u (y %u por delante) · esperas a la GPU que ya habían pasado: %u · errores que lanzó y atrapó el juego: %u (el último: %s) · vibración: %u avisos del juego, %u cambios (ahora %u y %u) · %u dibujos dejados para cuando su efecto esté listo\n",
                        RDELTA(fh, p_fh), RDELTA(fp, p_fp), RDELTA(fc, p_fc), RDELTA(ced, p_ced), RDELTA(ham, p_ham), RDELTA(imp, p_imp), RDELTA(pas, p_pas), s->run && s->run->k ? s->run->k->excepciones : 0, s->run && s->run->k && s->run->k->excepcion[0] ? s->run->k->excepcion : "ninguno", RDELTA(vm, p_vm), RDELTA(vib, p_vib), vg, vc,
                        RDELTA(gs->vs_skip, p_vsk));
                p_vm = vm, p_vsk = gs->vs_skip;
                p_fh = fh, p_fp = fp, p_fc = fc, p_vib = vib, p_ced = ced, p_ham = ham, p_imp = imp, p_pas = pas;
            }
            static unsigned p_vsd, p_vsw, p_vdr;
            unsigned a = RDELTA(gs->vs_draws, p_vsd), b = RDELTA(gs->vs_wait, p_vsw), c = RDELTA(gs->draws, p_vdr);
            p_vsd = gs->vs_draws, p_vsw = gs->vs_wait, p_vdr = gs->draws;
            float sx, sy;
            res_escala((int)s->res_paso, s->wide, &sx, &sy);
            static unsigned p_ade;
            static uint64_t p_adn;
            const Kernel *kk = s->run ? s->run->k : NULL; /* v0.20.52: kps_adelanta_flip */
            unsigned ad = RDELTA(kk ? kk->adelantos : 0, p_ade);
            uint64_t an = RDELTA(kk ? kk->adelanto_ns : 0, p_adn);
            p_ade = kk ? kk->adelantos : 0, p_adn = kk ? kk->adelanto_ns : 0;
            fprintf(f, "Vulkan · se dibuja a %.0fx%.0f%s · vértices en la gráfica: %u de %u dibujos, %u en la CPU mientras se compilaban · programas %u (%u de otras veces, %u sin traducir) · "
                       "vblank adelantado a la gráfica: %u veces (%.0f ms del juego)\n",
                    640 * sx, 480 * sy, s->detalle ? ", texturas nítidas" : "", a, c, b, gs->vs_progs, gs->vs_known, gs->vs_bad, ad, (double)an / 1e6);
            if (gpu_stats()->aire) { /* v0.20.75 */
                fprintf(f, "Efectos de cámara que no se dibujan (aire caliente y suavizado): %u veces\n", gpu_stats()->aire);
            }
            if (hd_modo_actual()) { /* v0.20.74 */
                HdStats q;
                hd_stats(&q);
                fprintf(f, "Texturas HD%s: %u hechas desde que empezó (%u del paquete, que trae %u), %.0f ms cada una en su hilo, %u esperando · %u originales guardadas\n",
                        hd_modo_actual() == HD_GUARDA ? ", guardando" : "", q.hechas, q.paquete, q.en_paquete, q.hechas ? (double)q.ns / 1e6 / q.hechas : 0.0, q.en_cola, q.guardadas);
            }
        }
        fclose(f);
    }
    fps_sum = spd_sum = 0, n = 0, fps_min = 1e9;
}

/* Al salir (la CPU ya parada): las instrucciones x86 que el JIT no traduce
 * y se hacen en C, las más usadas, al final de resumen.txt. */
void ui_resumen_exit(Runner *r)
{
    if (!r || !r->cpu.vm) {
        return;
    }
    CpuProfile pf;
    cpu_profile_w(&r->cpu, &pf, sampler_hits);
    CpuJitStats js;
    cpu_jit_stats(&js);
    FILE *f = fopen(SUM_FILE, "a");
    if (!f) {
        return;
    }
    /* pesado por el tiempo (muestras del hilo principal en cada bloque) */
    fprintf(f, "Al salir · bloques del JIT con alguna instrucción en C: %.1f%% del tiempo del JIT",
            pf.insns ? 100.0 * (double)pf.slow / (double)pf.insns : 0.0);
    for (unsigned t = 0; t < pf.n; t++) {
        char nm[48];
        cpu_profile_name(pf.op[t], nm, sizeof(nm));
        fprintf(f, " · %s %.1f%%", nm, pf.insns ? 100.0 * (double)pf.count[t] / (double)pf.insns : 0.0);
    }
    fprintf(f, "\n");
    { /* los bloques con más tiempo: su EIP, % y 48 bytes de código (para verlos en la PC) */
        uint32_t te[12], tc[12];
        uint64_t tt = 0;
        unsigned tn = sampler_top(12, te, tc, &tt);
        for (unsigned j = 0; j < tn; j++) {
            uint8_t by[48];
            memset(by, 0, sizeof(by));
            vm_read(r->cpu.vm, te[j], by, sizeof(by));
            fprintf(f, "Bloque %08X %5.2f%% ", (unsigned)te[j], tt ? 100.0 * tc[j] / (double)tt : 0.0);
            for (unsigned q = 0; q < sizeof(by); q++) {
                fprintf(f, "%02X", by[q]);
            }
            fprintf(f, "\n");
        }
    }
    fprintf(f, "Al salir · decodificados %llu bloques, %.1f us c/u, el más lento %.2f ms\n", (unsigned long long)js.decodes,
            js.decodes ? (double)js.dec_ticks / (double)(js.ticks_per_s ? js.ticks_per_s : 1) * 1e6 / (double)js.decodes : 0.0,
            (double)js.dec_max / (double)(js.ticks_per_s ? js.ticks_per_s : 1) * 1e3);
    /* v0.18.87: cómo terminó y las funciones del kernel que el juego llamó
     * y no están hechas (devuelven 0): lo primero que mirar si otro juego falla */
    if (r->end[0]) {
        fprintf(f, "Al salir · el juego terminó: %s\n", r->end);
    }
    { /* v0.20.55 */
        const char *foto;
        unsigned su = apu_sueltas(&foto);
        if (su || (r->k && r->k->voces_nulas)) {
            fprintf(f, "Al salir · sonido: %u veces una voz suelta en una lista (%s) · %u avisos de una voz que el juego no tiene\n", su, foto,
                    r->k ? r->k->voces_nulas : 0);
        }
    }
    if (r->k && r->k->vm && r->k->vm->rev) { /* v0.20.56 */
        char m[512];
        kmm_diag(r->k, m, sizeof(m));
        fprintf(f, "Al salir · memoria: %s · pilas devueltas %u\n", m, r->k->enterrados);
        fprintf(f, "Al salir · la gráfica y la memoria que el juego suelta: %u copias tarde que no se hicieron, %u esperas por una textura\n",
                gpu_ram_tarde(), gpu_ram_esperas()); /* v0.20.57 */
    }
    if (r->k && r->k->vm && r->k->xbe_base) { /* v0.20.0: qué juego era y hasta dónde llegó */
        uint32_t cert = vm_rd32(r->k->vm, r->k->xbe_base + 0x118);
        const HwStats *h = hw_stats();
        const char *hasta = h->flips >= 300   ? "dibujó más de 300 cuadros"
                            : h->flips        ? "dibujó unos pocos cuadros"
                            : h->av_modes     ? "puso el modo de video, sin terminar ningún cuadro"
                            : r->ncalls > 100 ? "arrancó, sin video"
                                              : "casi no arrancó";
        fprintf(f, "Al salir · compatibilidad: Title ID %08X · %s · %u cuadros, %llu dibujos, %.1f s del juego\n",
                cert ? (unsigned)vm_rd32(r->k->vm, cert + 8) : 0u, hasta, h->flips, (unsigned long long)h->total_draws,
                r->k->now_ns / 1e9);
    }
    if (r->k && r->k->vm) { /* v0.18.88 */
        const Vm *vm = r->k->vm;
        if (vm->flat) {
            fprintf(f, "Al salir · memoria plana (fastmem): sí, %u tramos%s", vm->nruns,
                    vm->flat_fails ? "" : "\n");
            if (vm->flat_fails) {
                fprintf(f, ", %u no entraron (el JIT siguió sin ella)\n", vm->flat_fails);
            }
        } else {
            fprintf(f, "Al salir · memoria plana (fastmem): no (%s)\n", vm->flat_why[0] ? vm->flat_why : "?");
        }
    }
    if (r->k) {
        unsigned nm = 0;
        for (unsigned ord = 1; ord < K_ORDINAL_MAX; ord++) {
            const KExport *ke = kernel_export(ord);
            if (!ke || ke->kind == KX_DATA || r->k->impl[ord] || !r->counts[ord]) {
                continue;
            }
            fprintf(f, "%s %s×%llu", nm++ ? " ·" : "Al salir · funciones del kernel sin hacer que el juego llamó:", ke->name,
                    (unsigned long long)r->counts[ord]);
        }
        if (nm) {
            fprintf(f, "\n");
        }
        /* v0.18.89 (de la 0.18.86.4): las hechas a medias que llamó */
        unsigned np = 0;
        for (unsigned ord = 1; ord < K_ORDINAL_MAX; ord++) {
            if (!r->k->impl[ord] || !r->counts[ord] || !kernel_is_partial(ord)) {
                continue;
            }
            const KExport *ke = kernel_export(ord);
            fprintf(f, "%s %s×%llu", np++ ? " ·" : "Al salir · respuestas parciales del kernel que el juego llamó:",
                    ke ? ke->name : "?", (unsigned long long)r->counts[ord]);
        }
        if (np) {
            fprintf(f, "\n");
        }
    }
    fprintf(f, "Al salir · la hora sin salir de la CPU %llu veces; quién la pide:", (unsigned long long)r->kfast);
    for (unsigned j = 0; j < 8; j++) {
        if (r->kf_n[j]) {
            fprintf(f, " %08X×%llu", (unsigned)r->kf_who[j], (unsigned long long)r->kf_n[j]);
        }
    }
    fprintf(f, "; quién llamó a esa función:");
    for (unsigned j = 0; j < 8; j++) {
        if (r->kf_n2[j]) {
            fprintf(f, " %08X×%llu", (unsigned)r->kf_who2[j], (unsigned long long)r->kf_n2[j]);
        }
    }
    fprintf(f, "\n");
    /* gráficos: qué pide leer lo dibujado al momento, y los dibujos sin destino */
    const GpuStats *gs = gpu_stats();
    const SwStats *sw = sw_stats();
    {
        const HwStats *hs = hw_stats();
        fprintf(f, "Al salir · pruebas de visibilidad: %u encendidas, %u apagadas, %u borradas, %u informes (%u con 0 píxeles, "
                   "%u sin DMA), el último %u píxeles; tras el último apagado:",
                hs->zpass_on, hs->zpass_off, hs->zpass_tests, hs->reports, hs->reports_zero, hs->reports_noinst,
                (unsigned)hs->report_last);
        for (unsigned j = 0; j < hs->after_n && j < 8; j++) {
            fprintf(f, " %X:%04X=%08X", (unsigned)(hs->after_off[j][0] >> 16), (unsigned)(hs->after_off[j][0] & 0xFFFF),
                    (unsigned)hs->after_off[j][1]);
        }
        if (gs->zp_reports) { /* v0.22.7 */
            fprintf(f, " · Vulkan: %u contestadas (%u tapadas, %u sin medir), %.1f ms cada una", gs->zp_reports, gs->zp_zero,
                    gs->zp_blind, (double)gs->zp_ns / 1e6 / gs->zp_reports);
        }
        fprintf(f, "\n");
    }
    fprintf(f, "Al salir · gráficos: texturas con swizzle tomadas de lo dibujado %llu · ",
            (unsigned long long)gpu_stats()->swz_direct);
    fprintf(f, "superficies de otro ancho en la misma dirección (ya sin leer) %llu · ", (unsigned long long)gs->surf_alias);
    fprintf(f, "cuadros terminados con otro destino puesto %u (se mostró la última pantalla) · ", hw_stats()->flip_other);
    fprintf(f, "avisos de progreso de la GPU (PATT_COLOR0) %u · ", hw_stats()->patt);
    fprintf(f, "órdenes rotas en la cola de la GPU %u, dibujos perdidos %u · ", gs->q_bad, gs->mt_lost);
    fprintf(f, "texturas con mipmaps %llu · anisotropía del driver %ux · dibujos de puntos o líneas %llu · ",
            (unsigned long long)gs->mipmaps, gs->aniso_max, (unsigned long long)gs->points_lines);
    fprintf(f, "superficies cambiadas de tamaño %llu (ej. %08X de %ux%u%s a %ux%u%s), echadas por falta de lugar %llu · ",
            (unsigned long long)gs->sfl_why[3], (unsigned)gs->sfl_chg_pa, (unsigned)(gs->sfl_chg_old >> 16),
            (unsigned)(gs->sfl_chg_old & 0x7FFF), (gs->sfl_chg_old & 0x8000) ? " swz" : "",
            (unsigned)(gs->sfl_chg_new >> 16), (unsigned)(gs->sfl_chg_new & 0x7FFF),
            (gs->sfl_chg_new & 0x8000) ? " swz" : "", (unsigned long long)gs->sfl_why[4]);
    fprintf(f, "leídas al momento %llu (textura %llu, software %llu, todo %llu, otro %llu); "
               "ejemplo de textura %08X fmt %X %ux%u %s sobre superficie %08X %ux%u pitch %u · "
               "sin destino %u (formato %u, pitch %u, swizzle %u fmt %X, sin color %u, recorte %u, memoria %u)\n",
            (unsigned long long)gs->sflushes, (unsigned long long)gs->sfl_why[0], (unsigned long long)gs->sfl_why[1],
            (unsigned long long)gs->sfl_why[2], (unsigned long long)gs->sfl_why[3], (unsigned)gs->sfl_tex_addr,
            (unsigned)gs->sfl_tex_fmt, (unsigned)(gs->sfl_tex_wh >> 16), (unsigned)(gs->sfl_tex_wh & 0xFFFF),
            gs->sfl_tex_linear ? "lineal" : "swizzle", (unsigned)gs->sfl_surf_pa, (unsigned)(gs->sfl_surf_wh >> 16),
            (unsigned)(gs->sfl_surf_wh & 0xFFFF), (unsigned)gs->sfl_surf_pitch, sw->no_target, sw->no_target_n[1],
            sw->no_target_n[2], sw->no_target_n[3], (unsigned)sw->no_target_swz_fmt, sw->no_target_n[4],
            sw->no_target_n[5], sw->no_target_n[6]);
    fclose(f);
}

void ui_direct_tick(const UiState *s, double *fps, double *speed)
{
    game_rate(s->run, fps, speed);
    resumen_tick(s, *fps, *speed);
}

/* ---- v0.20.0: el menú encima del juego ---- */

#define MENU_X 140
#define MENU_Y 60
#define MENU_W 1000
#define MENU_H 600
#define MENU_TAB_W 220
#define MENU_ROW_H 41 /* v0.20.56: caben 11 */
static const char *const k_menu_tabs[UI_MENU_TABS] = {"General", "Controles", "Pantalla", "Audio", "Red", "Sistema"};

bool ui_menu_at(const UiState *s, int x, int y, int *tab, int *row)
{
    *tab = *row = -1;
    if (x < MENU_X || x >= MENU_X + MENU_W || y < MENU_Y || y >= MENU_Y + MENU_H) {
        return false;
    }
    int ry = y - (MENU_Y + 84);
    if (x < MENU_X + MENU_TAB_W) {
        int t = ry / 56;
        *tab = ry >= 0 && t < UI_MENU_TABS ? t : -1;
    } else {
        int r = ry / MENU_ROW_H;
        *row = ry >= 0 && r < s->menu_n ? r : -1;
    }
    return true;
}

/* la parte izquierda del valor de la fila elegida: "<" */
bool ui_menu_less(const UiState *s, int x)
{
    const UiMenuRow *r = &s->menu_rows[s->menu_row];
    char v[96];
    snprintf(v, sizeof(v), "<  %s  >", r->value);
    int w = gfx_text_width(18, v), right = MENU_X + MENU_W - 24 - 18;
    return r->on && !r->action && r->value[0] && x >= right - w - 24 && x < right - w / 2;
}

static void draw_menu(const UiState *s)
{
    bool jugando = s->screen == UI_RUN && s->run && s->run->state == RUN_ACTIVE;
    const Gfx g = *gfx_get(); /* v0.20.81: sube hasta su sitio */
    const int sube = (int)(46 * (1 - avance(A.t_menu, 0, 240)));
    gfx_rect(0, 0, UI_W, UI_H, WITH_ALPHA(HEX(0x000000), 150));
    gfx_target(g.px + (size_t)sube * (size_t)g.stride, g.w, g.h - sube, g.stride);
    gfx_rrect(MENU_X, MENU_Y, MENU_W, MENU_H, 24, C_BG);
    gfx_rrect_outline(MENU_X, MENU_Y, MENU_W, MENU_H, 24, 2, C_OUTLINE);
    app_logo(MENU_X + 24, MENU_Y + 20, 44);
    gfx_text(MENU_X + 82, MENU_Y + 18, 26, C_ON, jugando ? "Menú" : "Configuración");
    gfx_text_fit(MENU_X + 82, MENU_Y + 48, 16, 700, C_ON_VAR, jugando ? "El juego está en pausa" : "Se guarda sola, y vale para todos los juegos");
    if (A.t_menu == A.ms) {
        A.tab_y = (float)(s->menu_tab * 56), A.menu_y = (float)(s->menu_row * MENU_ROW_H);
    }
    hacia(&A.tab_y, (float)(s->menu_tab * 56), 45);
    hacia(&A.menu_y, (float)(s->menu_row * MENU_ROW_H), 38);
    gfx_rrect(MENU_X + 16, MENU_Y + 84 + (int)A.tab_y, MENU_TAB_W - 32, 48, 24, C_GREEN_BG);
    for (int t = 0; t < UI_MENU_TABS; t++) {
        int y = MENU_Y + 84 + t * 56;
        gfx_text(MENU_X + 38, y + 12, 21, t == s->menu_tab ? C_GREEN : C_ON, k_menu_tabs[t]);
    }
    int x = MENU_X + MENU_TAB_W, w = MENU_W - MENU_TAB_W - 24;
    if (s->menu_row >= 0 && s->menu_row < s->menu_n) {
        const int y = MENU_Y + 84 + (int)A.menu_y;
        gfx_rrect(x, y, w, MENU_ROW_H - 4, 12, C_SURF_TOP);
        gfx_rrect_outline(x, y, w, MENU_ROW_H - 4, 12, 2, s->menu_rows[s->menu_row].on ? C_GREEN : C_OUTLINE);
    }
    for (int i = 0; i < s->menu_n && i < UI_MENU_ROWS; i++) {
        const UiMenuRow *r = &s->menu_rows[i];
        int y = MENU_Y + 84 + i * MENU_ROW_H;
        bool sel = i == s->menu_row;
        gfx_text_fit(x + 18, y + 8, 19, r->value[0] ? 300 : w - 36, r->on ? C_ON : C_ON_VAR, r->label);
        if (r->value[0]) {
            char v[200];
            bool arrows = sel && r->on && !r->action;
            snprintf(v, sizeof(v), "%s%s%s", arrows ? "<  " : "", r->value, arrows ? "  >" : "");
            int tw = gfx_text_width(18, v), max = w - 350;
            gfx_text_fit(tw > max ? x + 332 : x + w - 18 - tw, y + 9, 18, max, r->on ? C_GREEN : C_ON_VAR, v);
        }
    }
    if (s->menu_note[0]) {
        gfx_text_fit(x + 18, MENU_Y + MENU_H - 56, 14, w - 36, C_ON_VAR, s->menu_note);
    }
    gfx_text_fit(MENU_X + 38, MENU_Y + MENU_H - 32, 16, MENU_W - 76, C_ON_VAR,
                 jugando ? "L / R: sección   ·   Flechas: elegir y cambiar   ·   A: aceptar   ·   B: seguir jugando"
                         : "L / R: sección   ·   Flechas: elegir y cambiar   ·   A: aceptar   ·   B: cerrar   ·   también se toca");
    gfx_target(g.px, g.w, g.h, g.stride);
}

/* v0.20.49: el juego ya corre pero todavía no pone su pantalla (lee el disco,
 * arma lo suyo): su icono, su nombre y "Cargando" */
static void carga_letrero(const UiState *s)
{
    const UiCard *c = &s->cards[s->sel];
    const char *title = c->title[0] ? c->title : c->file;
    thumb(&c->icon, title, UI_W / 2 - 80, 210, 160, 20);
    gfx_text_center(0, UI_W, 396, 30, C_ON, title);
    gfx_text_center(0, UI_W, 442, 22, C_GREEN, "Cargando…");
    const unsigned fase = (unsigned)(prof_now_ns() / 250000000u) % 4; /* v0.20.81: que se note que sigue */
    for (unsigned i = 0; i < 4; i++) {
        gfx_circle(UI_W / 2 - 36 + (int)i * 24, 496, i == fase ? 6 : 4, i == fase ? C_GREEN : C_OUTLINE);
    }
    gfx_text_center(0, UI_W, UI_H - 48, 17, C_ON_VAR, "− y + juntos: menú");
}

static void draw_xbox_screen(const UiState *s)
{
    diag_begin();
    const Runner *r = s->run;
    const Kernel *kn = r->k;
    static XImage img;
    const HwStats *hs = hw_stats();
    char b[256];
    bool ok = kn && hw_screen(kn, &img);
    /* v0.18.68: sin los datos, la imagen ocupa toda la altura (960x720 si es
     * 4:3) y en los costados quedan los FPS y el botón de salir; tocar la
     * imagen muestra u oculta los datos (antes tapaban la parte de arriba
     * del juego y dibujarlos costaba más de 10 ms por cuadro) */
    bool ovl = s->run_diag, toca = s->touch || r->state != RUN_ACTIVE; /* v0.20.32 */
    if (ok) {
        int h, w, ix, iy;
        if (ovl) {
            h = BOTBAR_Y - 40, w = img.w * h / img.h;
            if (w > UI_W - 40) {
                w = UI_W - 40;
                h = img.h * w / img.w;
            }
            ix = (UI_W - w) / 2, iy = 34;
        } else if (s->wide) { /* v0.18.84: estirada a 16:9 (el juego dibuja en anamórfico) */
            w = UI_W, h = UI_H, ix = 0, iy = 0;
        } else {
            h = UI_H, w = img.w * h / img.h;
            if (w > UI_W) {
                w = UI_W;
                h = img.h * w / img.w;
            }
            ix = (UI_W - w) / 2, iy = (UI_H - h) / 2;
        }
        /* solo se borra lo que la imagen no tapa */
        gfx_rect(0, 0, UI_W, iy, HEX(0x000000));
        gfx_rect(0, iy + h, UI_W, UI_H - iy - h, HEX(0x000000));
        gfx_rect(0, iy, ix, h, HEX(0x000000));
        gfx_rect(ix + w, iy, UI_W - ix - w, h, HEX(0x000000));
        gfx_image_opaque(&img, ix, iy, w, h);
        double fps, spd;
        game_rate(r, &fps, &spd);
        resumen_tick(s, fps, spd);
        if (!ovl) {
            char t[64];
            int mw = ix >= 150 ? ix : 0; /* el margen de la izquierda */
            if (!mw) {
                gfx_rrect(10, 10, 176, 62, 10, WITH_ALPHA(HEX(0x000000), 170));
            }
            snprintf(t, sizeof(t), "%.1f FPS", fps);
            gfx_text(22, 16, 26, fps >= 25.0 ? C_GREEN : C_ON, t);
            snprintf(t, sizeof(t), TR("juego al %.0f%%"), spd * 100.0);
            gfx_text(22, 48, 17, C_ON_VAR, t);
            if (mw) {
                snprintf(t, sizeof(t), "%dx%d", img.w, img.h);
                gfx_text(22, 74, 15, C_ON_VAR, t);
                gfx_text_fit(14, UI_H - 62, 14, mw - 20, C_ON_VAR, toca ? "Toca la imagen" : "− y + juntos:");
                gfx_text_fit(14, UI_H - 42, 14, mw - 20, C_ON_VAR, toca ? "para ver los datos" : "menú y salir");
            }
            int rw = UI_W - ix - w; /* el de la derecha */
            if (!toca) {
                /* v0.20.32: tocar no hace nada: sin el botón */
            } else if (rw >= 150) {
                gfx_rrect(ix + w + 12, UI_H - 64, rw - 24, 48, 24, C_SURF_HI);
                gfx_text_center(ix + w + 12, rw - 24, UI_H - 52, 19, C_ON, "Salir");
            } else {
                gfx_rrect(UI_W - 170, UI_H - 60, 160, 48, 24, WITH_ALPHA(HEX(0x000000), 170));
                gfx_text_center(UI_W - 170, 160, UI_H - 48, 19, C_ON, "Salir");
            }
        }
        snprintf(b, sizeof(b), "%.1f FPS · juego al %.0f%%  ·  Pantalla del Xbox  ·  %dx%d  ·  PCRTC %08X%s  ·  %u cuadros  ·  %u flips  ·  %.2f s del juego",
                 fps, spd * 100.0, img.w, img.h, (unsigned)hw_scanout(),
                 hw_shown() != (hw_scanout() & (VM_RAM_SIZE - 1u)) ? " (negro: se ve el último dibujado)" : "", hs->frames,
                 hs->flips, kn->now_ns / 1e9);
        /* lo que el último cuadro pidió dibujar */
        const HwDraws *dw = &hs->last;
        static const char *pn[16] = {"", "puntos", "líneas", "lazo", "tira-l", "triángulos", "tira", "abanico",
                                     "quads", "tira-q", "polígono", "", "", "", "", ""};
        char d2[260];
        int o = snprintf(d2, sizeof(d2), "Último cuadro: %u dibujos, %u vértices, %u con shader, %u con textura, %u sueltos",
                         dw->draws, dw->vertices, dw->program, dw->textured, dw->immediate);
        for (int i = 1, first = 1; i < 16 && o < (int)sizeof(d2) - 12; i++) {
            if (dw->prims & (1u << i)) {
                o += snprintf(d2 + o, sizeof(d2) - (size_t)o, "%s%s", first ? " · " : " ", pn[i]);
                first = 0;
            }
        }
        if (dw->nformats) {
            o += snprintf(d2 + o, sizeof(d2) - (size_t)o, " · formatos");
            for (unsigned i = 0; i < dw->nformats && o < (int)sizeof(d2) - 6; i++) {
                o += snprintf(d2 + o, sizeof(d2) - (size_t)o, " %02X", dw->formats[i]);
            }
        }
        if (ovl) {
            gfx_text_fit(20, BOTBAR_Y + 22, 15, 880, C_ON_VAR, d2);
        }
        diag_add(b);
        diag_add(d2);
        diag_prof(s);
        if (ovl || g_diag_go) {
            g_ovl_draw = ovl;
            /* el dibujo por software: el último dibujo con lo que dio */
            const SwStats *sw = sw_stats();
            const __typeof__(sw->last) *L = &sw->last;
            char e[720];
            int ly = 40;
            snprintf(e, sizeof(e), "Software: %llu triángulos, %llu píxeles · función fija %u · sin destino %u (motivo %u: fmt %X pitch %X clip %X %X) · shader con error %u · se muestra %08X",
                     (unsigned long long)sw->triangles, (unsigned long long)sw->pixels, sw->ff_draws, sw->no_target,
                     sw->no_target_why, (unsigned)sw->surf_format, (unsigned)sw->surf_pitch, (unsigned)sw->clip_h,
                     (unsigned)sw->clip_v, sw->vs_errors, (unsigned)hw_scanout());
            if (ovl) {
                gfx_rrect(14, ly - 4, UI_W - 28, 298, 10, WITH_ALPHA(HEX(0x000000), 200));
            }
            ovl_text(ly, C_ON, e);
            ly += 22;
            snprintf(e, sizeof(e), "Último: prim %u, %u vértices, %llu tri, %llu px, %u ocultos, %u tras Z · destino %08X pitch %u fmt %X · Z %08X",
                     (unsigned)L->prim, (unsigned)L->nverts, (unsigned long long)L->tris, (unsigned long long)L->pixels,
                     L->culled, L->depth_fail, (unsigned)L->target_pa, (unsigned)L->target_pitch, (unsigned)L->target_fmt,
                     (unsigned)L->zeta_pa);
            ovl_text(ly, C_ON, e);
            ly += 22;
            snprintf(e, sizeof(e), "Textura 0: %s modo %u fmt %02X %ux%u en %08X · combiners %X final %08X %08X · 1er píxel %08X",
                     L->tex_on ? TR("sí") : TR("no"), L->tex_mode, (unsigned)L->tex_fmt, (unsigned)L->tex_w, (unsigned)L->tex_h,
                     (unsigned)L->tex_pa, (unsigned)L->cctl, (unsigned)L->fcw0, (unsigned)L->fcw1, (unsigned)L->first_px);
            ovl_text(ly, C_ON, e);
            ly += 22;
            snprintf(e, sizeof(e), "Vértice 0: pos %.1f %.1f %.1f %.2f · oD0 %.2f %.2f %.2f %.2f · oT0 %.2f %.2f %.2f %.2f",
                     L->pos[0], L->pos[1], L->pos[2], L->pos[3], L->d0[0], L->d0[1], L->d0[2], L->d0[3], L->t0[0], L->t0[1],
                     L->t0[2], L->t0[3]);
            ovl_text(ly, C_ON, e);
            ly += 22;
            /* las interrupciones: si el GPU queda en una trampa, por qué no se atiende */
            char irq[200];
            hw_irq_debug(irq, sizeof(irq));
            const uint8_t *pirql = vm_host(r->cpu.vm, K_KPCR_VA + 0x24);
            snprintf(e, sizeof(e), "IRQL %u · DPC en cola %u · %s%s · %u ISR, %u DPC · esperas saltadas %llu (%.1f s) · %s",
                     pirql ? *pirql : 0, kn->ndpc, kn->in_isr ? "en ISR" : "sin ISR", kn->in_dpc ? ", en DPC" : "",
                     kn->isrs_run, kn->dpcs_run, (unsigned long long)r->idle_skips, kn->idle_ns_skipped / 1e9, irq);
            ovl_text(ly, C_WARN, e);
            ly += 22;
            CpuJitStats js;
            cpu_jit_stats(&js);
            snprintf(e, sizeof(e), "Archivos: %u lecturas (%.1f MB), %u escrituras, %u abiertos · último: %s", kn->reads,
                     kn->bytes_read / 1048576.0, kn->writes, kn->files_open, kn->last_io[0] ? kn->last_io : "-");
            ovl_text(ly, C_WARN, e);
            ly += 22;
            /* las 5 funciones del kernel más llamadas y la última apertura fallida */
            {
                int top[5] = {-1, -1, -1, -1, -1};
                for (int o = 0; o < (int)K_ORDINAL_MAX; o++) {
                    for (int t = 0; t < 5; t++) {
                        if (top[t] < 0 || r->kns[o] > r->kns[top[t]]) {
                            memmove(&top[t + 1], &top[t], (size_t)(4 - t) * sizeof(int));
                            top[t] = o;
                            break;
                        }
                    }
                }
                int o2 = snprintf(e, sizeof(e), "Kernel (más tiempo, %.1f s; %llu de la hora sin salir de la CPU):",
                                  r->kns_total / 1e9, (unsigned long long)r->kfast);
                for (int t = 0; t < 5 && top[t] >= 0 && r->counts[top[t]]; t++) {
                    const KExport *x = kernel_export((unsigned)top[t]);
                    o2 += snprintf(e + o2, sizeof(e) - (size_t)o2, " %s %u %.1fs %.1fus", x ? x->name : "?",
                                   (unsigned)r->counts[top[t]], r->kns[top[t]] / 1e9,
                                   r->counts[top[t]] ? r->kns[top[t]] / 1e3 / r->counts[top[t]] : 0.0);
                    if (o2 >= (int)sizeof(e)) {
                        break;
                    }
                }
                ovl_text(ly, C_WARN, e);
                ly += 22;
                snprintf(e, sizeof(e), "Aperturas fallidas: %u · última: %s · APC: %u encolados, %u corridos%s",
                         kn->open_fails, kn->last_fail[0] ? kn->last_fail : "-", kn->apcs_queued, kn->apcs_run,
                         kn->apc_lost ? " (con pérdidas)" : "");
                ovl_text(ly, C_WARN, e);
                ly += 22;
            }
            unsigned mem_u, mem_t;
            crash_heap(&mem_u, &mem_t);
            snprintf(e, sizeof(e), "JIT %s: %llu traducidos, búfer %.1f de %.0f MB, vaciado %u veces · %llu decodificados (%llu bloques, %llu compartiendo casilla) · código reescrito %llu veces · montón en uso %u de %u MB",
                     js.on ? "activo" : TR("apagado"), (unsigned long long)js.compiled, js.used / 1048576.0,
                     js.size / 1048576.0, js.flushes, (unsigned long long)js.decodes, (unsigned long long)js.blocks,
                     (unsigned long long)js.chained,
                     (unsigned long long)r->cpu.vm->rewrites, mem_u, mem_t);
            ovl_text(ly, C_WARN, e);
            ly += 22;
            /* dónde se va el tiempo del CPU (muestreado en run_blocks) */
            {
                const Cpu *cc = &r->cpu;
                double all = (double)cc->st_t_all;
                double jit = all > 0 ? 100.0 * (double)cc->st_t_jit / all : 0;
                double in = all > 0 ? 100.0 * (double)cc->st_t_int / all : 0;
                double sp = all > 0 ? 100.0 * (double)cc->st_t_step / all : 0;
                double gb = all > 0 ? 100.0 * (double)cc->st_t_get / all : 0;
                double gd = all > 0 ? 100.0 * (double)cc->st_t_dec / all : 0;
                double nb = (double)(cc->st_disp ? cc->st_disp : 1);
                double ns_blk = js.ticks_per_s && cc->st_disp ? (double)cc->st_t_all * 64.0 / nb * 1e9 / (double)js.ticks_per_s : 0;
                snprintf(e, sizeof(e),
                         "Tiempo CPU: traducido %.0f%%, bloques sin traducir %.0f%%, intérprete suelto %.0f%%, buscar bloque %.0f%% (decodificar %.1f%%), resto %.0f%% · %.0f ns por vuelta · %.1fM vueltas (%.0f%% JIT), %.1fM sueltas · C: %.2f lentas y %.2f de respaldo por bloque · %.1fM llamadas a cpu_run · traducir %.1f s",
                         jit, in, sp, gb, gd, 100.0 - jit - in - sp - gb, ns_blk, nb / 1e6,
                         100.0 * (double)cc->st_jit / nb, cc->st_steps / 1e6,
                         cc->st_jit ? (double)cc->st_ccall / (double)cc->st_jit : 0.0,
                         cc->st_jit ? (double)cc->st_cfb / (double)cc->st_jit : 0.0, cc->st_runs / 1e6,
                         js.ticks_per_s ? (double)js.compile_ticks / (double)js.ticks_per_s : 0.0);
                ovl_text(ly, C_WARN, e);
                ly += 22;
            }
            /* el perfil por bloques: sampler.c, en perfil.txt */
            {
                const GpuStats *gs = gpu_stats();
                snprintf(e, sizeof(e), "GPU %s · %u dibujos (vértices en GPU %u · %u shaders%s, %s: compilar %.1f s · %u de otras veces, %u ya listos · %u dibujos esperaron) · %u por software · %u subidas (%.0f MB) · %u copias · en gpu_draw %.1f s (vértices %.1f s, texturas %.1f s, llamada %.1f s), leer cuadros %.1f s (glReadPixels %.1f s; %s, BGRA %u µs, RGBA %u µs), superficies %u, borrados %u color %u Z (%u cambiaron de FBO, %u nuevos), visibilidad %u (%.1f s; pruebas %u, informes %u, sin DMA %u, por otro subcanal %u clase %X) · %s",
                         gpu_enabled() ? "activa" : gpu_ready() ? "apagada (L3)" : TR("no"), gs->draws, gs->vs_draws, gs->vs_progs,
                         gs->vs_bad ? " · fallos" : "", gs->sso ? "por etapas" : "enteros", gs->ns_link / 1e9, gs->vs_known,
                         gs->vs_pre, gs->vs_deferred, gs->fallbacks, gs->uploads, gs->upload_bytes / 1048576.0, gs->flushes,
                         gs->ns_draw / 1e9, gs->ns_vbuf / 1e9, gs->ns_tex / 1e9, gs->ns_call / 1e9, gs->ns_read / 1e9, gs->ns_rp / 1e9, gs->rp_cs == 1 ? "por compute shader" : gs->rp_cs == 2 ? "el compute no coincidió" : gs->rp_cs == 3 ? "sin compute" : gs->rp_mode == 2 ? "usa RGBA" : gs->rp_mode == 1 ? "usa BGRA" : "probando", gs->rp_us[0], gs->rp_us[1], gs->surfaces, gs->clears_c, gs->clears_z, gs->clear_bind, gs->clear_new, gs->queries, gs->ns_query / 1e9, hw_stats()->zpass_tests, hw_stats()->reports, hw_stats()->reports_noinst, hw_stats()->reports_other, hw_stats()->other_class, gpu_info());
                ovl_text(ly, gpu_enabled() ? C_GREEN : C_WARN, e);
                if (gs->mt) {
                    char m[340];
                    snprintf(m, sizeof(m), "Hilo de la GPU: %u dibujos por la cola, %u perdidos, ocupado %.1f s · el juego: copiando %.1f s, esperando lugar %.1f s, %u esperas de respuesta (%.1f s) · cola máx %.1f MB · superficies leídas al momento %llu (%.1f s)",
                             gs->mt_draws, gs->mt_lost, gs->ns_busy / 1e9, gs->ns_enq / 1e9, gs->ns_qwait / 1e9, gs->syncs,
                             gs->ns_sync / 1e9, gs->q_max / 1048576.0, (unsigned long long)gs->sflushes, gs->ns_sflush / 1e9);
                    diag_add(m);
                }
                {
                    /* visibilidad: qué métodos 0x17C0..0x17FC mandó el juego */
                    char v[200];
                    int o = snprintf(v, sizeof(v), "Visibilidad, métodos 17C0-17FC:");
                    for (int i = 0; i < 16 && o < (int)sizeof(v) - 16; i++) {
                        if (hw_stats()->m17c[i]) {
                            o += snprintf(v + o, sizeof(v) - (size_t)o, " %X×%u", 0x17C0 + i * 4, hw_stats()->m17c[i]);
                        }
                    }
                    snprintf(v + o, sizeof(v) - (size_t)o, " (encender %u)", hw_stats()->zpass_on);
                    diag_add(v);
                }
            }
            ly += 22;
            ovl_text(ly, sound_on() ? C_GREEN : C_WARN, sound_info());
            g_ovl_draw = true;
        }
    } else {
        /* v0.20.49: todavía carga; antes salían datos técnicos y parecía un error */
        gfx_clear(HEX(0x000000));
        snprintf(b, sizeof(b), "Pantalla del Xbox: el juego todavía no eligió un modo de video");
        diag_add(b);
        carga_letrero(s);
    }
    if (ovl) {
        gfx_text_fit(20, 6, 18, UI_W - 20 - 540, C_ON_VAR, b); /* v0.20.32: a la derecha va el control */
        gfx_rect(0, BOTBAR_Y, UI_W, 1, C_OUTLINE);
        /* los botones son del juego: para salir, tocar aquí (o en el menú) */
        gfx_rrect(UI_W - 330, BOTBAR_Y + 10, 310, 44, 22, C_SURF_HI);
        gfx_text_center(UI_W - 330, 310, BOTBAR_Y + 21, 19, C_ON, toca ? "Toca aquí para salir" : "− y + juntos: menú");
        gfx_text_fit(20, BOTBAR_Y + 4, 14, 880, C_ON_VAR, toca ? "Tocar la imagen oculta los datos" : "");
        const UsbStats *us = usb_stats();
        snprintf(b, sizeof(b), "Control: %s · el juego lo leyó %u veces", us->operational ? "USB activo" : "USB sin iniciar",
                 us->polls);
        gfx_text_fit(UI_W - 520, 6, 18, 500, us->polls ? C_GREEN : C_ON_VAR, b);
    }
    diag_end(s);
}

/* v0.18.68: en la pantalla del juego, abajo a la derecha sale; el resto de la
 * pantalla muestra u oculta los datos */
bool ui_run_touch(UiState *s, int tx, int ty)
{
    if (tx >= UI_W - 330 && ty >= BOTBAR_Y) {
        return true;
    }
    s->run_diag = !s->run_diag;
    return false;
}

static void draw_run(const UiState *s)
{
    if (s->run_screen) {
        draw_xbox_screen(s);
        if (s->menu) {
            draw_menu(s);
        }
        return;
    }
    const UiCard *c = &s->cards[s->sel];
    const Runner *r = s->run;
    char sub[320];
    if (r->state == RUN_ACTIVE && (s->prof[0] | s->prof[1] | s->prof[2] | s->prof[3] | s->prof[5])) {
        /* en qué se va el tiempo real */
        double fps, spd;
        game_rate(s->run, &fps, &spd);
        int o = snprintf(sub, sizeof(sub), "%.1f FPS · juego al %.0f%% · %s · Tiempo:", fps, spd * 100.0, clocks_short());
        for (int i = 0; i < PROF_N && o < (int)sizeof(sub) - 20; i++) {
            o += snprintf(sub + o, sizeof(sub) - (size_t)o, "%s %s %u%%", i ? " ·" : "", prof_name((ProfPart)i),
                          (s->prof[i] + 5) / 10);
        }
    } else {
        snprintf(sub, sizeof(sub), TR("%s en el intérprete x86"), c->title[0] ? c->title : c->file);
    }
    top_bar(s, sub);
    if (!r) {
        return;
    }
    const Cpu *cpu = &r->cpu;
    char v[64], d[320];
    int tw = (UI_W - 80 - 3 * 16) / 4, x = 40, y = 104;
    uint32_t bg, fg;
    const char *st = run_state_text(r->state, &bg, &fg);
    gfx_rrect(x, y, tw, 110, 20, C_SURF);
    gfx_text(x + 22, y + 14, 18, C_ON_VAR, "Estado");
    gfx_rrect(x + 22, y + 46, gfx_text_width(24, st) + 32, 40, 20, bg);
    gfx_text(x + 38, y + 52, 24, fg, st);
    x += tw + 16;
    if (cpu->icount >= 1000000) {
        snprintf(v, sizeof(v), "%.2f M", cpu->icount / 1e6);
    } else {
        snprintf(v, sizeof(v), "%llu", (unsigned long long)cpu->icount);
    }
    double mips = r->ns ? cpu->icount * 1000.0 / (double)r->ns : 0;
    snprintf(d, sizeof(d), "%.1f millones por segundo", mips);
    gfx_rrect(x, y, tw, 110, 20, C_SURF);
    gfx_text(x + 22, y + 14, 18, C_ON_VAR, "Instrucciones x86");
    gfx_text(x + 22, y + 40, 30, C_ON, v);
    gfx_text_fit(x + 22, y + 80, 16, tw - 44, C_ON_VAR, d);
    x += tw + 16;
    snprintf(v, sizeof(v), "%u", r->ncalls);
    snprintf(d, sizeof(d), "%u reales  ·  %u simuladas  ·  %u distintas", r->ncalls - r->simulated, r->simulated,
             r->distinct);
    gfx_rrect(x, y, tw, 110, 20, C_SURF);
    gfx_text(x + 22, y + 14, 18, C_ON_VAR, "Llamadas al kernel");
    gfx_text(x + 22, y + 40, 30, C_GREEN, v);
    gfx_text_fit(x + 22, y + 80, 16, tw - 44, C_ON_VAR, d);
    x += tw + 16;
    const Kernel *kn = r->k;
    snprintf(v, sizeof(v), "%u", kn ? kps_alive(kn) : 0);
    snprintf(d, sizeof(d), "%.1f ms  ·  %u cambios  ·  %u archivos, %.1f MB leídos", kn ? kn->now_ns / 1e6 : 0.0,
             kn ? kn->switches : 0, kn ? kn->files_open : 0, kn ? kn->bytes_read / 1048576.0 : 0.0);
    gfx_rrect(x, y, tw, 110, 20, C_SURF);
    gfx_text(x + 22, y + 14, 18, C_ON_VAR, "Hilos vivos");
    gfx_text(x + 22, y + 40, 30, C_ON, v);
    gfx_text_fit(x + 22, y + 80, 16, tw - 44, C_ON_VAR, d);

    /* motivo de parada */
    y = 226;
    if (r->state != RUN_ACTIVE) {
        bool warn = r->state == RUN_CPU_STOP || r->state == RUN_DEADLOCK;
        uint32_t pbg = r->state == RUN_THREAD_END ? C_GREEN_BG : (warn ? C_WARN_BG : C_ERROR_BG);
        uint32_t pfg = r->state == RUN_THREAD_END ? C_GREEN : (warn ? C_WARN : C_ERROR);
        gfx_rrect(40, y, UI_W - 80, 44, 14, pbg);
        if (r->state == RUN_CPU_STOP) {
            snprintf(d, sizeof(d), "%s%s%s  en 0x%08X:  %02X %02X %02X %02X %02X %02X", r->end,
                     cpu->why[0] ? ": " : "", cpu->why, (unsigned)cpu->stop_eip, cpu->stop_bytes[0],
                     cpu->stop_bytes[1], cpu->stop_bytes[2], cpu->stop_bytes[3], cpu->stop_bytes[4],
                     cpu->stop_bytes[5]);
            if (cpu->stop == CPU_FAULT) {
                char f[64];
                snprintf(f, sizeof(f), "  (%s 0x%08X)", cpu->fault_write ? "escritura en" : "lectura de",
                         (unsigned)cpu->fault_addr);
                strncat(d, f, sizeof(d) - strlen(d) - 1);
            }
        } else if (r->has_launch) {
            snprintf(d, sizeof(d), "%s  ·  LaunchData tipo %u, título %08X, \"%s\"", r->end, (unsigned)r->launch_type,
                     (unsigned)r->launch_title, r->launch_path);
        } else {
            snprintf(d, sizeof(d), "%s", r->end);
        }
        gfx_text_fit(60, y + 10, 20, UI_W - 120, pfg, d);
        y += 54;
    } else {
        /* el bucle en el que está: las últimas direcciones y sus bytes (para
         * ver qué espera un juego que no avanza) */
        uint32_t lo = cpu->eip, hi = cpu->eip;
        for (int i = 0; i < CPU_TRACE; i++) {
            uint32_t e = cpu->trace[i];
            if (e && e + 0x40 > cpu->eip && e < cpu->eip + 0x40) {
                lo = e < lo ? e : lo;
                hi = e > hi ? e : hi;
            }
        }
        uint8_t code[40] = {0};
        unsigned n = hi + 8 - lo > sizeof(code) ? (unsigned)sizeof(code) : hi + 8 - lo;
        vm_read(cpu->vm, lo, code, n);
        int o = snprintf(d, sizeof(d), "Bucle %08X-%08X:", (unsigned)lo, (unsigned)hi);
        for (unsigned i = 0; i < n && o < (int)sizeof(d) - 4; i++) {
            o += snprintf(d + o, sizeof(d) - (size_t)o, " %02X", code[i]);
        }
        gfx_rrect(40, y, UI_W - 80, 58, 14, C_SURF);
        gfx_text_fit(60, y + 8, 16, UI_W - 120, C_ON_VAR, d);
        /* lo que hay en la memoria a la que apuntan los registros */
        static const int ri[4] = {R_EBX, R_ESI, R_EDI, R_ECX};
        static const char *rn[4] = {"EBX", "ESI", "EDI", "ECX"};
        o = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t m[2] = {0, 0};
            bool ok = vm_read(cpu->vm, cpu->r[ri[i]], m, 8);
            o += snprintf(d + o, sizeof(d) - (size_t)o, "%s[%s] %08X %08X", i ? "  " : "", rn[i],
                          ok ? (unsigned)m[0] : 0, ok ? (unsigned)m[1] : 0);
        }
        /* desde dónde se llegó al bucle */
        uint32_t chain[4];
        int nc = call_chain(kn, cpu->vm, cpu->r[R_ESP], chain, 4);
        o += snprintf(d + o, sizeof(d) - (size_t)o, "   pila:");
        for (int i = 0; i < nc && o < (int)sizeof(d) - 12; i++) {
            o += snprintf(d + o, sizeof(d) - (size_t)o, " %08X", (unsigned)chain[i]);
        }
        gfx_text_fit(60, y + 31, 16, UI_W - 120, C_ON_VAR, d);
        y += 68;
    }

    /* registro de llamadas */
    int px = 40, pw = 860, ly0 = y;
    int ph = BOTBAR_Y - 20 - ly0;
    gfx_rrect(px, ly0, pw, ph, 20, C_SURF);
    gfx_rect(px, ly0 + 10, pw, 38, C_SURF_HI);
    gfx_text(px + 20, ly0 + 18, 17, C_ON_VAR, "#");
    gfx_text(px + 70, ly0 + 18, 17, C_ON_VAR, "Llamada al kernel");
    gfx_text(px + 380, ly0 + 18, 17, C_ON_VAR, "Argumentos");
    gfx_text(px + 615, ly0 + 18, 17, C_ON_VAR, "Resultado");
    gfx_text(px + 760, ly0 + 18, 17, C_ON_VAR, "Desde");
    int rows = (ph - 60) / RUN_ROW_H;
    int nlog = (int)runner_log_len(r);
    int first = s->run_scroll >= 0 ? s->run_scroll : nlog - rows;
    if (first < 0) {
        first = 0;
    }
    int ly = ly0 + 58;
    for (int i = first; i < nlog && i < first + rows; i++) {
        unsigned num;
        const KCallRec *k = runner_log_at(r, (unsigned)i, &num);
        if ((i - first) % 2) {
            gfx_rect(px, ly - 5, pw, RUN_ROW_H, HEX(0x232323));
        }
        char b[96];
        snprintf(b, sizeof(b), "%u", num + 1);
        gfx_text_fit(px + 8, ly, 15, 48, C_ON_VAR, b);
        gfx_circle(px + 62, ly + 11, 5, k->real ? C_GREEN : C_WARN);
        snprintf(b, sizeof(b), "%s  · h%u", k->name, (unsigned)k->thread / 4);
        gfx_text_fit(px + 74, ly, 17, 296, C_ON, b);
        if (k->note[0]) {
            /* el final de la ruta es lo que dice más */
            size_t nl = strlen(k->note);
            snprintf(b, sizeof(b), "%s%s", nl > 30 ? "..." : "", nl > 30 ? k->note + nl - 27 : k->note);
            gfx_text_fit(px + 380, ly, 16, 225, C_ON, b);
        } else {
            snprintf(b, sizeof(b), "%X, %X, %X, %X", (unsigned)k->args[0], (unsigned)k->args[1],
                     (unsigned)k->args[2], (unsigned)k->args[3]);
            gfx_text_fit(px + 380, ly, 16, 225, C_ON_VAR, b);
        }
        if (k->real) {
            snprintf(b, sizeof(b), "%X", (unsigned)k->ret);
            gfx_text_fit(px + 615, ly, 16, 135, (k->ret & 0xC0000000u) == 0xC0000000u ? C_ERROR : C_GREEN, b);
        } else {
            gfx_text(px + 615, ly, 16, C_WARN, "simulada");
        }
        snprintf(b, sizeof(b), "%08X", (unsigned)k->caller);
        gfx_text(px + 760, ly, 16, C_ON_VAR, b);
        ly += RUN_ROW_H;
    }
    if (r->ncalls == 0) {
        gfx_text(px + 20, ly0 + 64, 18, C_ON_VAR, "Todavía ninguna llamada al kernel...");
    }

    /* registros (compactos) e hilos */
    int rx = px + pw + 20, rw = UI_W - 40 - rx;
    gfx_rrect(rx, ly0, rw, ph, 20, C_SURF);
    gfx_text(rx + 20, ly0 + 12, 18, C_ON, "Registros x86");
    static const char *names[8] = {"EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"};
    int ry = ly0 + 40;
    char b[96];
    for (int i = 0; i < 8; i += 2) {
        for (int j = 0; j < 2; j++) {
            int cx = rx + 16 + j * 152;
            gfx_text(cx, ry, 15, C_ON_VAR, names[i + j]);
            snprintf(b, sizeof(b), "%08X", (unsigned)cpu->r[i + j]);
            gfx_text(cx + 44, ry, 15, C_GREEN, b);
        }
        ry += 21;
    }
    snprintf(b, sizeof(b), "%08X", (unsigned)cpu->eip);
    gfx_text(rx + 16, ry, 15, C_ON_VAR, "EIP");
    gfx_text(rx + 60, ry, 15, C_ON, b);
    snprintf(b, sizeof(b), "%08X", (unsigned)cpu->flags);
    gfx_text(rx + 168, ry, 15, C_ON_VAR, "FLG");
    gfx_text(rx + 212, ry, 15, C_ON, b);
    ry += 24;
    {
        const HwStats *hs = hw_stats();
        static const char *pbs[] = {"corre", "espera flip", "trampa", "FIFO cerrada", "error"};
        snprintf(b, sizeof(b), "GPU %llu palabras · %u cuadros · %u borrados · %u flips",
                 (unsigned long long)hs->pb_words, hs->frames, hs->clears, hs->flips);
        gfx_text_fit(rx + 16, ry, 14, rw - 32, C_ON_VAR, b);
        ry += 19;
        for (int i = 0; i < HW_RECENT; i += 2) {
            int o2 = 0;
            for (int j = i; j < i + 2 && hs->recent[j].count; j++) {
                o2 += snprintf(b + o2, sizeof(b) - (size_t)o2, "%s%08X %c%X x%u", j > i ? "  " : "",
                               (unsigned)hs->recent[j].addr, hs->recent[j].write ? '=' : ':',
                               (unsigned)hs->recent[j].value, (unsigned)hs->recent[j].count);
            }
            if (o2) {
                gfx_text_fit(rx + 16, ry, 13, rw - 32, C_ON_VAR, b);
                ry += 17;
            }
        }
        const ApuStats *as = apu_stats();
        snprintf(b, sizeof(b), "vblank %llu · ISR %u · GPU %s · APU %s%s %llu", (unsigned long long)hs->vblanks,
                 kn ? kn->isrs_run : 0, pbs[hs->pb_stall < 5 ? hs->pb_stall : 4], as->gp_running ? "GP" : "-",
                 as->ep_running ? "+EP" : "", (unsigned long long)as->frames);
        gfx_text_fit(rx + 16, ry, 14, rw - 32, C_ON_VAR, b);
        ry += 26;
    }
    gfx_rect(rx + 16, ry - 6, rw - 32, 1, C_SURF_HI);
    gfx_text(rx + 20, ry, 18, C_ON, "Hilos");
    ry += 26;
    /* una línea por hilo vivo: estado, qué espera y desde dónde (la
     * primera dirección de vuelta de su pila); los terminados, juntos */
    char dead[80];
    int nd = 0;
    dead[0] = 0;
    for (int i = 0; kn && i < K_MAX_THREADS; i++) {
        const KThread *t = &kn->threads[i];
        if (t->state == KT_FREE || (t->system && t->state == KT_WAITING && !kn->in_isr)) {
            continue; /* el hilo de las interrupciones, dormido */
        }
        if (t->state == KT_DEAD) {
            size_t dl = strlen(dead);
            snprintf(dead + dl, sizeof(dead) - dl, "%sh%u (0x%X)", nd++ ? ", " : "", (unsigned)t->id / 4,
                     (unsigned)t->exit_status);
            continue;
        }
        if (ry + 18 > ly0 + ph - 22) {
            break;
        }
        uint32_t col = t->state == KT_RUNNING ? C_GREEN : (t->state == KT_WAITING ? C_WARN : C_ON);
        gfx_circle(rx + 24, ry + 8, 4, col);
        uint32_t esp = t->state == KT_RUNNING ? cpu->r[R_ESP] : t->ctx.r[R_ESP];
        uint32_t chain[2] = {0, 0};
        int nc = call_chain(kn, cpu->vm, esp, chain, 2);
        char from[32] = "";
        if (nc) {
            if (nc > 1) {
                snprintf(from, sizeof(from), " · %08X<%08X", (unsigned)chain[0], (unsigned)chain[1]);
            } else {
                snprintf(from, sizeof(from), " · %08X", (unsigned)chain[0]);
            }
        }
        if (t->state == KT_WAITING) {
            char what[40] = "";
            if (t->wait_cs) {
                snprintf(what, sizeof(what), "sección %08X", (unsigned)t->wait_cs);
            } else if (t->nwait) {
                snprintf(what, sizeof(what), "%s %08X%s", obj_kind(cpu->vm, t->wait_obj[0]), (unsigned)t->wait_obj[0],
                         t->nwait > 1 ? "+" : "");
            } else {
                snprintf(what, sizeof(what), "pausa");
            }
            snprintf(b, sizeof(b), "h%u p%d %s%s%s", (unsigned)t->id / 4, t->priority, what,
                     t->has_deadline ? " (plazo)" : "", from);
        } else {
            const uint8_t *pq = vm_host(r->cpu.vm, K_KPCR_VA + 0x24);
            unsigned irql = t->state == KT_RUNNING ? (pq ? *pq : 0) : t->ctx.irql;
            snprintf(b, sizeof(b), "h%u p%d %s i%u %.1fM%s%s", (unsigned)t->id / 4, t->priority,
                     t->state == KT_RUNNING ? "corre" : "listo", irql, t->instructions / 1e6,
                     t->suspend ? " pausa" : "", from);
        }
        gfx_text_fit(rx + 34, ry, 14, rw - 46, C_ON, b);
        ry += 19;
    }
    if (nd) {
        snprintf(b, sizeof(b), "terminados: %s", dead);
        gfx_text_fit(rx + 20, ly0 + ph - 24, 13, rw - 36, C_ON_VAR, b);
    }
    if (s->toast[0]) {
        gfx_rrect(20, BOTBAR_Y - 44, UI_W - 40, 36, 12, C_SURF_HI);
        gfx_text_fit(36, BOTBAR_Y - 36, 18, UI_W - 72, C_GREEN, s->toast);
    }

    if (r->state == RUN_ACTIVE) {
        /* v0.20.29: el reloj, saltar cuadros, el sonido y el volcado, en el menú */
        Hint h[] = {{"X", "Volver al juego"}, {"+ −", "Configuración"}, {"B", "Detener"}, {"+", "Salir"}};
        bottom_bar(h, 4);
    } else {
        Hint h[] = {{"A", "Jugar otra vez"}, {"B", "Biblioteca"}, {"X", "Última imagen"}, {"+", "Salir"}};
        bottom_bar(h, 4);
    }
}

/* ---- pruebas de hardware ---- */

static void probe_row(int *y, int st, const char *what, const char *detail)
{
    gfx_rrect(80, *y, UI_W - 160, 70, 18, C_SURF);
    badge(104, *y + 20, st);
    gfx_text(258, *y + 10, 22, C_ON, what);
    if (detail) {
        gfx_text_fit(258, *y + 40, 18, UI_W - 160 - 200, C_ON_VAR, detail);
    }
    *y += 82;
}

static void draw_probe(const UiState *s)
{
    top_bar(s, "Pruebas de hardware para la etapa 2");
    const ProbeResult *r = s->probe;
    char b[160];
    int y = 110;
    char tot[24], big[24];
    fmt_size(r->mem_total, tot, sizeof(tot));
    fmt_size(r->biggest_alloc, big, sizeof(big));

    snprintf(b, sizeof(b), "%s", r->applet_mode ? "Applet (desde el Álbum): poca RAM. Abre manteniendo R sobre un juego."
                                                : "Aplicación completa (title takeover)");
    probe_row(&y, r->applet_mode ? 2 : 0, "Modo de arranque", b);
    snprintf(b, sizeof(b), "Total %s, bloque más grande %s (hace falta al menos 1 GB)", tot, big);
    probe_row(&y, r->biggest_alloc >= (1024ull << 20) ? 0 : 1, "Memoria RAM", b);
    if (r->jit_ok) {
        snprintf(b, sizeof(b), "Generó código ARM64 y lo ejecutó: devolvió %d", r->jit_value);
    } else {
        snprintf(b, sizeof(b), "No se pudo: error 0x%X", (unsigned)r->jit_rc);
    }
    probe_row(&y, r->jit_ok ? 0 : 1, "JIT (traductor x86 a ARM64)", b);
    probe_row(&y, r->va4g_ok ? 0 : 1, "Ventana de 4 GB para la memoria del Xbox",
              r->va4g_ok ? "Hay espacio de direcciones libre" : "No hay una ventana libre de 4 GB");
    if (!s->exc_tried) {
        probe_row(&y, 2, "Atrapar accesos inválidos",
                  "Pulsa A para probar. Si la app se cierra, ese también es un resultado: avísame.");
    } else if (s->exc_ok) {
        snprintf(b, sizeof(b), "Atrapado y recuperado (tipo 0x%X, dirección 0x%llX)", (unsigned)s->exc_desc,
                 (unsigned long long)s->exc_far);
        probe_row(&y, 0, "Atrapar accesos inválidos", b);
    } else {
        probe_row(&y, 1, "Atrapar accesos inválidos", "El acceso inválido no se atrapó");
    }
    gfx_text_center(0, UI_W, y + 4, 20, C_ON_VAR, "Toma una foto de esta pantalla y mándamela: con esto se decide la etapa 2.");
    Hint h1[] = {{"A", "Probar excepciones"}, {"B", "Volver"}, {"+", "Salir"}};
    Hint h2[] = {{"B", "Volver"}, {"+", "Salir"}};
    if (s->exc_tried) {
        bottom_bar(h2, 2);
    } else {
        bottom_bar(h1, 3);
    }
}

/* ---- v0.20.16: versiones publicadas en GitHub ---- */

#define VER_Y 176
#define VER_H 56

int ui_versions_rows(void) { return (BOTBAR_Y - 12 - VER_Y) / VER_H; }

int ui_version_at(const UiState *s, int x, int y)
{
    int r = y >= VER_Y ? (y - VER_Y) / VER_H : -1;
    return x >= 40 && x < UI_W - 40 && r >= 0 && r < ui_versions_rows() && s->ver_first + r < act_cuantas() ? s->ver_first + r : -1;
}

static void draw_versions(const UiState *s)
{
    ActEstado e = act_estado();
    int n = act_cuantas();
    char t[256];
    uint32_t bg = C_SURF, fg = C_ON;
    top_bar(s, "Versiones publicadas en GitHub");
    const ActVersion *v = act_version(s->ver_sel);
    if (e == ACT_BUSCANDO) {
        snprintf(t, sizeof(t), TR("Buscando versiones..."));
    } else if (e == ACT_BAJANDO) {
        snprintf(t, sizeof(t), TR("Bajando... %u%%   (no apagues la consola)"), act_avance() / 10);
        bg = C_GREEN_BG, fg = C_GREEN;
    } else if (e == ACT_ERROR) {
        snprintf(t, sizeof(t), "%s", act_error());
        bg = C_ERROR_BG, fg = C_ERROR;
    } else if (act_instalada()) {
        snprintf(t, sizeof(t), TR("Lista la %s. XboxNX se vuelve a abrir solo..."), act_instalada());
        bg = C_GREEN_BG, fg = C_GREEN;
    } else if (s->ver_ask && v) {
        bool vieja = act_comparar(v->version, "0.20.16") < 0;
        snprintf(t, sizeof(t), TR("¿Poner la %s? A: sí · B: no.%s"), v->version,
                 vieja ? TR(" Esa no trae esta pantalla: para volver, copia el .nro a mano.") : "");
        bg = C_WARN_BG, fg = C_WARN;
    } else {
        const char *nv = act_nueva();
        snprintf(t, sizeof(t), nv ? TR("Hay una versión nueva: %s") : n ? TR("Tienes la más nueva.") : TR("Pulsa Y para buscar."), nv);
        fg = nv ? C_GREEN : C_ON;
    }
    gfx_rrect(40, 100, UI_W - 80, 60, 18, bg);
    if (e == ACT_BAJANDO) {
        gfx_rrect(64, 146, UI_W - 128, 6, 3, C_SURF_HI);
        int w = (int)((UI_W - 128) * act_avance() / 1000);
        if (w > 6) {
            gfx_rrect(64, 146, w, 6, 3, C_GREEN);
        }
    }
    gfx_text_fit(64, 116, 22, UI_W - 128, fg, t);
    for (int i = 0; i < ui_versions_rows() && s->ver_first + i < n; i++) {
        int k = s->ver_first + i, y = VER_Y + i * VER_H;
        const ActVersion *x = act_version(k);
        if (!x) {
            break;
        }
        gfx_rrect(40, y, UI_W - 80, VER_H - 6, 14, k == s->ver_sel ? C_SURF_TOP : C_SURF);
        if (k == s->ver_sel) {
            gfx_rrect_outline(40, y, UI_W - 80, VER_H - 6, 14, 2, C_GREEN);
        }
        gfx_text(64, y + 12, 23, C_ON, x->version);
        gfx_text(230, y + 15, 18, C_ON_VAR, x->date);
        snprintf(t, sizeof(t), "%.1f MB", x->size / 1048576.0);
        gfx_text(400, y + 15, 18, C_ON_VAR, t);
        int cx = 540;
        if (k == 0) {
            chip(cx, y + 12, "La más nueva", C_VARIANT, C_ON);
            cx += chip_w("La más nueva") + 10;
        }
        if (act_instalada() ? !strcmp(x->version, act_instalada()) : !strcmp(x->version, s->version)) {
            chip(cx, y + 12, act_instalada() ? "Recién puesta" : "La que tienes", C_GREEN_BG, C_GREEN);
        }
    }
    Hint h[] = {{"A", "Poner esta"}, {"Y", "Buscar"}, {"B", e == ACT_BAJANDO ? "Cancelar" : "Volver"}, {"+", "Salir"}};
    bottom_bar(h, 4);
}

/* ---- v0.20.30: pasar juegos ---- */

/* v0.20.48: una dirección como código QR, en un cuadro de hasta max de lado (y en
 * el medio de él); devuelve cuánto midió */
static int dibuja_qr(const char *u, int x, int y, int max)
{
    static bool q[QR_N][QR_N];
    static char hecho[QR_MAX + 2];
    static int N;
    if (strcmp(u, hecho)) {
        snprintf(hecho, sizeof(hecho), "%s", u);
        N = qr_hacer(u, q);
    }
    if (!N) {
        return 0;
    }
    const int m = max / (N + 8), lado = (N + 8) * m; /* blanco alrededor: 4 módulos */
    x += (max - lado) / 2, y += (max - lado) / 2;
    gfx_rrect(x, y, lado, lado, 12, HEX(0xFFFFFF));
    for (int f = 0; f < N; f++) {
        for (int c = 0; c < N; c++) {
            int n = 0;
            while (c + n < N && q[f][c + n]) {
                n++;
            }
            if (n) {
                gfx_rect(x + (4 + c) * m, y + (4 + f) * m, n * m, m, HEX(0x000000));
                c += n;
            }
        }
    }
    return lado;
}

static void draw_recibir(const UiState *s)
{
    const RecInfo *r = &s->rec;
    char t[256], a[32], b[32];
    fmt_size(r->libre, a, sizeof(a));
    snprintf(t, sizeof(t), r->libre ? TR("Pasar juegos por Wi-Fi  ·  %s libres en la tarjeta SD") : TR("Pasar juegos por Wi-Fi"), a);
    top_bar(s, t);

    int x = 40, w = 560, y = 104, h = BOTBAR_Y - 20 - y;
    gfx_rrect(x, y, w, h, 20, C_SURF);
    if (!r->ip[0] || r->error[0]) {
        gfx_text(x + 28, y + 30, 26, C_WARN, r->ip[0] ? "No se puede todavía" : "Sin Wi-Fi");
        gfx_text_fit(x + 28, y + 76, 19, w - 56, C_ON_VAR, r->ip[0] ? r->error : "Conecta la consola en sus ajustes de Internet.");
    } else {
        static const char *const paso[] = {"Teléfono o computadora en el mismo Wi-Fi",
                                           "Teléfono: escanea el código con la cámara", "Elige tus ISO (o .zip y .7z) en la página"};
        const int py[] = {y + 20, y + 66, y + 332};
        for (int i = 0; i < 3; i++) {
            char n[2] = {(char)('1' + i), 0};
            gfx_circle(x + 44, py[i] + 14, 17, C_GREEN_BG);
            gfx_text_center(x + 27, 34, py[i] + 3, 20, C_GREEN, n);
            gfx_text_fit(x + 76, py[i] + 3, 19, w - 100, C_ON, paso[i]);
        }
        snprintf(t, sizeof(t), "http://%s:%d/", r->ip, REC_WEB);
        const int lado = dibuja_qr(t, x + 28, y + 108, 198), x2 = x + 28 + lado + 24, w2 = x + w - 24 - x2;
        gfx_text_fit(x2, y + 116, 18, w2, C_ON_VAR, "Computadora: escribe");
        gfx_text_fit(x2, y + 140, 18, w2, C_ON_VAR, "esto en el navegador");
        gfx_rrect(x2, y + 176, w2, 76, 18, C_GREEN_BG);
        snprintf(t, sizeof(t), "%s:%d", r->ip, REC_WEB);
        int tam = 34;
        while (tam > 14 && gfx_text_width(tam, t) > w2 - 24) {
            tam--;
        }
        gfx_text_center(x2, w2, y + 214 - tam * 5 / 8, tam, C_GREEN, t);
        gfx_text_fit(x2, y + 270, 16, w2, C_ON_VAR, "Las dos cosas abren");
        gfx_text_fit(x2, y + 292, 16, w2, C_ON_VAR, "la misma página.");
        gfx_rect(x + 28, y + 382, w - 56, 1, C_OUTLINE);
        snprintf(t, sizeof(t), TR("FTP: %s   puerto %d   (sin usuario ni clave)"), r->ip, REC_FTP);
        gfx_text_fit(x + 28, y + 398, 17, w - 56, C_ON_VAR, t);
        gfx_rect(x + 28, y + 428, w - 56, 1, C_OUTLINE);
        if (r->notras) { /* v0.20.38 */
            snprintf(t, sizeof(t), r->notras == 1 ? TR("Se ve otra Switch: %s") : TR("Se ven otras Switch: %s y %d más"), r->otra[0].nombre, r->notras - 1);
        } else {
            snprintf(t, sizeof(t), TR("¿De una Switch a otra? Abre esta pantalla en las dos"));
        }
        gfx_text_fit(x + 28, y + 448, 18, w - 56, r->notras ? C_GREEN : C_ON_VAR, t);
        gfx_text_fit(x + 28, y + 476, 18, w - 56, C_ON, r->notras ? "Pulsa A para mandarle un juego." : "y pulsa A en la que tiene el juego.");
    }

    x = 620, w = UI_W - 40 - x;
    gfx_rrect(x, y, w, h, 20, C_SURF);
    if (!r->n) {
        gfx_text_center(x, w, y + h / 2 - 30, 24, C_ON, "Esperando juegos...");
        gfx_text_center(x, w, y + h / 2 + 8, 18, C_ON_VAR, "Aquí se ve cómo van llegando.");
    }
    for (int i = 0; i < r->n; i++) {
        const RecItem *it = &r->item[i];
        int iy = y + 18 + i * 85;
        uint32_t col = it->estado == REC_MAL ? C_ERROR : it->estado == REC_CORTADO || (it->estado == REC_LISTO && it->nota[0]) ? C_WARN :
                       it->estado == REC_LISTO ? C_GREEN : C_ON_VAR;
        gfx_text_fit(x + 24, iy, 20, w - 130, C_ON, it->nombre);
        fmt_size(it->hecho, a, sizeof(a));
        fmt_size(it->total, b, sizeof(b));
        unsigned pm = it->estado == REC_LISTO ? 1000 : it->total ? (unsigned)(it->hecho * 1000 / it->total) : 0;
        pm = pm > 1000 ? 1000 : pm;
        if (it->total || it->estado == REC_LISTO) {
            snprintf(t, sizeof(t), "%u%%", pm / 10);
            gfx_text(x + w - 24 - gfx_text_width(18, t), iy + 2, 18, C_ON_VAR, t);
        }
        gfx_rrect(x + 24, iy + 32, w - 48, 6, 3, C_SURF_TOP);
        int bw = (int)((unsigned)(w - 48) * pm / 1000);
        if (bw > 6) {
            gfx_rrect(x + 24, iy + 32, bw, 6, 3, C_GREEN);
        }
        if (it->estado == REC_LISTO) {
            snprintf(t, sizeof(t), it->nota[0] ? "%s" : TR("Listo"), it->nota);
        } else if (it->estado == REC_MAL) {
            snprintf(t, sizeof(t), "%s", it->nota);
        } else if (it->estado == REC_ABRIENDO && !it->total) { /* v0.20.45 */
            snprintf(t, sizeof(t), TR("Ya llegó. Falta descomprimirlo: deja abierta esta pantalla"));
        } else if (it->estado == REC_CORTADO) {
            snprintf(t, sizeof(t), TR("Se cortó en %s. Al enviarlo otra vez, sigue donde iba."), a);
        } else if (!it->total) {
            snprintf(t, sizeof(t), "%s  ·  %.1f MB/s", a, it->mbs);
        } else {
            unsigned s1 = it->mbs > 0.05 ? (unsigned)((double)(it->total - it->hecho) / 1e6 / it->mbs) : 0;
            int n = snprintf(t, sizeof(t), TR("%s%s de %s  ·  %.1f MB/s"), it->estado == REC_ABRIENDO ? TR("Descomprimiendo: ") : "", a, b, it->mbs);
            if (s1 >= 60) {
                snprintf(t + n, sizeof(t) - (size_t)n, TR("  ·  faltan %u min"), (s1 + 59) / 60);
            } else if (s1) {
                snprintf(t + n, sizeof(t) - (size_t)n, TR("  ·  faltan %u s"), s1);
            }
        }
        gfx_text_fit(x + 24, iy + 46, 17, w - 48, col, t);
    }
    Hint k[] = {{"A", "Enviar a otra Switch"}, {"B", "Volver"}, {"+", "Salir"}};
    int skip = s->ncards && r->ip[0] ? 0 : 1;
    bottom_bar(k + skip, 3 - skip);
}

/* ---- v0.20.38: mandar un juego a otra Switch ---- */

#define MAN_Y 104
#define MAN_H (BOTBAR_Y - 20 - MAN_Y)
#define MAN_X 40  /* las consolas */
#define MAN_W 470
#define MAN_CY (MAN_Y + 66)
#define MAN_CH 74
#define MAN_X2 530 /* los juegos */
#define MAN_W2 (UI_W - 40 - MAN_X2)
#define MAN_JY (MAN_Y + 14)
#define MAN_JH 56
#define MAN_AVANCE 124

int ui_mandar_rows(const UiState *s) { return (MAN_H - 20 - (s->man.estado ? MAN_AVANCE : 0)) / MAN_JH; }

bool ui_mandar_consola(const UiState *s, int i, RecOtra *o)
{
    if (i < s->rec.notras) {
        *o = s->rec.otra[i];
        return false;
    }
    memset(o, 0, sizeof(*o));
    snprintf(o->ip, sizeof(o->ip), "%s", s->man_mano);
    snprintf(o->nombre, sizeof(o->nombre), TR("Dirección escrita a mano"));
    o->puerto = REC_WEB;
    return true;
}

int ui_mandar_consolas(const UiState *s)
{
    for (int i = 0; i < s->rec.notras; i++) { /* la escrita a mano ya se ve sola */
        if (!strcmp(s->rec.otra[i].ip, s->man_mano)) {
            return s->rec.notras;
        }
    }
    return s->rec.notras + (s->man_mano[0] ? 1 : 0);
}

int ui_mandar_at(const UiState *s, int x, int y)
{
    if (s->man_dir) {
        return -1;
    }
    if (x >= MAN_X && x < MAN_X + MAN_W && y >= MAN_CY) {
        int i = (y - MAN_CY) / MAN_CH;
        return i < ui_mandar_consolas(s) ? UI_MAN_CONSOLA + i : -1;
    }
    if (x >= MAN_X2 && x < UI_W - 40 && y >= MAN_JY) {
        int i = (y - MAN_JY) / MAN_JH;
        return i < ui_mandar_rows(s) && s->man_first + i < s->ncards ? s->man_first + i : -1;
    }
    return -1;
}

static void draw_mandar(const UiState *s)
{
    const RecInfo *r = &s->rec;
    const ManInfo *m = &s->man;
    const bool yendo = m->estado == MAN_YENDO || m->estado == MAN_ESPERA;
    char t[256], a[32], b[32];
    top_bar(s, "Enviar un juego a otra Switch, por el mismo Wi-Fi");

    int x = MAN_X, w = MAN_W, y = MAN_Y, h = MAN_H, n = ui_mandar_consolas(s);
    gfx_rrect(x, y, w, h, 20, C_SURF);
    if (!r->ip[0]) {
        gfx_text(x + 28, y + 30, 26, C_WARN, "Sin Wi-Fi");
        gfx_text_fit(x + 28, y + 76, 19, w - 56, C_ON_VAR, "Conecta la consola en sus ajustes de Internet.");
    } else if (s->man_dir) {
        const char *p = strrchr(r->ip, '.');
        gfx_text(x + 28, y + 24, 22, C_ON, "Dirección de la otra Switch");
        gfx_text_fit(x + 28, y + 62, 17, w - 56, C_ON_VAR, "Sale en su pantalla \"Pasar juegos por Wi-Fi\".");
        gfx_rrect(x + 28, y + 104, w - 56, 104, 18, C_GREEN_BG);
        snprintf(t, sizeof(t), "%.*s%d", p ? (int)(p - r->ip) + 1 : 0, r->ip, s->man_num);
        gfx_text_center(x + 28, w - 56, y + 132, 42, C_GREEN, t);
        gfx_text_fit(x + 28, y + 232, 19, w - 56, C_ON, "Arriba y abajo: de uno en uno");
        gfx_text_fit(x + 28, y + 262, 19, w - 56, C_ON, "Izquierda y derecha: de diez en diez");
        gfx_text_fit(x + 28, y + 304, 17, w - 56, C_ON_VAR, "Lo demás es igual: están en la misma red.");
    } else {
        gfx_text(x + 28, y + 24, 22, C_ON, n ? "¿A cuál Switch?" : "Buscando la otra Switch...");
        for (int i = 0; i < n; i++) {
            RecOtra o;
            bool mano = ui_mandar_consola(s, i, &o), esta = !strcmp(o.ip, s->man_ip);
            int cy = MAN_CY + i * MAN_CH;
            gfx_rrect(x + 16, cy, w - 32, MAN_CH - 8, 14, esta ? C_GREEN_BG : C_SURF_TOP);
            gfx_circle(x + 46, cy + 33, 11, esta ? C_GREEN : C_OUTLINE);
            gfx_circle(x + 46, cy + 33, 8, esta ? C_GREEN : C_SURF_TOP);
            gfx_text_fit(x + 72, cy + 9, 21, w - 110, C_ON, o.nombre);
            snprintf(t, sizeof(t), mano ? "%s" : "%s  ·  XboxNX %s", o.ip, o.version);
            gfx_text_fit(x + 72, cy + 38, 16, w - 110, C_ON_VAR, t);
        }
        if (!n) {
            static const char *const l[] = {"En la otra abre XboxNX y entra a:", "+ y −  >  General  >  Pasar juegos por Wi-Fi",
                                            "En cuanto la abra, aparece aquí sola."};
            for (int i = 0; i < 3; i++) {
                gfx_text_fit(x + 28, y + 76 + i * 34, 19, w - 56, i == 1 ? C_GREEN : C_ON_VAR, l[i]);
            }
        }
        gfx_text_fit(x + 28, y + h - 92, 17, w - 56, C_ON_VAR, "¿No sale? Con X escribes su dirección. Hay Wi-Fi");
        gfx_text_fit(x + 28, y + h - 68, 17, w - 56, C_ON_VAR, "de invitados que no dejan que se vean entre sí.");
        snprintf(t, sizeof(t), TR("Ésta: %s  ·  %s"), r->nombre, r->ip);
        gfx_text_fit(x + 28, y + h - 36, 17, w - 56, C_ON_VAR, t);
    }

    x = MAN_X2, w = MAN_W2;
    gfx_rrect(x, y, w, h, 20, C_SURF);
    int filas = ui_mandar_rows(s);
    for (int i = 0; i < filas && s->man_first + i < s->ncards; i++) {
        int k = s->man_first + i, iy = MAN_JY + i * MAN_JH;
        const UiCard *c = &s->cards[k];
        if (k == s->man_sel) {
            gfx_rrect(x + 12, iy, w - 24, MAN_JH - 4, 12, C_SURF_TOP);
            gfx_rrect_outline(x + 12, iy, w - 24, MAN_JH - 4, 12, 3, C_GREEN);
        }
        fmt_size(c->size, a, sizeof(a));
        gfx_text(x + w - 30 - gfx_text_width(17, a), iy + 17, 17, C_ON_VAR, a);
        gfx_text_fit(x + 30, iy + 7, 20, w - 180, C_ON, c->title[0] ? c->title : c->file);
        gfx_text_fit(x + 30, iy + 32, 14, w - 180, C_ON_VAR, c->file);
    }
    if (m->estado) {
        int py = y + h - MAN_AVANCE;
        uint32_t col = m->estado == MAN_MAL ? C_ERROR : m->estado == MAN_LISTO ? (m->nota[0] ? C_WARN : C_GREEN) : m->estado == MAN_YENDO ? C_ON_VAR : C_WARN;
        unsigned pm = m->estado == MAN_LISTO ? 1000 : m->total ? (unsigned)(m->hecho * 1000 / m->total) : 0;
        pm = pm > 1000 ? 1000 : pm;
        gfx_rect(x + 24, py, w - 48, 1, C_OUTLINE);
        snprintf(t, sizeof(t), "%u%%", pm / 10);
        gfx_text(x + w - 24 - gfx_text_width(20, t), py + 16, 20, C_ON, t);
        gfx_text_fit(x + 24, py + 16, 20, w - 130, C_ON, m->nombre);
        gfx_rrect(x + 24, py + 52, w - 48, 8, 4, C_SURF_TOP);
        int bw = (int)((unsigned)(w - 48) * pm / 1000);
        if (bw > 8) {
            gfx_rrect(x + 24, py + 52, bw, 8, 4, C_GREEN);
        }
        if (m->nota[0]) {
            snprintf(t, sizeof(t), "%s", m->nota);
        } else if (m->estado == MAN_LISTO) {
            snprintf(t, sizeof(t), TR("Listo: ya está en la otra Switch"));
        } else {
            fmt_size(m->hecho, a, sizeof(a));
            fmt_size(m->total, b, sizeof(b));
            int q = snprintf(t, sizeof(t), TR("%s de %s  ·  %.1f MB/s"), a, b, m->mbs);
            unsigned s1 = m->mbs > 0.05 ? (unsigned)((double)(m->total - m->hecho) / 1e6 / m->mbs) : 0;
            if (s1) {
                snprintf(t + q, sizeof(t) - (size_t)q, s1 >= 60 ? TR("  ·  faltan %u min") : TR("  ·  faltan %u s"), s1 >= 60 ? (s1 + 59) / 60 : s1);
            }
        }
        gfx_text_fit(x + 24, py + 76, 18, w - 48, col, t);
    }
    if (s->man_dir) {
        Hint k[] = {{"A", "Usar esta"}, {"B", "Cancelar"}};
        bottom_bar(k, 2);
    } else if (yendo) {
        Hint k[] = {{"B", "Detener"}, {"+", "Salir"}};
        bottom_bar(k, 2);
    } else {
        Hint k[] = {{"A", "Enviar"}, {"X", "Escribir dirección"}, {"B", "Volver"}, {"+", "Salir"}};
        int skip = n && s->ncards ? 0 : 1;
        bottom_bar(k + skip, 4 - skip);
    }
}

/* ---- v0.20.33: preparar Insignia ---- */

static void draw_insignia(const UiState *s)
{
    const RecInfo *r = &s->rec;
    char t[160];
    top_bar(s, "Preparar Insignia (Xbox Live)  ·  cada quien con su propia consola y su cuenta");
    int x = 40, w = 600, y = 104, h = BOTBAR_Y - 20 - y;
    gfx_rrect(x, y, w, h, 20, C_SURF);
    gfx_text(x + 28, y + 24, 22, C_ON, "En una computadora, en el mismo Wi-Fi, abre:");
    gfx_rrect(x + 28, y + 66, w - 56, 84, 18, r->ip[0] ? C_GREEN_BG : C_WARN_BG);
    if (r->ip[0]) {
        snprintf(t, sizeof(t), "%s:%d/insignia", r->ip, REC_WEB);
        gfx_text_center(x + 28, w - 56, y + 90, 34, C_GREEN, t);
    } else {
        gfx_text_center(x + 28, w - 56, y + 94, 24, C_WARN, "Sin Wi-Fi: conecta la consola a Internet");
    }
    static const char *const l[] = {"Esa página explica todo paso a paso, con los enlaces oficiales:",
                                    "·  generar tu EEPROM y registrarla en Insignia con xemu",
                                    "·  poner los DNS de Insignia (46.101.64.175) y crear tu cuenta", "·  sacar de xemu los tres datos y mandarlos aquí"};
    for (int i = 0; i < 4; i++) {
        gfx_text_fit(x + 28, y + 178 + i * 32, 19, w - 56, i ? C_ON : C_ON_VAR, l[i]);
    }
    gfx_rect(x + 28, y + 326, w - 56, 1, C_OUTLINE);
    gfx_text_fit(x + 28, y + 346, 18, w - 56, C_ON_VAR, "¿Está en otra red? Baja en ella Preparar_Insignia.html, de");
    gfx_text_fit(x + 28, y + 372, 18, w - 56, C_ON, "github.com/linkinterk/XboxNX/releases");
    gfx_text_fit(x + 28, y + 398, 18, w - 56, C_ON_VAR, "y copia a la SD la carpeta que te guarda.");
    gfx_text_fit(x + 28, y + 456, 17, w - 56, C_WARN, "No le pases estos archivos a nadie: son tu consola y tu cuenta.");

    x = 660, w = UI_W - 40 - x;
    const LiveHay *q = &s->hay;
    const struct {
        int st;
        const char *n, *si, *no, *mal;
    } f[] = {{q->eeprom, "EEPROM", "Está, y es válida", "Falta: es la identidad de tu consola", "Está, pero no es una EEPROM de Xbox válida"},
             {q->cuenta, "Cuenta de Xbox Live", "Está", "Falta: se crea en el menú de Xbox, en xemu", "Está, pero sin ninguna cuenta"},
             {q->claves, "Claves del juego", q->halo2 ? "Están las de Halo 2" : "Están, pero no las de Halo 2", "Faltan: salen de xemu con el juego abierto",
              "El archivo no mide lo que debe"}};
    bool todo = true;
    for (int i = 0; i < 3; i++) {
        int fy = y + i * 108;
        bool ok = f[i].st == 1;
        todo &= ok;
        gfx_rrect(x, fy, w, 96, 18, C_SURF);
        gfx_circle(x + 48, fy + 48, 22, ok ? C_GREEN_BG : f[i].st < 0 ? C_ERROR_BG : C_SURF_TOP);
        gfx_text_center(x + 26, 44, fy + 37, 19, ok ? C_GREEN : f[i].st < 0 ? C_ERROR : C_ON_VAR, ok ? "OK" : f[i].st < 0 ? "!" : "–");
        gfx_text(x + 88, fy + 20, 22, C_ON, f[i].n);
        gfx_text_fit(x + 88, fy + 52, 18, w - 110, ok ? C_GREEN : f[i].st < 0 ? C_ERROR : C_ON_VAR, ok ? f[i].si : f[i].st < 0 ? f[i].mal : f[i].no);
    }
    int ay = y + 3 * 108;
    gfx_rrect(x, ay, w, h - 3 * 108, 18, todo ? C_GREEN_BG : C_SURF);
    if (todo) {
        gfx_text(x + 28, ay + 24, 22, C_GREEN, "Está todo");
        gfx_text_fit(x + 28, ay + 60, 18, w - 56, C_ON, s->insignia_on ? "Insignia está encendida. Abre Halo 2 y entra a Xbox Live." : "Pulsa A para encender Insignia. Luego abre Halo 2");
        gfx_text_fit(x + 28, ay + 88, 18, w - 56, C_ON, s->insignia_on ? "La primera vez pide una actualización: acéptala." : "y entra a Xbox Live.");
        gfx_text_fit(x + 28, ay + 130, 17, w - 56, C_ON_VAR, "Tus partidas son las mismas con Insignia o sin él.");
    } else {
        gfx_text_fit(x + 28, ay + 24, 19, w - 56, C_ON, "Aquí se ve cómo van llegando.");
        gfx_text_fit(x + 28, ay + 56, 18, w - 56, C_ON_VAR, "Van en sd:/switch/XboxNX. Para jugar solo, o en");
        gfx_text_fit(x + 28, ay + 82, 18, w - 56, C_ON_VAR, "System Link, no hace falta ninguno.");
    }
    Hint k[] = {{"A", "Encender Insignia"}, {"B", "Volver"}, {"+", "Salir"}};
    int skip = todo && !s->insignia_on ? 0 : 1;
    bottom_bar(k + skip, 3 - skip);
}

/* ---- v0.20.53: la misma partida, guardada distinta con Insignia y sin él ---- */

void ui_fecha(int64_t t, char *o, size_t n)
{
    static const char *const m[] = {"ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic"};
    time_t v = (time_t)t;
    struct tm *tm = t > 0 ? localtime(&v) : NULL;
    if (!tm) {
        snprintf(o, n, TR("sin fecha"));
        return;
    }
    if (TR("12 horas")[0] == '2') { /* donde se usa la hora de 24 */
        snprintf(o, n, "%d %s, %d:%02d", tm->tm_mday, TR(m[tm->tm_mon % 12]), tm->tm_hour, tm->tm_min);
        return;
    }
    snprintf(o, n, "%d %s, %d:%02d %s", tm->tm_mday, TR(m[tm->tm_mon % 12]), tm->tm_hour % 12 ? tm->tm_hour % 12 : 12, tm->tm_min,
             tm->tm_hour < 12 ? TR("a. m.") : TR("p. m."));
}

#define PAR_Y 250
#define PAR_H 220
#define PAR_W 560
#define PAR_X(i) (UI_W / 2 - PAR_W - 20 + (i) * (PAR_W + 40))

int ui_partida_at(int x, int y)
{
    for (int i = 0; i < 2; i++) {
        if (x >= PAR_X(i) && x < PAR_X(i) + PAR_W && y >= PAR_Y && y < PAR_Y + PAR_H) {
            return i;
        }
    }
    return -1;
}

static void draw_partidas(const UiState *s)
{
    char t[120], f[48];
    top_bar(s, "Tus partidas guardadas");
    snprintf(t, sizeof(t), TR("%.60s tiene dos avances distintos"), s->sel < s->ncards ? s->cards[s->sel].title : TR("Este juego"));
    gfx_text_center(40, UI_W - 80, 124, 30, C_ON, t);
    gfx_text_center(40, UI_W - 80, 174, 20, C_ON_VAR, "Uno lo guardaste con Insignia apagado y el otro con Insignia encendido. ¿Con cuál sigues?");
    int64_t a[2] = {s->part.con ? s->part.de_otra : s->part.de_ahora, s->part.con ? s->part.de_ahora : s->part.de_otra};
    for (int i = 0; i < 2; i++) {
        int x = PAR_X(i);
        gfx_rrect(x, PAR_Y, PAR_W, PAR_H, 22, C_SURF);
        if (i == s->part_sel) {
            gfx_rrect_outline(x, PAR_Y, PAR_W, PAR_H, 22, 4, C_GREEN);
        }
        gfx_text_center(x, PAR_W, PAR_Y + 34, 26, i == s->part_sel ? C_GREEN : C_ON, i ? "Con Insignia" : "Sin Insignia");
        gfx_text_center(x, PAR_W, PAR_Y + 88, 18, C_ON_VAR, "Guardado por última vez:");
        ui_fecha(a[i], f, sizeof(f));
        gfx_text_center(x, PAR_W, PAR_Y + 118, 28, C_ON, f);
        if (a[i] > 0 && a[i] > a[!i]) {
            gfx_text_center(x, PAR_W, PAR_Y + 168, 18, C_GREEN, "el más reciente");
        }
    }
    gfx_text_center(40, UI_W - 80, 506, 20, C_ON, "El otro no se borra.");
    gfx_text_center(40, UI_W - 80, 538, 19, C_ON_VAR, "Puedes cambiar cuando quieras: elige el juego, pulsa + y − juntos, y en General está «Avance guardado».");
    Hint k[] = {{"A", "Seguir con este"}, {"B", "Volver"}, {"+", "Salir"}};
    bottom_bar(k, 3);
}

/* ---- etapas del proyecto ---- */

typedef struct Stage {
    const char *id, *name, *what;
    int state; /* 0 lista, 1 en curso, 2 pendiente */
} Stage;

static const Stage k_stages[] = {
    {"1", "Cargador", "Biblioteca de juegos, lectura de la ISO y del default.xbe, pruebas del hardware", 0},
    {"2a", "Memoria", "Los 64 MB del Xbox y el juego cargado en ellos", 0},
    {"2b", "CPU (intérprete)", "Las instrucciones del Pentium III del Xbox, con x87, MMX y SSE", 0},
    {"2c", "Arranque", "El hilo de arranque y el registro de cada llamada al kernel", 0},
    {"3a", "Kernel: memoria y objetos", "Memoria, eventos, semáforos, mutex", 0},
    {"3b", "Kernel: hilos y tiempo", "Hilos con prioridades, esperas, temporizadores, DPC", 0},
    {"3c", "Kernel: archivos", "D: desde la ISO, disco duro del Xbox en la SD", 0},
    {"3d", "Kernel: sistema", "Configuración (EEPROM), cadenas, criptografía, AV, HAL", 0},
    {"3e", "Hardware simulado", "Registros del GPU, vblank, interrupciones, USB, red", 0},
    {"3f", "Audio", "El chip de audio completo, con sus voces y efectos", 0},
    {"4a", "Pantalla", "La imagen del Xbox, cuadros, borrado de pantalla", 0},
    {"4b", "Dibujo por software", "Vertex shaders, texturas, combiners y mezcla en la CPU", 0},
    {"3g", "Controles", "El control de la Switch como control del Xbox (USB y XID)", 0},
    {"5a", "Optimización 1", "Intérprete ~40% más rápido, dibujo en 3 núcleos, reloj ajustable", 0},
    {"5b", "Optimización 2", "Flags perezosos: el intérprete ~70% más rápido que al principio", 0},
    {"5c", "Optimización 3", "El audio (DSP) en su propio núcleo, junto al intérprete", 0},
    {"3h", "Sonido", "El audio del Xbox por la bocina de la Switch", 0},
    {"2d.1", "Bloques decodificados", "Código entendido una vez y guardado: ~1,8x; MMX del video 2,4x", 0},
    {"2d.2", "JIT a ARM64", "Bloques traducidos a código de la Switch (mov, alu, pila, memoria)", 0},
    {"2d.3", "JIT ampliado", "x87, SSE, MMX, inc/dec, desplazamientos, call/ret en el JIT", 0},
    {"4c", "Gráficos por GPU", "Triángulos, texturas y combiners en la gráfica de la Switch", 0},
    {"5", "Halo 2 jugable", "La velocidad general, hasta jugarlo casi todo a 30 FPS", 0},
    /* v0.20.64: lo que vino después, y lo que falta */
    {"6", "Vulkan", "La gráfica con NVK, resolución automática y texturas nítidas", 0},
    {"7", "Pasar juegos por Wi-Fi", "Desde el teléfono, la computadora u otra Switch", 0},
    {"8", "Hasta cuatro controles", "Cada uno es un jugador, con su vibración", 0},
    {"9", "Red", "System Link por Wi-Fi e Insignia (Xbox Live)", 0},
    {"10", "Más juegos", "Cada juego nuevo pide sus arreglos", 1},
    {"11", "30 FPS en todos", "Los juegos que todavía bajan en las escenas cargadas", 1},
    {"12", "Sombras proyectadas", "Las de un foco sobre el escenario, como en Shaolin Monks", 2},
    {"13", "Cambiar botones y chat de voz", "", 2},
};
#define NSTAGES ((int)(sizeof(k_stages) / sizeof(k_stages[0])))
#define STAGE_ROW 22

int ui_stage_count(void) { return NSTAGES; }
int ui_stage_rows(void) { return (BOTBAR_Y - 20 - 160) / STAGE_ROW; }

static void draw_stages(const UiState *s)
{
    int n[3] = {0};
    for (int i = 0; i < NSTAGES; i++) {
        n[k_stages[i].state]++;
    }
    char sub[96];
    snprintf(sub, sizeof(sub), TR("Etapas: %d de %d listas · %d en curso · %d pendientes"), n[0], NSTAGES, n[1], n[2]);
    top_bar(s, sub);
    int x = 40, w = UI_W - 80, y = 104;
    gfx_rrect(x, y, w, BOTBAR_Y - 20 - y, 20, C_SURF);
    gfx_rect(x, y + 10, w, 38, C_SURF_HI);
    gfx_text(x + 20, y + 18, 17, C_ON_VAR, "Etapa");
    gfx_text(x + 110, y + 18, 17, C_ON_VAR, "Nombre");
    gfx_text(x + 420, y + 18, 17, C_ON_VAR, "Qué hace");
    gfx_text(x + w - 150, y + 18, 17, C_ON_VAR, "Estado");
    int rows = ui_stage_rows();
    int first = s->stage_scroll;
    int ry = y + 58;
    for (int i = first; i < NSTAGES && i < first + rows; i++) {
        const Stage *st = &k_stages[i];
        uint32_t col = st->state == 0 ? C_GREEN : st->state == 1 ? HEX(0x6AB7FF) : C_ON_VAR;
        if (st->state == 1) {
            gfx_rect(x, ry - 5, w, STAGE_ROW, HEX(0x1E3346));
        } else if ((i - first) % 2) {
            gfx_rect(x, ry - 5, w, STAGE_ROW, HEX(0x232323));
        }
        gfx_circle(x + 24, ry + 9, 5, col);
        gfx_text(x + 40, ry, 17, C_ON, st->id);
        gfx_text_fit(x + 110, ry, 17, 290, st->state == 2 ? C_ON_VAR : C_ON, st->name);
        gfx_text_fit(x + 420, ry + 1, 15, w - 420 - 170, C_ON_VAR, st->what);
        gfx_text(x + w - 150, ry, 17, col, st->state == 0 ? "Lista" : st->state == 1 ? "En curso" : "Pendiente");
        ry += STAGE_ROW;
    }
    Hint h[] = {{"B", "Volver"}};
    bottom_bar(h, 1);
}

/* ---- v0.20.63: invitar un cafecito ---- */

/* El humito: tres hilos que suben ondeando desde (cx, y) y se deshacen arriba */
static void humito(int cx, int y, int w, int h, unsigned ms)
{
    const float t = (float)(ms % 600000u) / 1000.0f, dospi = 6.2831853f;
    for (int f = 0; f < h; f++) {
        const float v = ((float)f + 0.5f) / (float)h; /* 0 en la taza, 1 arriba */
        const float a = (v < 0.15f ? v / 0.15f : 1.0f) * (1.0f - v) * (v < 0.6f ? 1.0f : (1.0f - v) / 0.4f);
        float eje[3], gordo = (float)w * (0.035f + 0.075f * v), al[3];
        for (int i = 0; i < 3; i++) {
            const float fi = (float)i * 2.1f;
            eje[i] = (float)w * (0.5f + 0.24f * (float)(i - 1) + (0.015f + 0.085f * v) * sinf(dospi * (v * 1.15f - t * 0.38f) + fi));
            al[i] = a * (0.62f + 0.38f * sinf(dospi * (v * 0.9f - t * 0.27f) + fi * 1.7f)) * (i == 1 ? 190.0f : 150.0f);
        }
        for (int c = 0; c < w; c++) {
            float s = 0;
            for (int i = 0; i < 3; i++) {
                const float d = ((float)c + 0.5f - eje[i]) / gordo, k = 1.0f - d * d;
                s += k > 0 ? al[i] * k * k : 0;
            }
            if (s >= 1.0f) {
                gfx_rect(cx - w / 2 + c, y - f, 1, 1, WITH_ALPHA(HEX(0xF2F4F5), (uint32_t)(s > 215.0f ? 215.0f : s)));
            }
        }
    }
}

/* La taza, de s de ancho, parada en (cx, y); con el humito mide unas 1,7 s de alto */
static void taza(int cx, int y, int s, unsigned ms)
{
    const uint32_t loza = HEX(0xECEFF1), sombra = HEX(0xC3CBD0), cafe = HEX(0x5D3A24), clarito = HEX(0x8A5A3A);
    const int alto = s * 74 / 100, top = y - s * 5 / 100 - alto, x = cx - s / 2;
    gfx_rrect(cx - s * 78 / 100, y - s * 7 / 100, s * 156 / 100, s * 9 / 100, s * 9 / 200, sombra); /* el plato */
    gfx_rrect(cx - s * 78 / 100, y - s * 9 / 100, s * 156 / 100, s * 8 / 100, s * 8 / 200, loza);
    gfx_rrect_outline(cx + s * 34 / 100, top + s * 13 / 100, s * 40 / 100, s * 38 / 100, s * 19 / 100, s * 8 / 100, sombra); /* el asa */
    gfx_rrect(x, top, s, alto, s * 36 / 100, loza);
    gfx_rect(x, top, s, alto / 2, loza);
    gfx_rrect(x, top - s * 8 / 100, s, s * 16 / 100, s * 8 / 100, sombra); /* el borde y el café */
    gfx_rrect(x + s * 3 / 100, top - s * 6 / 100, s * 94 / 100, s * 12 / 100, s * 6 / 100, cafe);
    gfx_rrect(x + s * 14 / 100, top - s * 3 / 100, s * 40 / 100, s * 4 / 100, s * 2 / 100, clarito);
    app_logo(cx - s * 16 / 100, top + s * 21 / 100, s * 32 / 100);
    humito(cx, top - s * 2 / 100, s * 84 / 100, s * 86 / 100, ms);
}

/* El aviso, una sola vez y encima de la biblioteca: sube desde abajo */
static void draw_cafe_aviso(const UiState *s)
{
    const int w = 760, h = 330, x = (UI_W - w) / 2;
    float p = s->cafe_ms >= 420 ? 1.0f : (float)s->cafe_ms / 420.0f;
    p = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
    const int y = 180 + (int)((1.0f - p) * 120.0f);
    gfx_rect(0, 0, UI_W, UI_H, WITH_ALPHA(HEX(0x000000), (uint32_t)(p * 170.0f)));
    gfx_rrect(x, y, w, h, 24, C_SURF_HI);
    gfx_rrect_outline(x, y, w, h, 24, 2, C_GREEN_MID);
    taza(x + 160, y + 276, 150, s->cafe_ms);
    const int tx = x + 320, tw = w - 320 - 36;
    gfx_text_fit(tx, y + 48, 32, tw, C_ON, "¿Me invitas un cafecito?");
    gfx_text_fit(tx, y + 112, 20, tw, C_ON_VAR, "XboxNX es gratis y así se queda.");
    gfx_text_fit(tx, y + 142, 20, tw, C_ON_VAR, "Si te gusta y quieres ayudar a que");
    gfx_text_fit(tx, y + 172, 20, tw, C_ON_VAR, "siga mejorando, puedes invitarme uno.");
    gfx_text_fit(tx, y + 226, 17, tw, C_GREEN, "Este aviso sale una sola vez.");
    gfx_text_fit(tx, y + 252, 17, tw, C_ON_VAR, "Después queda en el menú, en General.");
    gfx_rect(0, BOTBAR_Y, UI_W, UI_H - BOTBAR_Y, C_BG);
    Hint b[] = {{"A", "Ver cómo"}, {"B", "Ahora no"}};
    bottom_bar_hot(b, 2, 0);
}

#define CAFE_X 560
#define CAFE_Y 104

static void cafe_ficha(int i, int *x, int *w)
{
    const int n = cafe_vias(), ancho = UI_W - 40 - CAFE_X - 48;
    *w = (ancho - 12 * (n - 1)) / (n > 0 ? n : 1);
    *x = CAFE_X + 24 + i * (*w + 12);
}

int ui_cafe_at(int px, int py)
{
    for (int i = 0; i < cafe_vias(); i++) {
        int x, w;
        cafe_ficha(i, &x, &w);
        if (px >= x && px < x + w && py >= CAFE_Y + 12 && py < CAFE_Y + 76) {
            return i;
        }
    }
    return -1;
}

static void draw_cafe(const UiState *s)
{
    const CafeVia *v = cafe_via(s->cafe_sel);
    const int h = BOTBAR_Y - 20 - CAFE_Y;
    top_bar(s, "Invitar un cafecito");
    int x = 40, w = CAFE_X - 20 - x;
    gfx_rrect(x, CAFE_Y, w, h, 20, C_SURF);
    taza(x + w / 2 - 8, CAFE_Y + 312, 180, s->cafe_ms);
    gfx_text_center(x, w, CAFE_Y + 344, 28, C_ON, "¡Gracias!");
    gfx_text_center(x, w, CAFE_Y + 392, 19, C_ON_VAR, "XboxNX es gratis y así se queda.");
    gfx_text_center(x, w, CAFE_Y + 420, 19, C_ON_VAR, "Esto es solo si quieres ayudar.");
    gfx_text_center(x, w, CAFE_Y + 474, 17, C_ON_VAR, "Se manda desde tu teléfono, no desde aquí.");

    x = CAFE_X, w = UI_W - 40 - x;
    gfx_rrect(x, CAFE_Y, w, h, 20, C_SURF);
    for (int i = 0; i < cafe_vias(); i++) {
        int fx, fw;
        cafe_ficha(i, &fx, &fw);
        const bool es = i == s->cafe_sel;
        gfx_rrect(fx, CAFE_Y + 20, fw, 48, 24, es ? C_GREEN : C_VARIANT);
        gfx_text_center(fx, fw, CAFE_Y + 32, 21, es ? C_ON_GREEN : C_ON, cafe_via(i)->nombre);
    }
    if (v) {
        char t[192];
        snprintf(t, sizeof(t), "%s%s", v->antes, v->dir);
        gfx_text_center(x, w, CAFE_Y + 86, 19, C_ON_VAR, v->red[0] ? "Escanea esto con la app de tu billetera" : "Escanea esto con la cámara de tu teléfono");
        dibuja_qr(t, x + (w - 316) / 2, CAFE_Y + 116, 316);
        int tam = 24;
        while (tam > 15 && gfx_text_width(tam, v->dir) > w - 48) {
            tam--;
        }
        gfx_text_center(x, w, CAFE_Y + 456 - tam / 2, tam, C_GREEN, v->dir);
        if (v->red[0]) {
            snprintf(t, sizeof(t), TR("Solo %s por la %s: por otra red se pierde."), v->nombre, TR(v->red));
            gfx_text_center(x, w, CAFE_Y + 488, 18, C_WARN, t);
        }
    }
    Hint b[] = {{"A", "Cambiar"}, {"B", "Volver"}};
    const bool una = cafe_vias() < 2;
    bottom_bar(b + una, 2 - una);
}

/* v0.20.81: al elegir un juego, su portada va de donde está al centro, donde
 * sigue mientras carga, y lo demás se apaga */
static void draw_lanza(const UiState *s)
{
    const UiCard *c = &s->cards[s->sel];
    const float e = suave(s->lanza);
    int x, y, t;
    if (retro()) {
        rueda_pos(0, &x, &y, &t);
    } else {
        card_rect(s->sel, s->first_row, &x, &y);
        x += 15, y += 15, t = CARD_H - 30;
    }
    gfx_rect(0, 0, UI_W, UI_H, WITH_ALPHA(C_BG, (unsigned)(e * 235)));
    const float crece = 1 + 0.18f * sinf(s->lanza * 3.14159f); /* un poco más grande por el camino */
    const int l = (int)(((float)t + (160 - (float)t) * e) * crece);
    const int cx = (int)((float)(x + t / 2) + ((float)UI_W / 2 - (float)(x + t / 2)) * e), cy = (int)((float)(y + t / 2) + (290 - (float)(y + t / 2)) * e);
    thumb(&c->icon, c->title[0] ? c->title : c->file, cx - l / 2, cy - l / 2, l, l / 8);
}

/* v0.20.79: se quitó la memoria USB (o se durmió la consola) con el juego andando */
static void draw_usb_falta(const UiState *s)
{
    const int w = 700, h = 210, x = (UI_W - w) / 2, y = (UI_H - h) / 2;
    gfx_rrect(x, y, w, h, 24, C_SURF_HI);
    gfx_rrect_outline(x, y, w, h, 24, 2, C_GREEN_MID);
    gfx_text_center(x, w, y + 36, 30, C_ON, "Esperando a la memoria USB");
    gfx_text_center(x, w, y + 86, 20, C_ON_VAR, "Conéctala otra vez y el juego sigue donde iba.");
    gfx_text_center(x, w, y + 142, 18, C_ON_VAR, "Para salir del juego, mantén apretado B.");
    if (s->usb_sale) {
        gfx_rrect(x + 150, y + 176, w - 300, 8, 4, C_SURF);
        gfx_rrect(x + 150, y + 176, 8 + (w - 308) * (int)s->usb_sale / 100, 8, 4, C_GREEN);
    }
}

void ui_draw(const UiState *s)
{
    g_nhit = 0;
    const bool juego = s->screen == UI_RUN && s->run_screen;
    anima_empieza(s, juego);
    if (!juego) { /* la pantalla del Xbox se borra sola (en negro) */
        fondo_dibuja((Fondo)s->fondo, s->amb, s->screen != UI_LIBRARY, C_BG);
    }
    switch (s->screen) {
    case UI_LOADING: draw_loading(s); break;
    case UI_LIBRARY:
        draw_library(s);
        {
            char e[200]; /* v0.20.19: el envío de registros */
            uint32_t ec = env_estado() == ENV_ERROR ? C_WARN : env_estado() == ENV_LISTO ? C_GREEN : C_ON_VAR;
            env_texto(e, sizeof(e));
            if (s->album) { /* v0.20.33: así no alcanza la memoria para jugar */
                gfx_rrect(20, BOTBAR_Y - 64, UI_W - 40, 56, 12, C_WARN_BG);
                gfx_text_fit(36, BOTBAR_Y - 58, 17, UI_W - 72, C_WARN, "XboxNX se abrió desde el Álbum: así no alcanza la memoria y los juegos no arrancan.");
                gfx_text_fit(36, BOTBAR_Y - 34, 17, UI_W - 72, C_ON, "Sal, y abre el Homebrew Menu manteniendo R al abrir cualquier juego de la consola.");
            } else if (s->last_crash[0]) {
                gfx_rrect(20, BOTBAR_Y - 64, UI_W - 40, 56, 12, C_SURF_HI);
                gfx_text_fit(36, BOTBAR_Y - 58, 15, 400, C_GREEN, "La vez anterior XboxNX se cerró (cierre.txt.ant):");
                gfx_text_fit(460, BOTBAR_Y - 58, 15, UI_W - 496, ec, e);
                gfx_text_fit(36, BOTBAR_Y - 36, 15, UI_W - 72, C_ON, s->last_crash);
            } else if (e[0]) {
                gfx_text_fit(40, BOTBAR_Y - 42, 17, UI_W - 80, ec, e);
            }
        }
        break;
    case UI_DETAIL: draw_detail(s); break;
    case UI_PROBE: draw_probe(s); break;
    case UI_MEMORY: draw_memory(s); break;
    case UI_RUN: draw_run(s); break;
    case UI_STAGES: draw_stages(s); break;
    case UI_VERSIONS: draw_versions(s); break;
    case UI_RECIBIR: draw_recibir(s); break;
    case UI_INSIGNIA: draw_insignia(s); break;
    case UI_PARTIDAS: draw_partidas(s); break;
    case UI_MANDAR: draw_mandar(s); break;
    case UI_CAFE: draw_cafe(s); break;
    }
    if (s->cafe_aviso && s->screen == UI_LIBRARY) {
        draw_cafe_aviso(s);
    }
    if (s->menu && !(s->screen == UI_RUN && s->run_screen)) {
        draw_menu(s); /* v0.20.22: el mismo menú, de configuración (en el juego lo dibuja draw_run) */
    }
    if (s->usb_falta) {
        draw_usb_falta(s);
    }
    if (s->lanza > 0 && s->sel < s->ncards) {
        draw_lanza(s);
    }
    anima_termina();
}

/* ---- tarjetas ---- */

void ui_card_from_game(UiCard *c, const Game *g, const char *file, unsigned long long size, bool ok)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->file, sizeof(c->file), "%s", file);
    c->size = size;
    c->ok = ok;
    c->kind = g->disc_ok ? xdisc_kind(&g->disc) : NULL;
    if (ok) {
        snprintf(c->title, sizeof(c->title), "%s", g->xbe.title_name);
        c->title_id = g->xbe.title_id;
        c->region = g->xbe.region;
        c->version = g->xbe.version;
    } else {
        snprintf(c->error, sizeof(c->error), "%s", g->error);
    }
    if (g->icon.px) {
        size_t n = (size_t)g->icon.w * (size_t)g->icon.h * 4;
        c->icon.px = malloc(n);
        if (c->icon.px) {
            memcpy(c->icon.px, g->icon.px, n);
            c->icon.w = g->icon.w;
            c->icon.h = g->icon.h;
        }
    }
}

void ui_card_free(UiCard *c)
{
    ximage_free(&c->icon);
}
