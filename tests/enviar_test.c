/* v0.20.19: el envío de registros, contra un GitHub de mentira (tests/github_falso.py). */
#include "../source/actualizar.h"
#include "../source/enviar.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define D "build-test/registros/"
#define TOK "github_pat_11ABCDEFG0abcdefghijkl_ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"

static void pon(const char *n, const char *s)
{
    char p[200];
    snprintf(p, sizeof(p), D "%s", n);
    FILE *f = fopen(p, "wb");
    fputs(s, f);
    fclose(f);
}
static bool hay(const char *n)
{
    char p[200];
    snprintf(p, sizeof(p), D "%s", n);
    return access(p, F_OK) == 0;
}
static const char *texto(void)
{
    static char t[200];
    env_texto(t, sizeof(t));
    return t;
}
static void tapa_secreto(uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 7 <= n; i++) {
        if (!memcmp(p + i, "SECRETO", 7)) {
            memset(p + i, '.', 7);
        }
    }
}
static void espera(void)
{
    while (env_estado() == ENV_ENVIANDO) usleep(5000);
}
/* cuántas veces cambió la rama, y el texto que tiene ahora */
static int recibidos(char *o, size_t n)
{
    FILE *f = fopen("build-test/github/cuantos", "r");
    int k = 0;
    if (f) {
        if (fscanf(f, "%d", &k) != 1) k = 0;
        fclose(f);
    }
    o[0] = 0;
    f = fopen("build-test/github/arbol/registros.txt", "rb");
    if (f) {
        o[fread(o, 1, n - 1, f)] = 0;
        fclose(f);
    }
    return k;
}
static void modo(const char *m)
{
    FILE *f = fopen("build-test/github/modo", "w");
    fputs(m, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    static char o[4 << 20];
    char b[64];
    CHECK(env_token_ok(TOK) && !env_token_ok("ghp_abcdefghijklmnopqrstuvwxyz0123456789") && !env_token_ok(TOK " ") && !env_token_ok("github_pat_corto"));
    CHECK(env_base64("Hola", 4, b) == 8 && !strcmp(b, "SG9sYQ=="));
    CHECK(env_base64("Hol", 3, b) == 4 && !strcmp(b, "SG9s") && env_base64("", 0, b) == 0);
    {
        char t[] = "TCP a 192.168.100.200:3074, v0.20.19, 8.8.8.8 y 1.2.3 fin 10.0.0.1";
        size_t n = env_sin_ip(t, strlen(t));
        t[n] = 0;
        CHECK(!strcmp(t, "TCP a 192.168.x.x:3074, v0.20.19, 8.8.x.x y 1.2.3 fin 10.0.x.x"));
        char c[] = "7.7.7.7";
        c[env_sin_ip(c, 7)] = 0;
        CHECK(!strcmp(c, "7.7.x.x"));
    }
    {
        char t[] = "Exception Info:\n    X[00]: 0000001234ABCDEF\nStack Dump:   00 01 02 03 04 05 06 07 08 09\n    00000012 de ad be ef de ad be ef de ad\n  Backtrace: XboxNX + 0x12\n";
        t[env_sin_bytes(t, strlen(t))] = 0;
        CHECK(!strcmp(t, "Exception Info:\n    X[00]: 0000001234ABCDEF\n  Backtrace: XboxNX + 0x12\n"));
    }
    if (argc < 2) {
        printf(fails ? "%d fallas\n" : "todo bien (enviar, sin red)\n", fails);
        return fails != 0;
    }
    env_prueba(argv[1]);
    pon("cierre.txt.ant", "XboxNX 0.20.18: cierre del emulador\npc +0x123\n");
    pon("vulkan_anterior.txt", "channel 1 lost: mmu fault\n");
    pon("red.txt", "TCP a 34.56.78.90:3074\n");
    pon("eeprom.bin", "SECRETO-EEPROM");
    pon("xbox_eeprom.txt", "SECRETO-EEPROM");
    pon("ram.bin", "SECRETO-RAM");

    env_init(D, "9.9.9"); /* sin token: nada */
    CHECK(!env_hay() && !texto()[0] && !env_enviar("x") && !hay("por_enviar.txt") && !hay("enviados.txt"));
    pon("github_token.txt", "ghp_abcdefghijklmnopqrstuvwxyz0123456789");
    env_init(D, "9.9.9");
    CHECK(!env_hay() && env_estado() == ENV_ERROR && strstr(texto(), "toda tu cuenta") && !hay("por_enviar.txt"));

    pon("github_token.txt", "\xEF\xBB\xBF " TOK "\r\n");
    int n0 = recibidos(o, sizeof(o));
    env_init(D, "9.9.9");
    CHECK(env_hay());
    espera();
    CHECK(env_estado() == ENV_LISTO);
    printf("%s\n", texto());
    CHECK(recibidos(o, sizeof(o)) == n0 + 2 && !hay("por_enviar.txt")); /* el que estrena el repositorio, y el envío */
    CHECK(access("build-test/github/arbol/vieja.txt", F_OK) != 0); /* lo que no es nuestro se quita */
    n0++;
    CHECK(strstr(o, "pc +0x123") && strstr(o, "mmu fault") && strstr(o, "34.56.x.x:3074") && !strstr(o, "78.90"));
    CHECK(!strstr(o, "SECRETO") && !strstr(o, "github_pat_"));

    CHECK(env_enviar("otra vez")); /* nada cambió: no se manda */
    espera();
    CHECK(env_estado() == ENV_LISTO && recibidos(o, sizeof(o)) == n0 + 1);
    pon("diagnostico.txt", "se detuvo\n");
    CHECK(env_enviar("cambió uno"));
    espera();
    CHECK(recibidos(o, sizeof(o)) == n0 + 2 && strstr(o, "se detuvo") && strstr(o, "mmu fault") && strstr(o, "cambió uno")); /* van todos: solo queda el último */
    CHECK(strstr(o, "diagnostico.txt · 10 bytes") && strstr(o, "· nuevo ========\nse detuvo"));

    /* la captura de un cuadro: se suma, y los registros siguen */
    mkdir(D "cap", 0777);
    pon("cap/cuadro.bin", "EL-CUADRO");
    pon("cap/cuadro_ram.bin", "LA-RAM");
    pon("cap/cuadro_estado.bin", "EL-ESTADO");
    CHECK(env_captura(D "cap"));
    espera();
    CHECK(env_estado() == ENV_LISTO && recibidos(o, sizeof(o)) == ++n0 + 3 && strstr(o, "se detuvo")); /* v0.20.58: el cuadro y el estado, antes que la RAM */
    { /* v0.20.52: lo que es de la consola se borra, también entre dos pedazos (256 KB) */
        static char g[700000], v[700001];
        memset(g, 'x', sizeof(g));
        memcpy(g + 5, "SECRETO", 7), memcpy(g + 262144 - 3, "SECRETO", 7), memcpy(g + 262144 - 16 - 4, "SECRETO", 7);
        memcpy(g + 100000 - 3, "SECRETO", 7), memcpy(g + 200000, "SECRETO", 7), memcpy(g + 300000 - 7, "SECRETO", 7), memcpy(g + 400000 - 1, "SECRETO", 7);
        memcpy(g + 262144 + 16 + 262144 - 16 - 2, "SECRETO", 7), memcpy(g + sizeof(g) - 7, "SECRETO", 7);
        FILE *f = fopen(D "cap/cuadro_ram.bin", "wb");
        fwrite(g, 1, sizeof(g), f);
        fclose(f);
        env_tapa(tapa_secreto);
        CHECK(env_captura(D "cap"));
        espera();
        n0 += 2;
        CHECK(system("cd build-test/github/arbol && cat captura_ram.bin.gz captura_ram_?.bin.gz | gunzip > ../../ram_tapada && test $(ls captura_ram* | wc -l) = 7") == 0);
        f = fopen("build-test/ram_tapada", "rb");
        CHECK(f && fread(v, 1, sizeof(v), f) == sizeof(g));
        fclose(f);
        unsigned eq = 0;
        for (size_t i = 0; i < sizeof(g); i++) {
            eq += v[i] == (g[i] == 'x' ? 'x' : '.');
        }
        CHECK(eq == sizeof(g));
        env_tapa(NULL);
        pon("cap/cuadro_ram.bin", "LA-RAM");
        pon("diagnostico.txt", "se detuvo \n");
        CHECK(env_captura(D "cap"));
        espera();
        n0 += 3; /* v0.20.56: los registros, antes y aparte */
        CHECK(access("build-test/github/arbol/captura_ram_2.bin.gz", F_OK) != 0 && !hay("envio_captura.txt") && !hay("envio_captura_3.gz"));
    }
    CHECK(system("test \"$(zcat build-test/github/arbol/captura_ram.bin.gz)$(zcat build-test/github/arbol/captura_cuadro.bin.gz)$(zcat build-test/github/arbol/captura_estado.bin.gz)\" = LA-RAMEL-CUADROEL-ESTADO") == 0);
    n0++;

    { /* v0.20.56: se cierra a medio mandar la captura: los registros ya quedaron, y al volver sigue donde iba */
        static char g[700000];
        memset(g, 'y', sizeof(g));
        memcpy(g + 300000 - 7, "SECRETO", 7);
        FILE *f = fopen(D "cap/cuadro_ram.bin", "wb");
        fwrite(g, 1, sizeof(g), f);
        fclose(f);
        env_tapa(tapa_secreto);
        modo("lento_captura");
        pon("diagnostico.txt", "a medias\n");
        CHECK(env_captura(D "cap"));
        for (int i = 0; i < 1000 && !strstr(texto(), "(4 de 9)"); i++) {
            usleep(10000);
        }
        CHECK(strstr(texto(), "(4 de 9)") && recibidos(o, sizeof(o)) == (n0 += 2) + 2 && strstr(o, "a medias") && !hay("por_enviar.txt"));
        CHECK(system("test $(zcat build-test/github/arbol/captura_cuadro.bin.gz) = EL-CUADRO && ! test -e build-test/github/arbol/captura_ram.bin.gz") == 0); /* lo chico ya se ve */
        pon("diagnostico.txt", "otros, a medias\n"); /* registros nuevos: entre dos pedazos */
        env_enviar("a medio camino");
        for (int i = 0; i < 1000 && !strstr(texto(), "(6 de 9)"); i++) {
            usleep(10000);
        }
        CHECK(recibidos(o, sizeof(o)) == ++n0 + 2 && strstr(o, "otros, a medias"));
        env_exit();
        CHECK(hay("envio_captura.txt") && hay("envio_captura_10.gz") == false && hay("envio_captura_9.gz"));
        env_tapa(NULL); /* en otra sesión no se sabe qué tapar: ya estaba tapado */
        remove(D "cap/cuadro_ram.bin");
        modo("");
        env_init(D, "9.9.9");
        espera();
        CHECK(env_estado() == ENV_LISTO && recibidos(o, sizeof(o)) == ++n0 + 2 && !hay("envio_captura.txt") && !hay("envio_captura_9.gz"));
        CHECK(system("cd build-test/github/arbol && cat captura_ram.bin.gz captura_ram_?.bin.gz | gunzip > ../../ram_tapada && test $(ls captura_ram* | wc -l) = 7") == 0);
        CHECK(system("test $(wc -c < build-test/ram_tapada) = 700000 && ! grep -q SECRETO build-test/ram_tapada") == 0);
    }

    modo("caido"); /* sin red: queda guardado, y sale con lo siguiente */
    pon("vulkan.txt", "antes de cerrarse\n");
    env_enviar("sin red");
    espera();
    CHECK(env_estado() == ENV_ERROR && hay("por_enviar.txt"));
    env_exit();
    modo("");
    pon("cierre.txt.ant", "otro cierre\n");
    env_init(D, "9.9.9");
    espera();
    CHECK(env_estado() == ENV_LISTO && recibidos(o, sizeof(o)) == n0 + 3 && strstr(o, "antes de cerrarse") && strstr(o, "otro cierre") && !hay("por_enviar.txt"));
    CHECK(access("build-test/github/arbol/captura_ram.bin.gz", F_OK) == 0); /* la captura de antes sigue */

    static const struct { const char *modo, *dice; } M[] = {{"publico", "es público"}, {"401", "venció"}, {"sin_repo", "no llega"}, {"sin_permiso", "Contents"}};
    for (size_t i = 0; i < sizeof(M) / sizeof(M[0]); i++) {
        env_exit();
        modo(M[i].modo);
        char t[40];
        snprintf(t, sizeof(t), "caso %zu\n", i);
        pon("vulkan.txt", t);
        env_init(D, "9.9.9");
        espera();
        printf("%s: %s\n", M[i].modo, texto());
        CHECK(env_estado() == ENV_ERROR && strstr(texto(), M[i].dice) && hay("por_enviar.txt") && recibidos(o, sizeof(o)) == n0 + 3);
    }
    modo("");
    CHECK(env_enviar("ya con permiso"));
    espera();
    CHECK(env_estado() == ENV_LISTO && recibidos(o, sizeof(o)) == n0 + 4 && strstr(o, "caso 3") && !strstr(o, "caso 0"));

    char *g = malloc(3 << 20); /* uno grande: el principio y el final */
    memset(g, 'a', 3 << 20);
    memcpy(g, "PRIMERA", 7), memcpy(g + (3 << 20) - 8, "ULTIMA", 7);
    pon("diagnostico.txt", g);
    free(g);
    env_enviar("grande"), env_enviar("dos seguidas"), env_enviar("tres");
    espera();
    recibidos(o, sizeof(o));
    CHECK(strstr(o, "PRIMERA") && strstr(o, "ULTIMA") && strstr(o, "KB que no se mandan") && strlen(o) < 620u << 10);

    modo("lento"); /* salir en medio: corta pronto y no pierde nada */
    pon("vulkan.txt", "al salir\n");
    env_enviar("saliendo");
    usleep(300000);
    env_exit();
    CHECK(hay("por_enviar.txt"));
    act_exit();
    printf(fails ? "%d fallas\n" : "todo bien (enviar)\n", fails);
    return fails != 0;
}
