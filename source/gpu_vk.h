/* XboxNX — dibujo con Vulkan (vkr de h2nx), etapa 1. Ver gpu_vk.c. */
#ifndef XBOXNX_GPU_VK_H
#define XBOXNX_GPU_VK_H

#include "gpu.h"

#if defined(XBOXNX_VULKAN)
bool gvk_wanted(void);
bool gvk_init(GpuStats *st);
void gvk_set_ram(uint8_t *ram, uint32_t size);
bool gvk_draw(const GpuDraw *d);
bool gvk_clear_color(uint32_t pa, uint32_t pitch, int h, int x0, int y0, int x1, int y1, uint32_t argb, unsigned mask);
bool gvk_clear_zeta(uint32_t pa, uint32_t zpitch, int h, int x0, int y0, int x1, int y1, uint32_t value, unsigned zfmt,
                    unsigned flags);
void gvk_flush_surface(uint32_t pa);
void gvk_flush_surface_async(uint32_t pa);
void gvk_end_frame(void);
uint32_t gvk_query_collect(void);
void gvk_reset(void);
#endif

#endif
