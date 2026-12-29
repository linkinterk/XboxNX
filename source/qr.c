/* XboxNX — código QR, versiones 2-L a 5-L (ISO/IEC 18004). Ver qr.h. */
#include "qr.h"

#include <stdlib.h>
#include <string.h>

/* v0.20.63: de la 2 a la 5, que con corrección L llevan todo en un solo bloque:
 * palabras de datos y de corrección (antes, solo la 2: 32 letras) */
static const struct {
    int datos, corr;
} k_ver[] = {{34, 10}, {55, 15}, {80, 20}, {108, 26}};
#define DATOS_MAX 108
#define CORR_MAX 26

static uint8_t gf_mul(uint8_t a, uint8_t b) /* GF(256), 0x11D */
{
    unsigned r = 0;
    for (int i = 7; i >= 0; i--) {
        r = r << 1 ^ (r >> 7) * 0x11Du;
        r ^= (b >> i & 1u) * a;
    }
    return (uint8_t)r;
}

static void corregir(const uint8_t *d, int DATOS, uint8_t *ec, int CORR)
{
    uint8_t g[CORR_MAX] = {0}, raiz = 1;
    g[CORR - 1] = 1;
    for (int i = 0; i < CORR; i++) { /* el polinomio: (x - 1)(x - 2)(x - 4)... */
        for (int j = 0; j < CORR; j++) {
            g[j] = gf_mul(g[j], raiz);
            if (j + 1 < CORR) {
                g[j] ^= g[j + 1];
            }
        }
        raiz = gf_mul(raiz, 2);
    }
    memset(ec, 0, (size_t)CORR);
    for (int i = 0; i < DATOS; i++) {
        uint8_t f = d[i] ^ ec[0];
        memmove(ec, ec + 1, (size_t)CORR - 1);
        ec[CORR - 1] = 0;
        for (int j = 0; j < CORR; j++) {
            ec[j] ^= gf_mul(g[j], f);
        }
    }
}

/* fijo: lo que no lleva datos (y no se enmascara) */
static void pon(bool q[QR_N][QR_N], bool fijo[QR_N][QR_N], int N, int f, int c, bool v)
{
    if (f >= 0 && f < N && c >= 0 && c < N) {
        q[f][c] = v;
        fijo[f][c] = true;
    }
}

static void formato(bool q[QR_N][QR_N], bool fijo[QR_N][QR_N], int N, unsigned masc)
{
    unsigned d = 1u << 3 | masc, r = d; /* 01: corrección L */
    for (int i = 0; i < 10; i++) {
        r = r << 1 ^ (r >> 9) * 0x537u;
    }
    unsigned b = (d << 10 | r) ^ 0x5412u;
#define BIT(i) ((b >> (i) & 1u) != 0)
    for (int i = 0; i <= 5; i++) {
        pon(q, fijo, N, i, 8, BIT(i));
    }
    pon(q, fijo, N, 7, 8, BIT(6));
    pon(q, fijo, N, 8, 8, BIT(7));
    pon(q, fijo, N, 8, 7, BIT(8));
    for (int i = 9; i < 15; i++) {
        pon(q, fijo, N, 8, 14 - i, BIT(i));
    }
    for (int i = 0; i < 8; i++) {
        pon(q, fijo, N, 8, N - 1 - i, BIT(i));
    }
    for (int i = 8; i < 15; i++) {
        pon(q, fijo, N, N - 15 + i, 8, BIT(i));
    }
#undef BIT
    pon(q, fijo, N, N - 8, 8, true);
}

static bool mascara(unsigned m, int f, int c)
{
    switch (m) {
    case 0: return (f + c) % 2 == 0;
    case 1: return f % 2 == 0;
    case 2: return c % 3 == 0;
    case 3: return (f + c) % 3 == 0;
    case 4: return (f / 2 + c / 3) % 2 == 0;
    case 5: return f * c % 2 + f * c % 3 == 0;
    case 6: return (f * c % 2 + f * c % 3) % 2 == 0;
    default: return ((f + c) % 2 + f * c % 3) % 2 == 0;
    }
}

/* cuánto le cuesta a un lector: corridas, bloques de 2x2, dibujos parecidos a
 * las esquinas y lo desparejo de negros y blancos */
static int castigo(bool q[QR_N][QR_N], int N)
{
    static const uint8_t pat[2][11] = {{1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0}, {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1}};
    int p = 0, negros = 0;
    for (int e = 0; e < 2; e++) { /* filas y columnas */
        for (int i = 0; i < N; i++) {
            int corr = 1;
#define V(j) (e ? q[j][i] : q[i][j])
            for (int j = 1; j <= N; j++) {
                if (j < N && V(j) == V(j - 1)) {
                    corr++;
                    continue;
                }
                p += corr >= 5 ? corr - 2 : 0;
                corr = 1;
            }
            for (int j = 0; j + 11 <= N; j++) {
                for (int k = 0; k < 2; k++) {
                    int n = 0;
                    while (n < 11 && V(j + n) == (pat[k][n] != 0)) {
                        n++;
                    }
                    p += n == 11 ? 40 : 0;
                }
            }
#undef V
        }
    }
    for (int f = 0; f < N; f++) {
        for (int c = 0; c < N; c++) {
            negros += q[f][c];
            p += f && c && q[f][c] == q[f - 1][c] && q[f][c] == q[f][c - 1] && q[f][c] == q[f - 1][c - 1] ? 3 : 0;
        }
    }
    return p + abs(negros * 20 - N * N * 10) / (N * N) * 10;
}

int qr_hacer(const char *texto, bool q[QR_N][QR_N])
{
    const size_t n = strlen(texto);
    uint8_t w[DATOS_MAX + CORR_MAX] = {0};
    bool fijo[QR_N][QR_N] = {{false}};
    int v = 0;
    while (v < 4 && n + 2 > (size_t)k_ver[v].datos) {
        v++;
    }
    if (!n || v == 4) {
        return 0;
    }
    const int N = 25 + 4 * v, DATOS = k_ver[v].datos, CORR = k_ver[v].corr;
    /* 0100 (bytes), la cuenta en 8 bits, los bytes y 0000 */
    w[0] = (uint8_t)(0x40 | n >> 4);
    w[1] = (uint8_t)(n << 4);
    for (size_t i = 0; i < n; i++) {
        uint8_t b = (uint8_t)texto[i];
        w[1 + i] |= b >> 4;
        w[2 + i] = (uint8_t)(b << 4);
    }
    for (size_t i = n + 2; i < (size_t)DATOS; i++) {
        w[i] = (i - n) % 2 ? 0x11 : 0xEC;
    }
    corregir(w, DATOS, w + DATOS, CORR);

    memset(q, 0, sizeof(bool) * QR_N * QR_N);
    for (int i = 0; i < N; i++) {
        pon(q, fijo, N, 6, i, i % 2 == 0);
        pon(q, fijo, N, i, 6, i % 2 == 0);
    }
    const int esq[3][2] = {{3, 3}, {3, N - 4}, {N - 4, 3}};
    for (int k = 0; k < 3; k++) {
        for (int f = -4; f <= 4; f++) {
            for (int c = -4; c <= 4; c++) {
                int d = abs(f) > abs(c) ? abs(f) : abs(c);
                pon(q, fijo, N, esq[k][0] + f, esq[k][1] + c, d != 2 && d != 4);
            }
        }
    }
    for (int f = -2; f <= 2; f++) {
        for (int c = -2; c <= 2; c++) {
            pon(q, fijo, N, N - 7 + f, N - 7 + c, (abs(f) > abs(c) ? abs(f) : abs(c)) != 1);
        }
    }
    formato(q, fijo, N, 0);
    int k = 0; /* de a dos columnas, de abajo a arriba y al revés */
    for (int c = N - 1; c > 0; c -= 2) {
        c -= c == 6;
        for (int v = 0; v < N; v++) {
            int f = (N - 1 - c) / 2 % 2 == 0 ? N - 1 - v : v;
            for (int j = 0; j < 2; j++) {
                if (!fijo[f][c - j]) {
                    q[f][c - j] = k < (DATOS + CORR) * 8 && (w[k >> 3] >> (7 - (k & 7)) & 1);
                    k++;
                }
            }
        }
    }
    int mejor = 0, menos = 1 << 30;
    for (int m = 0; m <= 8; m++) {
        int cual = m < 8 ? m : mejor;
        for (int pasada = 0; pasada < 2; pasada++) { /* ponerla y, probando, quitarla */
            for (int f = 0; f < N; f++) {
                for (int c = 0; c < N; c++) {
                    q[f][c] ^= !fijo[f][c] && mascara((unsigned)cual, f, c);
                }
            }
            if (!pasada) {
                formato(q, fijo, N, (unsigned)cual);
                int p = castigo(q, N);
                if (m < 8 && p < menos) {
                    menos = p, mejor = m;
                }
                if (m == 8) {
                    break;
                }
            }
        }
    }
    return N;
}
