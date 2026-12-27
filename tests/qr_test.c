/* XboxNX — el código QR de "Pasar juegos" (qr.c), contra el que hace la
 * biblioteca qrcode de Python para la misma dirección (con la misma máscara). */
#include <stdio.h>
#include <string.h>

#include "qr.h"

static const char *const k_dir = "http://192.168.1.7:8080/";
static const char *const k_qr[QR_N] = {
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

int main(void)
{
    static bool q[QR_N][QR_N];
    int mal = 0;
    if (!qr_hacer(k_dir, q)) {
        puts("FALLO: no cabe");
        return 1;
    }
    for (int f = 0; f < QR_N; f++) {
        for (int c = 0; c < QR_N; c++) {
            mal += q[f][c] != (k_qr[f][c] == '#');
        }
    }
    char largo[QR_MAX + 2];
    memset(largo, 'x', sizeof(largo));
    largo[QR_MAX + 1] = 0;
    mal += qr_hacer(largo, q); /* 33 no caben */
    largo[QR_MAX] = 0;
    mal += !qr_hacer(largo, q);
    printf(mal ? "FALLO: %d puntos del QR mal\n" : "QR: todo bien\n", mal);
    return mal != 0;
}
