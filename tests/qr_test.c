/* XboxNX — el código QR de "Pasar juegos" (qr.c), contra el que hace la
 * biblioteca qrcode de Python para la misma dirección (con la misma máscara). */
#include <stdio.h>
#include <string.h>

#include "cafe.h"
#include "qr.h"

static const char *const k_dir = "http://192.168.1.7:8080/";
static const char *const k_qr[25] = {
    "#######.####.#..#.#######",
    "#.....#....##.....#.....#",
    "#.###.#..#.#.##...#.###.#",
    "#.###.#...##.####.#.###.#",
    "#.###.#...####....#.###.#",
    "#.....#..#.#.#....#.....#",
    "#######.#.#.#.#.#.#######",
    "........##..###..........",
    "##.##.#..#..#..#..#.....#",
    "##..##.#..#..#.###..####.",
    ".##..#####..#.##.#####..#",
    "##.....##......#.#..#####",
    ".#######.##...#.###.....#",
    "#..###.####.##.#...##..#.",
    "##..###......#.###...####",
    "#.##....###.#.#.#...#.#.#",
    "#....##....####.#####.##.",
    "........#..#.####...#..#.",
    "#######..#..###.#.#.##..#",
    "#.....#..###.##.#...#...#",
    "#.###.#.#####..#######...",
    "#.###.#.###.#.....##.#.##",
    "#.###.#..###..#.....#.###",
    "#.....#.#......#.####.###",
    "#######.#.#.#.###.#..#..#",
};

int main(int argc, char **argv)
{
    static bool q[QR_N][QR_N];
    int mal = 0;
    if (argc > 1) { /* v0.20.63: el de un texto cualquiera, para leerlo con otro programa */
        int n = qr_hacer(argv[1], q);
        for (int f = 0; f < n; f++, puts("")) {
            for (int c = 0; c < n; c++) {
                putchar(q[f][c] ? '#' : '.');
            }
        }
        return !n;
    }
    if (qr_hacer(k_dir, q) != 25) {
        puts("FALLO: no cabe");
        return 1;
    }
    for (int f = 0; f < 25; f++) {
        for (int c = 0; c < 25; c++) {
            mal += q[f][c] != (k_qr[f][c] == '#');
        }
    }
    char largo[QR_MAX + 2];
    memset(largo, 'x', sizeof(largo));
    largo[QR_MAX + 1] = 0;
    mal += qr_hacer(largo, q) != 0; /* no cabe */
    static const int cabe[] = {32, 25, 33, 29, 53, 29, 54, 33, 78, 33, 79, 37, QR_MAX, 37};
    for (unsigned i = 0; i < sizeof(cabe) / sizeof(cabe[0]); i += 2) { /* el más chico que alcance */
        largo[cabe[i]] = 0;
        mal += qr_hacer(largo, q) != cabe[i + 1];
        largo[cabe[i]] = 'x';
    }
    for (int i = 0; i < cafe_vias(); i++) { /* v0.20.63: las del cafecito caben, y las monedas dicen su red */
        const CafeVia *v = cafe_via(i);
        char t[192];
        snprintf(t, sizeof(t), "%s%s", v->antes, v->dir);
        mal += !qr_hacer(t, q) || strpbrk(t, " \n\t") || (strcmp(v->nombre, "PayPal") && !v->red[0]);
    }
    printf(mal ? "FALLO: %d puntos del QR mal\n" : "QR: todo bien\n", mal);
    return mal != 0;
}
