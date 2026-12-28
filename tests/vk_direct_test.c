/* v0.20.0 — la ruta de la pantalla directa (gpu_vk.c) en la PC, con cualquier
 * driver Vulkan (sirve lavapipe). En la PC no hay swapchain: se prueba lo demás
 * (cuadros mandados sin esperar, copiados después, entrar y salir, y que la
 * escala interna no cambie lo que recibe la RAM del Xbox).
 * Hace falta Vulkan 1.4 (encabezados y driver); RECOMP_RES=2 la corre a 2x.
 * gcc -DXBOXNX_VULKAN -Isource tests/vk_direct_test.c source/gpu_vk.c source/vkr_unit.c source/gfx.c -lvulkan -lm -lpthread */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "gpu_vk.h"
#include "vk/vkr.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FALLA línea %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define W 640
#define H 480
#define RAM (64u << 20)
#define FA 0x02000000u
#define FB 0x02200000u

static uint8_t *ram;
static uint32_t px(uint32_t pa, int x, int y) { uint32_t v; memcpy(&v, ram + pa + y * W * 4 + x * 4, 4); return v & 0xFFFFFF; }

/* un cuadro: fondo c y un cuadrado (100..200, 50..150) de otro color */
static void frame(uint32_t pa, uint32_t c, uint32_t box)
{
    CHECK(gvk_clear_color(pa, W * 4, H, 0, 0, W, H, 0xFF000000u | c, 0xF));
    CHECK(gvk_clear_color(pa, W * 4, H, 100, 50, 200, 150, 0xFF000000u | box, 0xF));
    gvk_flush_surface_async(pa, gpu_ram_turno());
    gvk_end_frame();
}

int main(void)
{
    static GpuStats st;
    ram = calloc(1, RAM);
    setenv("XBOXNX_VULKAN_DIRECTO", "1", 1);
    CHECK(gvk_init(&st));
    if (fails) return 1;
    gvk_set_ram(ram, RAM);
    int f0 = fails;
    for (int i = 0; i < 2; i++) { /* los primeros no salen: vkr todavía no sabe cuál es la pantalla (etapa 1) */
        frame(i & 1 ? FB : FA, 0x102030, 0x405060);
    }
    fails = f0;
    for (int i = 0; i < 2; i++) {
        frame(i & 1 ? FB : FA, 0x102030, 0x405060);
    }
    CHECK(px(FA, 5, 5) == 0x102030 && px(FA, 150, 100) == 0x405060);

    for (int vuelta = 0; vuelta < 3; vuelta++) {
        gvk_direct(true);
        for (uint32_t i = 1; i <= 20; i++) {
            uint32_t pa = i & 1 ? FB : FA, otro = i & 1 ? FA : FB;
            frame(pa, i, i << 8);
            if (i > 1) { /* el anterior ya tiene que estar en la RAM */
                CHECK(px(otro, 5, 5) == i - 1 && px(otro, 150, 100) == (i - 1) << 8);
            }
        }
        /* una lectura al momento en medio (el dibujo por software la pide) */
        gvk_flush_surface(FA);
        gvk_direct(false); /* al salir no falta ninguno */
        CHECK(px(FA, 5, 5) == 20 && px(FA, 150, 100) == 20 << 8);
        frame(FB, 0x777777, 0x888888); /* y sigue como en la etapa 1 */
        CHECK(px(FB, 5, 5) == 0x777777 && px(FB, 199, 149) == 0x888888 && px(FB, 200, 150) == 0x777777);
    }

    /* v0.20.57: Max Payne al terminar el video: suelta la pantalla con su último
     * cuadro (negro) todavía sin copiar, y ahí mismo pone las voces del sonido */
    gvk_direct(true);
    for (int k = 0; k < 3; k++) { /* 0: suelta y aún no escribe; 1: suelta y escribe; 2: escribe sin soltar */
        const unsigned t0 = gpu_ram_tarde();
        frame(FB, 0x111111, 0x222222);
        frame(FA, 0x0C0C0C, 0);
        const uint32_t habia = px(FA, 5, 5);
        if (k < 2) {
            gpu_ram_suelta(FA, W * H * 4);
        }
        if (k) {
            memset(ram + FA, 0x5A, W * H * 4);
        }
        frame(FB, 0x333333, 0x444444);
        CHECK(px(FA, 5, 5) == (k ? 0x5A5A5Au : habia) && px(FA, 639, 479) == (k ? 0x5A5A5Au : habia));
        CHECK(gpu_ram_tarde() == t0 + 1);
        frame(FA, 0x0A0B0C, 0x0D0E0F); /* y si vuelve a ser pantalla, se copia como siempre */
        frame(FB, 0x333333, 0x444444);
        CHECK(px(FA, 5, 5) == 0x0A0B0C && px(FA, 150, 100) == 0x0D0E0F);
    }
    gvk_direct(false);

    /* otro tamaño de pantalla con un cuadro pendiente: no se traba */
    gvk_direct(true);
    frame(FA, 0x010101, 0x020202);
    CHECK(gvk_clear_color(FB, 800 * 4, 600, 0, 0, 800, 600, 0xFF333333u, 0xF));
    gvk_flush_surface_async(FB, gpu_ram_turno());
    gvk_reset();
    gvk_direct(false);
    CHECK((*(uint32_t *)(void *)(ram + FB) & 0xFFFFFF) == 0x333333);
    gvk_exit(); /* v0.20.9: cierra todo, y dos veces no rompe */
    gvk_exit();
    printf(fails ? "%d fallas\n" : "todo bien\n", fails);
    return fails != 0;
}
