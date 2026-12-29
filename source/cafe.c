/* XboxNX — invitar un cafecito. Ver cafe.h. */
#include "cafe.h"

#include <stddef.h>

/* Quien haga su propia versión de XboxNX: aquí van las suyas, o ninguna. */
static const CafeVia k_vias[] = {
    {"PayPal", "", "paypal.me/linkinterk1", "https://"},
    {"Bitcoin", "red Bitcoin", "1JaV1n6UZYsdRowqVLY2mrVENBzve69izt", "bitcoin:"},
    {"USDT", "red Solana", "7rEtGdDffHimQ8BM6ZGbniDWTenNDZJ347sqebpXGaZs", ""},
    {"USDC", "red Solana", "7rEtGdDffHimQ8BM6ZGbniDWTenNDZJ347sqebpXGaZs", ""},
};

static const CafeVia *g_v = k_vias;
static int g_n = (int)(sizeof(k_vias) / sizeof(k_vias[0]));

const CafeVia *cafe_via(int i)
{
    for (int k = 0; k < g_n; k++) {
        if (g_v[k].dir[0] && i-- == 0) {
            return &g_v[k];
        }
    }
    return NULL;
}

int cafe_vias(void)
{
    int n = 0;
    while (cafe_via(n)) {
        n++;
    }
    return n;
}

void cafe_pon(const CafeVia *v, int n)
{
    g_v = v ? v : k_vias;
    g_n = v ? n : (int)(sizeof(k_vias) / sizeof(k_vias[0]));
}
