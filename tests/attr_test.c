/* v0.18.77: attr_conv_run (los vértices de un atributo de una vez) da lo mismo que attr_conv. */
#include "../source/nv2a_sw.c"
int main(void)
{
    uint32_t rs = 7; int bad = 0;
    uint8_t buf[4096];
    for (int t = 0; t < 20000; t++) {
        for (int i = 0; i < 4096; i++) { rs = rs * 1103515245u + 12345u; buf[i] = (uint8_t)(rs >> 16); }
        unsigned type = (rs >> 3) % 8, size = 1 + (rs >> 7) % 4;
        uint32_t stride = 16 + (rs >> 11) % 16;
        uint32_t fmt = type | size << 4 | stride << 8;
        unsigned nv = 1 + (rs >> 13) % 40, so = 8;
        float a[400], b[400];
        memset(a, 0x55, sizeof a); memset(b, 0x55, sizeof b);
        attr_conv_run(fmt, buf, stride, nv, a, so);
        for (unsigned v = 0; v < nv; v++) attr_conv(fmt, buf + v * stride, b + v * so);
        for (unsigned v = 0; v < nv; v++) for (int k = 0; k < 4; k++)
            if (memcmp(&a[v * so + k], &b[v * so + k], 4)) { if (bad < 5) printf("tipo %u tam %u v %u k %d: %g %g\n", type, size, v, k, a[v*so+k], b[v*so+k]); bad++; }
    }
    /* v0.20.23: todos los valores de cada formato, uno por uno (con NEON la
     * división es otra cuenta: tiene que dar lo mismo bit por bit) */
    for (unsigned c = 0; c < 65536; c++) {
        static const unsigned T[][2] = {{0, 4}, {0, 3}, {4, 4}, {4, 1}, {1, 4}, {1, 2}, {5, 4}, {5, 3}, {6, 1}, {6, 3}};
        uint32_t w[8] = {c | (65535 - c) << 16, c << 16 | c, c * 65537u ^ 0x5A5A1234u, c << 11 | (c & 2047) | c << 27};
        for (unsigned t = 0; t < sizeof T / sizeof T[0]; t++) {
            float a[16], b[16];
            uint32_t fmt = T[t][0] | T[t][1] << 4 | 8 << 8;
            attr_conv_run(fmt, (const uint8_t *)w, 8, 1, a, 4);
            attr_conv(fmt, (const uint8_t *)w, b);
            attr_conv_run(fmt, (const uint8_t *)(w + 2), 8, 1, a + 4, 4);
            attr_conv(fmt, (const uint8_t *)(w + 2), b + 4);
            attr_conv_run(fmt, (const uint8_t *)(w + 3), 4, 1, a + 8, 4);
            attr_conv(fmt, (const uint8_t *)(w + 3), b + 8);
            /* con más vértices detrás: el camino rápido */
            uint8_t l[48];
            memcpy(l, w, 16), memcpy(l + 16, w, 16), memcpy(l + 32, w, 16);
            float x[24], y[4];
            attr_conv_run(T[t][0] | T[t][1] << 4 | 4 << 8, l, 4, 6, x, 4);
            for (int v = 0; v < 6; v++) {
                attr_conv(fmt, l + 4 * v, y);
                bad += memcmp(y, x + 4 * v, 16) != 0;
            }
            bad += memcmp(a, b, 48) != 0;
        }
    }
    printf("%s (%d distintos)\n", bad ? "MAL" : "bien", bad);
    return bad != 0;
}
