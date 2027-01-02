/* XboxNX — los textos en otros idiomas (idioma.h). */
#include "idioma.h"
#include "idioma_textos.h"

#include <stdint.h>
#include <string.h>

#define N_TEXTOS (sizeof(k_textos) / sizeof(k_textos[0]))
#define CASILLAS 2048u /* potencia de 2, y más del doble de los textos */
_Static_assert(N_TEXTOS * 2 < CASILLAS, "CASILLAS: más");

static uint16_t g_casilla[CASILLAS]; /* la fila + 1; 0: libre */
static int g_idioma = IDIOMA_ES;

static uint32_t revuelve(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) {
        h = (h ^ (uint8_t)*s++) * 16777619u;
    }
    return h ^ h >> 15;
}

static const char *traduce(const char *s)
{
    for (uint32_t i = revuelve(s) & (CASILLAS - 1); g_casilla[i]; i = (i + 1) & (CASILLAS - 1)) {
        const char *const *f = k_textos[g_casilla[i] - 1];
        if (!strcmp(f[0], s)) {
            return f[g_idioma] ? f[g_idioma] : f[IDIOMA_EN] ? f[IDIOMA_EN] : s;
        }
    }
    return s;
}

void idioma_poner(int idioma)
{
    static int hecha;
    if (!hecha) {
        hecha = 1;
        for (unsigned k = 0; k < N_TEXTOS; k++) {
            uint32_t i = revuelve(k_textos[k][0]) & (CASILLAS - 1);
            while (g_casilla[i]) {
                i = (i + 1) & (CASILLAS - 1);
            }
            g_casilla[i] = (uint16_t)(k + 1);
        }
    }
    g_idioma = idioma >= 0 && idioma < IDIOMA_N ? idioma : IDIOMA_EN;
    g_traduce = g_idioma == IDIOMA_ES ? (const char *(*)(const char *))0 : traduce;
}

int idioma_actual(void) { return g_idioma; }

const char *idioma_nombre(int idioma)
{
    static const char *const n[IDIOMA_N] = {"Español", "English", "Português", "Français", "Italiano", "Deutsch"};
    return idioma >= 0 && idioma < IDIOMA_N ? n[idioma] : n[IDIOMA_EN];
}

int idioma_del_xbox(unsigned l)
{
    return l == 5 ? IDIOMA_ES : l == 9 ? IDIOMA_PT : l == 4 ? IDIOMA_FR : l == 6 ? IDIOMA_IT : l == 3 ? IDIOMA_DE : IDIOMA_EN;
}
