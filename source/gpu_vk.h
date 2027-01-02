/* XboxNX — dibujo con Vulkan (vkr de h2nx), etapa 1. Ver gpu_vk.c. */
#ifndef XBOXNX_GPU_VK_H
#define XBOXNX_GPU_VK_H

#include "gpu.h"

#define GVK_OV_W GPU_OV_W
#define GVK_OV_H GPU_OV_H

#if defined(XBOXNX_VULKAN)
bool gvk_wanted(void);
void gvk_exit(void);
/* v0.20.18: vulkan.txt (o path) con lo que dijo la gráfica y cómo está */
void gvk_log_save(const char *path);
bool gvk_init(GpuStats *st);
void gvk_set_ram(uint8_t *ram, uint32_t size);
bool gvk_draw(const GpuDraw *d);
/* v0.21.0: los vertex programs en la GPU (como impl_vs_state/prepare de gpu.c;
 * src: las palabras del programa en hexadecimal) */
int gvk_vs_state(uint64_t key);
bool gvk_vs_prepare(uint64_t key, const char *src);
bool gvk_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask);
bool gvk_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags, const GpuDest *d);
void gvk_flush_surface(uint32_t pa);
void gvk_flush_surface_async(uint32_t pa, uint32_t turno);
void gvk_display_mode(uint32_t w, bool otro); /* v0.20.48 */
void gvk_end_frame(void);
unsigned gvk_pisado(void); /* v0.20.57: cuadros sin copiar porque el juego ya había escrito ahí */
uint32_t gvk_query_collect(void);
/* v0.22.4: las pruebas de visibilidad de verdad (en el hilo de la GPU) */
void gvk_query_reset(void);
/* v0.22.7: los informes que la gráfica ya terminó, a la RAM (sin esperar) */
void gvk_query_poll(void);
void gvk_perf_text(char *out, size_t n);
bool gvk_query_report(uint32_t pa, uint64_t stamp, uint32_t turno);
void gvk_reset(void);
/* etapa 2: la pantalla directa (ver gpu_vk.c) */
bool gvk_direct_ready(void);
bool gvk_direct_failed(void);
bool gvk_direct_live(void);
void gvk_direct(bool on);
void gvk_display(unsigned paso, bool fill, unsigned win_w, unsigned win_h);
void gvk_trabajo(uint64_t *ns, uint32_t *n);
void gvk_detalle(bool on); /* v0.20.56: las texturas, nítidas de lado (filtro anisotrópico) */
void gvk_filtro(unsigned n); /* v0.20.74: shaders/present_hd.frag */
void gvk_overlay(const uint32_t *rgba);
#endif

#endif
