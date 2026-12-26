/* v0.20.38: el lado que manda un juego a otra Switch, para tests/recibir_test.py.
 * Uso: mandar_test iso puerto tramo [parar_en]
 * Escribe cómo terminó: estado;hecho;total;nombre;nota (y "espera" cada vez que se cortó). */
#include "../source/mandar.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 4) {
        return 2;
    }
    const unsigned long long para = argc > 4 ? strtoull(argv[4], NULL, 0) : 0;
    ManInfo f;
    bool antes = false;
    mandar_prueba(strtoull(argv[3], NULL, 0));
    mandar_abre(argv[1], "127.0.0.1", atoi(argv[2]));
    do {
        usleep(1000);
        mandar_info(&f);
        if ((f.estado == MAN_ESPERA) != antes) {
            antes = !antes;
            if (antes) {
                printf("espera: %s\n", f.nota);
                fflush(stdout);
            }
        }
    } while (mandar_yendo() && !(para && f.hecho >= para));
    mandar_para();
    mandar_info(&f);
    printf("%d;%llu;%llu;%s;%s\n", f.estado, (unsigned long long)f.hecho, (unsigned long long)f.total, f.nombre, f.nota);
    return 0;
}
