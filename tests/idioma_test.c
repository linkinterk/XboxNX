/* Los textos en otros idiomas (v0.20.72): cada uno se encuentra, lo que falta sale en
 * inglés, y los %... son los mismos en todos. */
#include "../source/idioma.c"

#include <stdio.h>

static int fallas;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fallas++; } } while (0)

/* los %... de un texto, seguidos */
static void espec(const char *s, char *o, size_t n)
{
    size_t k = 0;
    while (*s) {
        if (*s++ != '%') {
            continue;
        }
        if (*s == '%') { /* un % suelto */
            s++;
            continue;
        }
        while (*s && !strchr("diouxXeEfgGcsp", *s) && k + 2 < n) {
            o[k++] = *s++;
        }
        if (*s && k + 2 < n) {
            o[k++] = *s++, o[k++] = ' ';
        }
    }
    o[k] = 0;
}

int main(void)
{
    CHECK(!strcmp(TR("Salir"), "Salir"));
    for (int i = 0; i < IDIOMA_N; i++) {
        idioma_poner(i);
        CHECK(idioma_actual() == i && idioma_nombre(i)[0]);
        unsigned suyos = 0;
        for (unsigned k = 0; k < N_TEXTOS; k++) {
            const char *es = k_textos[k][0], *t = TR(es);
            char a[200], b[200];
            CHECK(t && t[0]);
            suyos += i && k_textos[k][i];
            CHECK(t == (i == IDIOMA_ES ? es : k_textos[k][i] ? k_textos[k][i] : k_textos[k][IDIOMA_EN]));
            if (strchr(es, '%') && !strstr(es, "~")) {
                espec(es, a, sizeof(a)), espec(t, b, sizeof(b));
                CHECK(!strcmp(a, b));
            }
        }
        CHECK(!strcmp(TR("esto no está"), "esto no está"));
        printf("%s: %u de %u\n", idioma_nombre(i), suyos, (unsigned)N_TEXTOS);
    }
    idioma_poner(99);
    CHECK(idioma_actual() == IDIOMA_EN && !strcmp(TR("Salir"), "Exit"));
    CHECK(idioma_del_xbox(5) == IDIOMA_ES && idioma_del_xbox(9) == IDIOMA_PT && idioma_del_xbox(2) == IDIOMA_EN);
    printf(fallas ? "%d fallas\n" : "todo bien\n", fallas);
    return fallas != 0;
}
