/* v0.20.45: sacar las ISO de un .zip o .7z (tests/arc_test.py hace los archivos).
 * arc_test ARCHIVO CARPETA [parar_en]: deja ahí lo que saca y dice cómo le fue. */
#define _GNU_SOURCE
#include "descomprime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *dir;
static FILE *o;
static uint64_t van, parar = UINT64_MAX, abiertos;
static char ruta[1200];

static bool lee(void *u, uint64_t off, void *b, size_t n) { return fseeko(u, (off_t)off, SEEK_SET) == 0 && fread(b, 1, n, u) == n; }

static int quiere(void *u, const char *n, uint64_t largo)
{
    (void)u;
    const char *b = strrchr(n, '/'), *e = strrchr(n, '.');
    b = b ? b + 1 : n;
    if (!e || strcasecmp(e, ".iso")) {
        return 0;
    }
    snprintf(ruta, sizeof(ruta), "%s/%s", dir, b);
    o = fopen(ruta, "wb");
    abiertos++;
    printf("%s %llu\n", b, (unsigned long long)largo);
    return o ? 1 : -1;
}

static bool pone(void *u, const uint8_t *b, size_t n)
{
    (void)u;
    van += n;
    return fwrite(b, 1, n, o) == n && van < parar;
}

static bool acaba(void *u, bool bien)
{
    (void)u;
    abiertos--;
    fclose(o);
    if (!bien) {
        remove(ruta);
    }
    return true;
}

static bool sigue(void *u) { (void)u; return true; }

int main(int argc, char **argv)
{
    FILE *f = argc > 2 ? fopen(argv[1], "rb") : NULL;
    if (!f) {
        return 9;
    }
    dir = argv[2];
    parar = argc > 3 ? strtoull(argv[3], NULL, 10) : parar;
    fseeko(f, 0, SEEK_END);
    ArcFuente a = {f, (uint64_t)ftello(f), lee};
    ArcSalida s = {NULL, quiere, pone, acaba, sigue};
    char mal[200];
    int c = arc_completo(&a);
    ArcRes r = arc_saca(&a, &s, mal, sizeof(mal));
    printf("completo %d resultado %d %s\n", c, r, mal);
    fclose(f);
    return abiertos ? 8 : (int)r;
}
