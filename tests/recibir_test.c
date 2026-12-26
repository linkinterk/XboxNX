/* v0.20.30: el servidor de "Pasar juegos", para tests/recibir_test.py.
 * Uso: recibir_test carpeta puerto_web puerto_ftp tope_de_trozo fat32 [carpeta_de_insignia]
 * Contesta a cada línea de la entrada con lo que vería la pantalla; "fin" cierra. */
#include "../source/recibir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    char l[64];
    if (argc < 6) {
        return 2;
    }
    recibir_prueba(atoi(argv[2]), atoi(argv[3]), strtoull(argv[4], NULL, 0), atoi(argv[5]) != 0);
    if (!recibir_abre(argv[1], "prueba", argc > 6 ? argv[6] : NULL)) {
        return 1;
    }
    while (fgets(l, sizeof(l), stdin) && strncmp(l, "fin", 3)) {
        RecInfo f;
        recibir_info(&f);
        printf("ip=%s error=%s libre=%d n=%d", f.ip, f.error, f.libre > 0, f.n);
        for (int i = 0; i < f.n; i++) {
            printf("|%s;%llu;%llu;%d;%s", f.item[i].nombre, (unsigned long long)f.item[i].hecho,
                   (unsigned long long)f.item[i].total, f.item[i].estado, f.item[i].nota);
        }
        printf("\n");
        fflush(stdout);
    }
    printf("llegaron=%d\n", recibir_cierra());
    return 0;
}
