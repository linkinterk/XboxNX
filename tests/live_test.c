/* XboxNX — la identidad para Insignia: la EEPROM, las claves y la cuenta se
 * encuentran donde las tiene h2nx, y el disco de siempre no se toca. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel.h"
#include "net.h"
#define CHECK(c, m) do { if (!(c)) { printf("FALLA (línea %d): %s · %s\n", __LINE__, m, kernel_live_info()); return 1; } } while (0)
static void put(const char *p, const void *d, size_t n) { FILE *f = fopen(p, "wb"); if (!f || fwrite(d, 1, n, f) != n) { perror(p); exit(1); } fclose(f); }
int main(int argc, char **argv)
{
    (void)argc;
    static Vm vm;
    static Kernel k;
    uint8_t mac[6], mac2[6], e[256], keys[288], cfg[0x2000], b[256];
    FILE *f = fopen(argv[1], "rb");
    CHECK(f && fread(e, 1, 256, f) == 256, "sin EEPROM de prueba");
    fclose(f);
    int r = system("rm -rf build-test/sd; mkdir -p build-test/sd/XboxNX build-test/sd/h2nx/save/otra build-test/sd/h2nx/game");
    CHECK(!r, "carpetas");
#define ROOT "build-test/sd/XboxNX/hdd"
    CHECK(!kernel_live_ready(ROOT), "lista sin EEPROM");
    memset(b, 0x55, 256);
    put("build-test/sd/h2nx/eeprom_mala.bin", b, 256);
    CHECK(!kernel_live_ready(ROOT), "aceptó una EEPROM inválida");
    CHECK(vm_init(&vm) && kernel_init(&k, &vm), "kernel");
    kio_set_media(&k, NULL, ROOT);
    CHECK(!kernel_net_identity(&k, false, mac) && !kernel_net_identity(&k, false, mac2), "identidad en System Link");
    CHECK(!memcmp(mac, mac2, 6) && (mac[3] != 0x4E || mac[4] != 0x58), "la MAC propia no se recuerda");
    /* un XBE mínimo: base, certificado, título de Halo 2 */
    CHECK(vm_alloc_at(&vm, 0x10000, 0x10000), "mapa");
    k.xbe_base = 0x10000;
    vm_wr32(&vm, 0x10118, 0x10200), vm_wr32(&vm, 0x10208, 0x4D530064), vm_wr32(&vm, 0x102A0, 1);
    put("build-test/sd/h2nx/save/eeprom.bin", e, 256);
    for (int i = 0; i < 288; i++) keys[i] = (uint8_t)(i + 1);
    put("build-test/sd/h2nx/save/otra/cosa.dat", keys, 288); /* solo la dice env.txt */
    const char env[] = "RECOMP_NET=1\r\nRECOMP_XBOX_TITLE_KEYS=save\\otra\\cosa.dat\r\n";
    put("build-test/sd/h2nx/h2nx env.txt", env, sizeof(env) - 1);
    for (int i = 0; i < 0x2000; i++) cfg[i] = (uint8_t)(i / 7 + 1);
    /* como lo deja h2nx en la Switch: el disco entero, y otro vacío que no sirve */
    static uint8_t img[0x3000];
    put("build-test/sd/h2nx/game/Partition0.img", img, 0x3000);
    put("build-test/sd/h2nx/save/otra/DiskConfig.bin", img, 0x2000);
    memcpy(img + 0x1000, cfg, 0x2000);
    put("build-test/sd/h2nx/save/Partition0.img", img, 0x3000);
    put("build-test/sd/XboxNX/cuenta_live.bin", b, 0x100); /* una mala de antes */
    CHECK(!system("mkdir -p build-test/sd/h2nx/save/UDATA/4d530064/ABCDEF012345 build-test/sd/XboxNX/hdd_live/Partition1/UDATA/4D530064"), "perfil");
    put("build-test/sd/h2nx/save/UDATA/4d530064/ABCDEF012345/profile", cfg, 5000);
    put("build-test/sd/h2nx/save/UDATA/4d530064/TitleMeta.xbx", cfg, 50);
    put("build-test/sd/XboxNX/hdd_live/Partition1/UDATA/4D530064/TitleMeta.xbx", cfg, 7);
    CHECK(!system("cp -r build-test/sd/h2nx build-test/sd/h2nx_antes"), "copia");
    CHECK(kernel_live_ready(ROOT), "no halló la EEPROM de h2nx");
    kio_set_media(&k, NULL, ROOT "_live");
    CHECK(kernel_net_identity(&k, true, mac), "identidad");
    CHECK(!memcmp(mac, e + 0x40, 6), "la MAC no es la de la consola");
    CHECK(strstr(kernel_live_info(), "claves bien") && strstr(kernel_live_info(), "cuenta bien"), "claves o cuenta");
    CHECK(strstr(kernel_live_info(), "perfil copiado"), "el perfil");
    CHECK(!system("cmp build-test/sd/h2nx/save/UDATA/4d530064/ABCDEF012345/profile build-test/sd/XboxNX/hdd_live/Partition1/UDATA/4D530064/ABCDEF012345/profile"
                  " && test $(stat -c %s build-test/sd/XboxNX/hdd_live/Partition1/UDATA/4D530064/TitleMeta.xbx) = 7"
                  " && test $(ls build-test/sd/XboxNX/hdd_live/Partition1/UDATA | wc -l) = 1"
                  " && diff -r build-test/sd/h2nx build-test/sd/h2nx_antes"), "perfil distinto, algo pisado o h2nx cambiado");
    vm_read(&vm, kernel_data_va(&k, "XboxSignatureKey"), b, 16);
    CHECK(!memcmp(b, keys + 16, 16), "clave de firma");
    vm_read(&vm, kernel_data_va(&k, "XboxAlternateSignatureKeys"), b, 256);
    CHECK(!memcmp(b, keys + 32, 256), "claves alternas");
    vm_read(&vm, kernel_data_va(&k, "XboxLANKey"), b, 16);
    for (int i = 0; i < 16; i++) CHECK(!b[i], "clave de System Link");
    static uint8_t raw[0x3000];
    f = fopen(ROOT "_live/raw-partition0.bin", "rb");
    CHECK(f && fread(raw, 1, 0x3000, f) == 0x3000 && !memcmp(raw + 0x1000, cfg, 0x2000), "la cuenta no quedó en el disco");
    fclose(f);
    struct stat st;
    CHECK(stat(ROOT "/raw-partition0.bin", &st) != 0, "tocó el disco de siempre");
    /* la cuenta del juego manda: no se pisa */
    cfg[0x900] ^= 1;
    img[0x1900] ^= 1;
    put("build-test/sd/h2nx/save/Partition0.img", img, 0x3000);
    CHECK(kernel_net_identity(&k, true, mac), "otra vez");
    f = fopen(ROOT "_live/raw-partition0.bin", "rb");
    CHECK(f && fread(raw, 1, 0x3000, f) == 0x3000 && raw[0x1900] != cfg[0x900], "pisó la cuenta");
    fclose(f);
    /* las claves con un nombre cualquiera; y si no están, qué hay */
    CHECK(!system("rm build-test/sd/XboxNX/claves_4D530064.bin 'build-test/sd/h2nx/h2nx env.txt' && mv build-test/sd/h2nx/save/otra/cosa.dat build-test/sd/h2nx/x.tit"), "mover");
    CHECK(kernel_net_identity(&k, true, mac) && strstr(kernel_live_info(), "claves bien") && !kernel_live_hint()[0], "claves con otro nombre");
    CHECK(!system("rm build-test/sd/XboxNX/claves_4D530064.bin && mv build-test/sd/h2nx/x.tit build-test/sd/x.tit"), "mover");
    CHECK(kernel_net_identity(&k, true, mac) && strstr(kernel_live_info(), "claves faltan") && strstr(kernel_live_hint(), "eeprom.bin (256)") && !strstr(kernel_live_hint(), "="), "la pista");
    CHECK(!system("mv build-test/sd/x.tit build-test/sd/h2nx/x.tit"), "mover");
    CHECK(kernel_net_identity(&k, true, mac) && strstr(kernel_live_info(), "claves bien"), "claves otra vez");
    /* la actualización: la del juego de h2nx, comprobada y copiada */
    {
        static uint8_t u[70000];
        char o[360];
        for (unsigned i = 0; i < sizeof(u); i++) u[i] = (uint8_t)(i * 7 + i / 256);
        CHECK(!system("mkdir -p build-test/sd/h2nx/game"), "game");
        u[69999] ^= 1;
        put("build-test/sd/h2nx/game/default.xbe", u, sizeof(u));
        CHECK(!kernel_title_update(ROOT, 0x4D530064u, o, sizeof(o)), "aceptó otro ejecutable");
        u[69999] ^= 1;
        put("build-test/sd/h2nx/game/default.xbe", u, sizeof(u));
        put("build-test/sd/XboxNX/actualizacion_4D530064.xbe", u, 500); /* una cortada de antes */
        CHECK(!kernel_title_update(ROOT, 0x4D530001u, o, sizeof(o)), "la dio a otro juego");
        for (int i = 0; i < 2; i++) { /* la segunda, ya sin h2nx */
            CHECK(kernel_title_update(ROOT, 0x4D530064u, o, sizeof(o)) && strstr(o, "XboxNX/actualizacion_4D530064.xbe"), "la actualización");
            CHECK(!system("cmp build-test/sd/XboxNX/actualizacion_4D530064.xbe build-test/sd/h2nx/game/default.xbe || ! test -e build-test/sd/h2nx/game"), "la copia");
            CHECK(!system("rm -rf build-test/sd/h2nx/game && ! ls build-test/sd/XboxNX/*.tmp 2>/dev/null"), "sobró algo");
        }
    }
    /* sin h2nx todo sigue: quedó copiado, igual byte a byte */
    CHECK(!system("rm -rf build-test/sd/h2nx build-test/sd/XboxNX/hdd_live && cmp build-test/sd/XboxNX/eeprom_live.bin "
                  "build-test/eeprom_consola.bin && ! ls build-test/sd/XboxNX/*.tmp 2>/dev/null"), "la copia de la EEPROM");
    CHECK(kernel_live_ready(ROOT), "sin h2nx no hay EEPROM");
    kio_set_media(&k, NULL, ROOT "_live");
    CHECK(kernel_net_identity(&k, true, mac2) && !memcmp(mac2, e + 0x40, 6), "identidad sin h2nx");
    CHECK(strstr(kernel_live_info(), "claves bien") && strstr(kernel_live_info(), "cuenta bien"), "claves o cuenta sin h2nx");
    /* y fuera de Insignia la copia no se usa: las partidas de siempre valen */
    kio_set_media(&k, NULL, ROOT);
    CHECK(!kernel_net_identity(&k, false, mac2) && memcmp(mac2, e + 0x40, 6), "usó la EEPROM fuera de Insignia");
    puts("todo bien (identidad)");
    return 0;
}
