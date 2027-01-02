/*
 * XboxNX — v0.20.72: los textos en otros idiomas. El español es el del código y
 * la clave: TR("Salir") da "Exit" con el menú en inglés. gfx_text y las demás ya
 * traducen lo que les llega entero, así que TR solo hace falta en lo que se arma
 * con snprintf. Los textos: idiomas/textos.txt.
 */
#ifndef XBOXNX_IDIOMA_H
#define XBOXNX_IDIOMA_H

enum { IDIOMA_ES, IDIOMA_EN, IDIOMA_PT, IDIOMA_FR, IDIOMA_IT, IDIOMA_DE, IDIOMA_N };

/* Sin idioma.c (las pruebas de una sola parte), queda en español. */
__attribute__((weak)) const char *(*g_traduce)(const char *);

__attribute__((format_arg(1), unused)) static inline const char *TR(const char *s)
{
    return g_traduce && s ? g_traduce(s) : s;
}

void idioma_poner(int idioma);
int idioma_actual(void);
const char *idioma_nombre(int idioma); /* en su propio idioma */
int idioma_del_xbox(unsigned lenguaje); /* el número del Xbox (kernel_language_name) al de arriba; los demás, inglés */

#endif
