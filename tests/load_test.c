/*
 * XboxNX — prueba en PC de la etapa 2a (memoria, kernel y cargador).
 * Uso: load_test prueba.iso [--bad-sha]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../source/loader.h"
#include "../source/runner.h"
#include "../source/sha1.h"

static int g_fail;
#define CHECK(c)                                                 \
    do {                                                         \
        if (!(c)) {                                              \
            printf("FALLO %s:%d: %s\n", __FILE__, __LINE__, #c); \
            g_fail++;                                            \
        }                                                        \
    } while (0)

static Game g;
static Vm vm;
static Kernel k;
static LoadReport r;

static void test_sha1(void)
{
    uint8_t d[20];
    Sha1 s;
    sha1_init(&s);
    sha1_update(&s, "abc", 3);
    sha1_final(&s, d);
    static const uint8_t want[20] = {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
                                     0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
    CHECK(memcmp(d, want, 20) == 0);
    /* 1 millón de 'a' en trozos */
    sha1_init(&s);
    char a[1000];
    memset(a, 'a', sizeof(a));
    for (int i = 0; i < 1000; i++) {
        sha1_update(&s, a, sizeof(a));
    }
    sha1_final(&s, d);
    static const uint8_t want2[20] = {0x34, 0xaa, 0x97, 0x3c, 0xd4, 0xc4, 0xda, 0xa4, 0xf6, 0x1e,
                                      0xeb, 0x2b, 0xdb, 0xad, 0x27, 0x31, 0x65, 0x34, 0x01, 0x6f};
    CHECK(memcmp(d, want2, 20) == 0);
}

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* v0.20.5: la letra de reserva, leída como la lee el conversor de XboxDev, contando de las dos maneras */
static void test_check(void)
{
    /* la comprobación de letras de update.xbe: pasa a aceptar, y nada más */
    LoadReport q = {.base = 0x10000, .span = 0x20000};
    static uint8_t z[0x3000];
    CHECK(vm_alloc_at(&vm, 0x10000, 0x20000) || vm_host(&vm, 0x10000));
    for (uint32_t cross = 0; cross < 2; cross++) {
        uint32_t f = cross ? 0x1FFE0 - 0x40 : 0x12100; /* también en el borde de un tramo */
        vm_write(&vm, 0x1F000, z, sizeof(z)), vm_write(&vm, 0x12000, z, 0x1000);
        CHECK(!loader_allow_font(&vm, &q));
        static const uint8_t in[4] = {0x83, 0x65, 0x88, 0x00};
        static const uint8_t ck[26] = {0x83, 0xBD, 0xB8, 0, 0, 0, 0, 0x0F, 0x84, 0x40, 0, 0, 0, 0x6A, 4, 0xFF, 0x15, 1, 2, 3, 4, 0xBF, 0, 0, 1, 0};
        vm_write(&vm, f, in, 4), vm_write(&vm, f + 0x40, ck, 26);
        CHECK(loader_allow_font(&vm, &q));
        uint8_t o[26];
        static const uint8_t fix[6] = {0xC6, 0x45, 0x88, 1, 0xEB, 0x3A};
        CHECK(vm_read(&vm, f + 0x40, o, 26) && !memcmp(o, ck, 13) && !memcmp(o + 13, fix, 6) && !memcmp(o + 19, ck + 19, 7));
        CHECK(!loader_allow_font(&vm, &q)); /* ya no está */
    }
}

static void test_xtf(void)
{
    CHECK(!system("rm -rf build-test/hdd_lanza/Partition2; mkdir -p build-test/hdd_lanza/Partition2; echo mia > build-test/hdd_lanza/Partition2/xbox.xtf"));
    kio_dash_fonts(&k);
    CHECK(!system("test $(cat build-test/hdd_lanza/Partition2/xbox.xtf) = mia && ! test -e build-test/hdd_lanza/Partition2/Xbox.xtf"
                  " && cmp build-test/hdd_lanza/Partition2/HGGothicM.xtf 'build-test/hdd_lanza/Partition2/fonts/XBox Book.xtf'"));
    static uint8_t b[2u << 20];
    FILE *f = fopen("build-test/hdd_lanza/Partition2/HGGothicM.xtf", "rb");
    uint32_t len = f ? (uint32_t)fread(b, 1, sizeof(b), f) : 0;
    CHECK(f && fclose(f) == 0 && len > 100000 && !memcmp(b, "XTF0", 4) && u32(b + 4) == 32);
    uint32_t s = 8 + 32, n = u32(b + s + 8), r = u32(b + s + 12), m = s + u32(b + s), g0 = m + n * 28, tot = 0;
    for (uint32_t i = 0; i < r; i++) tot += u16(b + s + 16 + i * 4 + 2);
    CHECK(tot == n && u32(b + s) == 16 + 4 * r && u32(b + s + 4) == 0);
    unsigned llenas = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v = u32(b + m + i * 28 + 24);
        CHECK(v >= g0 && g0 + v + 4 <= len);
        uint16_t ni = u16(b + v), nv = u16(b + v + 2);
        uint32_t sz = 4 + ni * 2u + nv * 8u;
        CHECK(ni % 6 == 0 && g0 + v + sz <= len && !memcmp(b + v, b + g0 + v, sz));
        for (unsigned j = 0; j < ni; j++) CHECK(u16(b + v + 4 + j * 2) < nv);
        for (unsigned j = 0; j < nv * 2u; j++) {
            float x;
            memcpy(&x, b + v + 4 + ni * 2u + j * 4, 4);
            CHECK(x > -1.f && x < 2.f);
        }
        float w;
        memcpy(&w, b + m + i * 28 + 16, 4);
        CHECK(w >= 0 && w < 1.5f);
        llenas += ni != 0;
    }
    CHECK(llenas > 320);
}

static uint32_t g_vista;
static void seccion_vista(Kernel *k, uint32_t va, uint32_t n)
{
    g_vista = n && *vm_host(k->vm, va) == 0x5C ? va : 0;
}

int main(int argc, char **argv)
{
    bool bad = argc > 2 && !strcmp(argv[2], "--bad-sha");
    test_sha1();
    CHECK(game_open(&g, argv[1]));
    CHECK(vm_init(&vm));
    CHECK(kernel_init(&k, &vm));
    /* el kernel no se puede reservar dos veces */
    CHECK(!vm_claim_phys(&vm, K_PA, 0x1000));
    /* trampolín de un ordinal: int 0x3F, ordinal, hlt; visible en el espejo */
    uint32_t t1 = kernel_resolve(&k, 1);
    uint8_t tb[5];
    CHECK(t1 && vm_read(&vm, t1, tb, 5));
    CHECK(tb[0] == 0xCD && tb[1] == 0x3F && tb[2] == 1 && tb[3] == 0 && tb[4] == 0xF4);
    CHECK(vm_rd32(&vm, K_VA) == 0x00905A4Du);
    CHECK(kernel_export(156) && !strcmp(kernel_export(156)->name, "KeTickCount") &&
          kernel_export(156)->kind == KX_DATA);

    CHECK(loader_load(&vm, &k, &g, &r));
    if (!r.ok) {
        printf("error: %s\n", r.error);
    }
    CHECK(r.sections_total == 3 && r.sections_loaded == 2 && r.sections_later == 1);
    CHECK(r.sec_state[2] == SEC_LATER);
    if (bad) {
        CHECK(r.sha_ok == 1 && r.sha_bad == 1 && r.sec_state[0] == SEC_LOADED_BAD);
    } else {
        CHECK(r.sha_ok == 2 && r.sha_bad == 0);
    }
    CHECK(r.nimports == 4);
    CHECK(r.imports[0].ordinal == 1 && r.imports[3].ordinal == 366);
    CHECK(r.n_impl + r.n_data + r.n_todo + r.n_partial == 4);
    /* la tabla quedó apuntando al kernel */
    CHECK(vm_rd32(&vm, 0x12000) == kernel_resolve(&k, 1));
    CHECK(vm_rd32(&vm, 0x1200C) == kernel_resolve(&k, 366));
    /* XeImageFileName apunta a la ruta del disco */
    uint32_t xin = kernel_data_va(&k, "XeImageFileName");
    char path[64] = {0};
    CHECK(xin && vm_read(&vm, vm_rd32(&vm, xin + 4), path, 30));
    CHECK(!strcmp(path, "\\Device\\CdRom0\\default.xbe") && (vm_rd32(&vm, xin) & 0xFFFF) == 26);

    /* las primeras instrucciones: push 0x1234 */
    CHECK(r.entry_bytes[0] == 0x68 && r.entry_bytes[1] == 0x34);

    /* etapa 2c: arrancar el hilo y registrar las llamadas al kernel */
    static Runner run;
    CHECK(runner_boot(&run, &vm, &k, &r));
    uint32_t esp0 = run.cpu.r[R_ESP];
    CHECK(vm_rd32(&vm, esp0) == K_STUB_RETURN);
    CHECK(k.cur >= 0 && vm_rd32(&vm, K_KPCR_VA + 0x28) == k.threads[k.cur].ethread);
    CHECK(*vm_host(&vm, k.threads[k.cur].ethread) == 6);
    CHECK(runner_slice(&run, 1000) == RUN_SYSTEM_STOP);
    CHECK(run.ncalls == 2);
    CHECK(run.head[0].ordinal == 187 && run.head[0].args[0] == 0x1234 && run.head[0].caller == 0x1100B);
    CHECK(run.head[1].ordinal == 49 && run.head[1].args[0] == 2);
    /* NtClose (stdcall, 4 bytes) dejó la pila como antes de su push; luego push 2 y la
     * dirección de retorno de HalReturnToFirmware, donde paró */
    CHECK(run.cpu.r[R_ESP] == esp0 - 8);
    printf("2c: %u llamadas, fin: %s\n", run.ncalls, run.end);
    /* el refcount de la sección cargada */
    CHECK(vm_rd32(&vm, 0x10000 + 0x400 + 0x18) == 1);
    CHECK(vm_rd32(&vm, 0x10000 + 0x400 + 2 * 56 + 0x18) == 0);
    /* la sección no cargada no tiene memoria */
    CHECK(vm_phys(&vm, 0x13000) == VM_NO_PHYS);
    /* lo de la imagen también se ve en el espejo de 0x80000000 */
    uint32_t pa = vm_phys(&vm, 0x11000);
    CHECK(pa != VM_NO_PHYS && vm_rd32(&vm, 0x80000000u + pa) == vm_rd32(&vm, 0x11000));
    printf("cargadas %u/%u, sha %u ok %u mal, imports %u (impl %u, datos %u, faltan %u), %u KB\n",
           r.sections_loaded, r.sections_total, r.sha_ok, r.sha_bad, r.nimports, r.n_impl, r.n_data, r.n_todo,
           r.ram_used_kb);
    vm_free(&vm);
    if (!bad) {
        /* v0.20.4: el juego pasa a un ejecutable del disco duro (como la
         * actualización de Halo 2), con D: en el disco */
        static uint8_t x[1u << 20];
        uint32_t n = g.xbe_file.size, v0 = g.xbe.version;
        CHECK(n <= sizeof(x) && xdisc_read(&g.disc, &g.xbe_file, 0, x, n));
        uint32_t cert = *(uint32_t *)(void *)(x + 0x118) - g.xbe.base, raw = g.xbe.sections[2].raw_off;
        x[cert + 0xAC] = 0x03, x[cert + 0xAD] = 0x08;
        x[raw] = 0x5C;
        CHECK(vm_init(&vm) && kernel_init(&k, &vm));
        kio_set_media(&k, &g.disc, "build-test/hdd_lanza");
        CHECK(!system("mkdir -p 'build-test/hdd_lanza/Partition1/tdata/58580001/$U'"));
        FILE *f = fopen("build-test/hdd_lanza/Partition1/tdata/58580001/$U/Default.xbe", "wb");
        CHECK(f && fwrite(x, 1, n, f) == n && fclose(f) == 0);
        /* el ejecutable del disco deja la página y reinicia */
        CHECK(loader_load(&vm, &k, &g, &r) && runner_boot(&run, &vm, &k, &r));
        KCall c = {.k = &k, .vm = &vm};
        c.a[0] = VM_PAGE;
        uint32_t slot = kernel_data_va(&k, "LaunchDataPage"), pg = (uint32_t)k.impl[165](&c);
        const char *to = "\\Device\\Harddisk0\\Partition1\\TDATA\\58580001\\$u\\default.xbe";
        vm_wr32(&vm, slot, pg);
        vm_wr32(&vm, pg + 4, 0x58580001u);
        vm_write(&vm, pg + 8, to, (uint32_t)strlen(to) + 1);
        vm_wr32(&vm, pg + 0x400, 0xFEEDF00Du);
        CHECK(runner_slice(&run, 1000) == RUN_SYSTEM_STOP && run.relaunch && !strcmp(run.launch_path, to));
        static uint8_t page[VM_PAGE];
        memcpy(page, run.launch_page, sizeof(page));
        vm_free(&vm);
        /* y sigue el otro */
        char dir[200], file[400];
        bool disc;
        CHECK(vm_init(&vm) && kernel_init(&k, &vm));
        kio_set_media(&k, &g.disc, "build-test/hdd_lanza");
        CHECK(kio_launch_path(&k, "\\Device\\CdRom0;media\\x.xbe", dir, sizeof(dir), &disc, file, sizeof(file)) && disc &&
              !strcmp(dir, "\\Device\\CdRom0") && !strcmp(file, "media\\x.xbe"));
        CHECK(!kio_launch_path(&k, "\\Device\\Harddisk0\\Partition2\\xboxdash.xbe", dir, sizeof(dir), &disc, file, sizeof(file)));
        CHECK(!kio_launch_path(&k, "", dir, sizeof(dir), &disc, file, sizeof(file)));
        CHECK(kio_launch_path(&k, to, dir, sizeof(dir), &disc, file, sizeof(file)) && !disc && !strcmp(strrchr(dir, '\\'), "\\$u"));
        test_xtf();
        CHECK(game_use_xbe(&g, NULL, file) && g.xbe.version == 0x803 && game_xbe_src(&g) != &g.disc);
        CHECK(game_use_xbe(&g, NULL, file) && g.base_xbe.version == v0); /* dos veces: la base sigue siendo la del disco */
        snprintf(k.boot_path, sizeof(k.boot_path), "%s", to);
        k.boot_page = page;
        kio_set_d(dir);
        CHECK(loader_load(&vm, &k, &g, &r) && r.sha_ok == 2);
        CHECK(vm_rd32(&vm, vm_rd32(&vm, 0x10118) + 0xAC) == 0x803);
        pg = vm_rd32(&vm, kernel_data_va(&k, "LaunchDataPage"));
        CHECK(pg && vm_rd32(&vm, pg + 0x400) == 0xFEEDF00Du && vm_rd32(&vm, pg + 4) == 0x58580001u);
        char p2[200] = {0};
        xin = kernel_data_va(&k, "XeImageFileName");
        CHECK(vm_read(&vm, vm_rd32(&vm, xin + 4), p2, (uint32_t)strlen(to) + 1) && !strcmp(p2, to));
        c.a[0] = 0x10000 + 0x400 + 2 * 56;
        k.seccion_lista = seccion_vista;
        CHECK(k.impl[327] && k.impl[327](&c) == 0); /* XeLoadSection: también del archivo */
        CHECK(g_vista == g.xbe.sections[2].va); /* v0.20.43: y avisa, con el código ya puesto */
        CHECK(*vm_host(&vm, g.xbe.sections[2].va) == 0x5C);
        vm_free(&vm);
        CHECK(!game_use_xbe(&g, "no-hay.xbe", NULL) && !g.other && g.xbe.version == v0 && game_xbe_src(&g) == &g.disc);
        CHECK(!game_use_xbe(&g, "media", NULL) && !game_use_xbe(&g, NULL, "build-test/no-hay.xbe"));
        CHECK(game_use_xbe(&g, "DEFAULT.XBE", NULL) && g.other && game_xbe_src(&g) == &g.disc && game_use_xbe(&g, NULL, NULL));
    }
    CHECK(vm_init(&vm));
    test_check();
    vm_free(&vm);
    if (!bad) { /* una letra dentro de un ejecutable del disco */
        static Game l;
        CHECK(!system("rm -rf build-test/hdd_letra && python3 tests/mkxiso.py build-test/letra.iso --letra"));
        CHECK(game_open(&l, "build-test/letra.iso") && vm_init(&vm) && kernel_init(&k, &vm));
        kio_set_media(&k, &l.disc, "build-test/hdd_letra");
        CHECK(kio_dash_fonts(&k) == 1);
        CHECK(!system("test $(stat -c %s 'build-test/hdd_letra/Partition2/fonts/Letra Rara.xtf') = 4096"));
        CHECK(kio_dash_fonts(&k) == 0); /* ya está: no se pisa */
        vm_free(&vm);
        game_close(&l);
    }
    game_close(&g);
    printf(g_fail ? "%d fallos\n" : "todo bien\n", g_fail);
    return g_fail ? 1 : 0;
}
