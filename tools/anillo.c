/* v0.20.50: vuelve a correr los cuadros enteros que quedaron en el push buffer de
 * una captura de la RAM, con el código de la consola tal cual (hw.c con su hilo, la
 * cola y el hilo de la gráfica): lo que replay.c, que va método por método, no ve.
 * Uso: anillo ram.bin estado.bin salida.ppm destino vueltas inicio fin [inicio fin...] */
#include "../source/apu/apu.h"
#include "../source/gpu.h"
#include "../source/hw.h"
#include "../source/kernel.h"
#include "../source/nv2a_sw.h"
#include "../source/vm.h"
#include "../source/workers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Vm vm;
static Kernel k;
#define NV 0xFD000000u
static void w32(uint32_t o, uint32_t v) { hw_mmio(&k, NV + o, 4, true, &v); }
static uint32_t r32(uint32_t o)
{
    uint32_t v = 0;
    hw_mmio(&k, NV + o, 4, false, &v);
    return v;
}

int main(int argc, char **argv)
{
    if (argc < 8 || !vm_init(&vm) || !kernel_init(&k, &vm)) {
        return 2;
    }
    workers_init();
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(vm.ram, 1, VM_RAM_SIZE, f) != VM_RAM_SIZE) return 1;
    fclose(f);
    if (!gpu_init(NULL)) {
        fprintf(stderr, "sin GPU: %s\n", gpu_info());
        return 1;
    }
    if (!getenv("UN_HILO")) {
        gpu_thread_start();
    }
    gpu_set_ram(vm.ram, VM_RAM_SIZE);
    gpu_enable(true);
    gpu_set_link_budget(~0ull);
    sw_set_vs_gpu(true);
    uint32_t dst = (uint32_t)strtoul(argv[4], NULL, 0);
    int vueltas = atoi(argv[5]);
    /* un Kelvin en el subcanal 0, y un objeto DMA con base 0 */
    w32(0x2210, 0x100);
    const uint32_t H[2] = {0xBEEF0001u, 0xBEEF0002u}, I[2] = {0x2000, 0x2100};
    for (int i = 0; i < 2; i++) {
        uint32_t hash = 0;
        for (uint32_t h = H[i]; h; h >>= 11) hash ^= h & 0x7FF;
        w32(0x700000u + 0x10000 + 8 * (hash & 511), H[i]);
        w32(0x700000u + 0x10000 + 8 * (hash & 511) + 4, 0x80000000u | I[i] >> 4);
    }
    if (getenv("PANTALLAS")) { /* las que ya se mostraron antes del primer cuadro */
        for (char *e = getenv("PANTALLAS"); e && *e;) {
            gpu_flush_surface_async((uint32_t)strtoul(e, &e, 0));
            e += *e == ',';
        }
        gpu_end_frame();
    }
    w32(0x702000, 0x97);
    w32(0x702100, 0x3D);
    w32(0x702104, 0x07FFFFFF);
    w32(0x400720, 1);
    hw_set_display(&k, 0x1E, 2560, dst);
    uint32_t *q = (uint32_t *)(void *)(vm.ram + 0x3000), n = 0; /* las primeras páginas: libres */
    q[n++] = 1u << 18, q[n++] = H[0];
    for (uint32_t m = 0x184; m <= 0x1A8; m += 4) {
        if (m != 0x18C && m != 0x190) {
            q[n++] = 1u << 18 | m, q[n++] = H[1];
        }
    }
    q[n++] = 3u << 18 | 0x120, q[n++] = 0, q[n++] = 1, q[n++] = 2; /* flip: lee la 0, escribe la 1, de 2 */
    w32(0x800044, 0x3000);
    w32(0x800040, 0x3000 + n * 4);
    hw_pfifo_hold(true), hw_pfifo_hold(false);
    size_t ss = sw_state_size();
    void *st = malloc(ss);
    f = fopen(argv[2], "rb");
    if (!f || fread(st, 1, ss, f) != ss) return 1;
    fclose(f);
    sw_state_set(st);
    for (int t = 0; t < vueltas; t++) {
        if (getenv("CERCA") && t == vueltas - 1) { /* "color,z": como si algo hubiera tapado la cámara: si el juego no borra bien, no se ve nada nuevo */
            char *e = getenv("CERCA");
            GpuDest o = {.pa = (uint32_t)strtoul(e, &e, 0), .pitch = 2560, .w = 640, .h = 480};
            uint32_t z = (uint32_t)strtoul(e + 1, NULL, 0);
            hw_pfifo_hold(true), hw_pfifo_hold(false);
            gpu_clear_color(o.pa, o.pitch, 480, 0, 0, 640, 480, 0xFFFF00FFu, 0xF);
            gpu_clear_zeta(z, 2560, 480, 0, 0, 640, 480, 0, 2, 3, &o);
        }
        for (int s = 6; s + 1 < argc; s += 2) {
            uint32_t a = (uint32_t)strtoul(argv[s], NULL, 0), b = (uint32_t)strtoul(argv[s + 1], NULL, 0);
            w32(0x800044, a);
            w32(0x800040, b);
            for (int i = 0; i < 20000 && r32(0x800044) != b; i++) {
                if (hw_stats()->pb_stall == 3 || i % 50 == 49) {
                    w32(0x40071C, 2); /* el ISR del vblank: flip */
                }
                if (r32(0x400100)) {
                    w32(0x400100, r32(0x400100)); /* las trampas */
                }
                usleep(200);
            }
            if (r32(0x800044) != b) {
                fprintf(stderr, "no terminó: %X de %X, parada %u\n", r32(0x800044), b, hw_stats()->pb_stall);
            }
        }
    }
    hw_pfifo_hold(true), hw_pfifo_hold(false);
    gpu_flush_surface(dst);
    gpu_flush_all();
    f = fopen(argv[3], "wb");
    fprintf(f, "P6\n640 480\n255\n");
    for (int i = 0; i < 640 * 480; i++) {
        const uint8_t *p = vm.ram + dst + (uint32_t)i * 4;
        fputc(p[2], f), fputc(p[1], f), fputc(p[0], f);
    }
    fclose(f);
    const GpuStats *g = gpu_stats();
    fprintf(stderr, "gráfica: %u dibujos, %u rechazados, %u bajadas, %u esperas de pipeline, %u en el hilo\n", (unsigned)g->draws,
            (unsigned)g->fallbacks, (unsigned)g->flushes, (unsigned)g->vs_wait, (unsigned)g->mt_draws);
    fprintf(stderr, "sw: %u dibujos, %u con el programa en la gráfica\n", (unsigned)sw_stats()->draws, (unsigned)sw_stats()->vs_gpu_draws);
    fprintf(stderr, "dibujos %llu\n", (unsigned long long)hw_stats()->total_draws);
    return 0;
}
