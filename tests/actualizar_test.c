/* v0.20.16: el actualizador. Sin argumentos: la lista y la firma, sin red.
 * Con "red": baja de verdad la última versión de GitHub a build-test. */
#include "../source/actualizar.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define U "https://github.com/" ACT_REPO "/releases/download/"
#define H "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
static const char J[] =
    "[{\"tag_name\":\"v0.9.2\",\"author\":{\"name\":\"X.nro\",\"size\":7},\"draft\":false,\"published_at\":\"2026-01-02T00:00:00Z\","
    "\"assets\":[{\"name\":\"X.elf\",\"size\":99999,\"browser_download_url\":\"" U "v0.9.2/X.elf\"},"
    "{\"uploader\":{\"name\":\"no\"},\"name\":\"X.nro\",\"size\":50000,\"digest\":\"sha256:" H "\",\"browser_download_url\":\"" U "v0.9.2/X.nro\"}],"
    "\"body\":\"dice \\\"tag_name\\\": \\\"v9.9.9\\\" ]}{[ y sigue\"},"
    "{\"tag_name\":\"v0.10.0\",\"draft\":false,\"prerelease\":false,\"published_at\":\"2026-01-03T00:00:00Z\",\"assets\":[{\"name\":\"X.nro\",\"size\":60000,"
    "\"digest\":null,\"browser_download_url\":\"" U "v0.10.0/X.nro\"}]},"
    "{\"tag_name\":\"v0.11.0\",\"draft\":false,\"prerelease\":true,\"assets\":[{\"name\":\"X.nro\",\"size\":60000,\"browser_download_url\":\"" U "v0.11.0/X.nro\"}]},"
    "{\"tag_name\":\"v0.12.0\",\"draft\":false,\"assets\":[{\"name\":\"X.nro\",\"size\":60000,\"browser_download_url\":\"https://otro.example/X.nro\"}]},"
    "{\"tag_name\":\"../../v1\",\"draft\":false,\"assets\":[{\"name\":\"X.nro\",\"size\":60000,\"browser_download_url\":\"" U "x/X.nro\"}]},"
    "{\"tag_name\":\"v0.13.0\",\"draft\":false,\"assets\":[]}]";

static void espera(void)
{
    while (act_estado() == ACT_BUSCANDO || act_estado() == ACT_BAJANDO) usleep(20000);
}

int main(int argc, char **argv)
{
    uint8_t h[32];
    char hx[65];
    act_sha256("abc", 3, h);
    for (int i = 0; i < 32; i++) sprintf(hx + i * 2, "%02x", h[i]);
    CHECK(!strcmp(hx, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(act_comparar("0.20.10", "0.20.9") > 0 && act_comparar("0.20.9", "0.20.9") == 0 && act_comparar("0.19", "0.19.1") < 0);
    ActVersion v[8];
    int n = act_leer_lista(J, sizeof(J) - 1, "X.nro", v, 8);
    CHECK(n == 2);
    CHECK(!strcmp(v[0].version, "0.10.0") && !v[0].sha_ok);
    CHECK(!strcmp(v[1].version, "0.9.2") && v[1].sha_ok && v[1].size == 50000 && v[1].sha[1] == 0x23 && !strcmp(v[1].date, "2026-01-02"));
    for (size_t k = 0; k < sizeof(J); k++) { /* cortada en cualquier parte no rompe */
        char *c = malloc(k + 1);
        memcpy(c, J, k);
        CHECK(act_leer_lista(c, k, "X.nro", v, 8) <= 2);
        free(c);
    }
    if (argc > 1 && !strcmp(argv[1], "red")) {
        const char *p = "build-test/act.nro";
        FILE *f = fopen(p, "wb");
        fputs("la de antes", f);
        fclose(f);
        remove("build-test/act.nro.anterior");
        act_init(p, "XboxNX_vulkan.nro", "0.20.14");
        CHECK(act_buscar());
        espera();
        printf("estado %d, %d versiones, la nueva %s, error \"%s\"\n", act_estado(), act_cuantas(), act_nueva() ? act_nueva() : "-", act_error());
        CHECK(act_estado() == ACT_LISTA && act_nueva());
        for (int i = 0; i < act_cuantas(); i++) printf("  %s %s %u\n", act_version(i)->version, act_version(i)->date, (unsigned)act_version(i)->size);
        CHECK(act_instalar(1)); /* cortada a la mitad: no cambia nada */
        while (act_estado() == ACT_BAJANDO && act_avance() < 200) usleep(1000);
        act_parar();
        CHECK(act_estado() == ACT_ERROR && access("build-test/act.nro.nuevo", F_OK) != 0 && access("build-test/act.nro.anterior", F_OK) != 0);
        CHECK(act_instalar(0));
        espera();
        printf("estado %d, instalada %s, error \"%s\"\n", act_estado(), act_instalada() ? act_instalada() : "-", act_error());
        CHECK(act_estado() == ACT_INSTALADA && access("build-test/act.nro.anterior", F_OK) == 0);
        act_exit();
    }
    printf(fails ? "%d fallas\n" : "todo bien (actualizar)\n", fails);
    return fails != 0;
}
