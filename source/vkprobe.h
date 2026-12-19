/*
 * XboxNX — v0.18.93: prueba de Vulkan (NVK) al arrancar. Sin dibujar nada.
 */
#ifndef XBOXNX_VKPROBE_H
#define XBOXNX_VKPROBE_H

#include <stdbool.h>

/* Crea instancia, dispositivo y cola, manda un envío vacío y lo espera. */
bool vk_probe(void);
/* Lo que salió (para el resumen y gpu_log.txt). */
const char *vk_probe_info(void);
/* No se probó (por qué). */
void vk_probe_skip(const char *why);

#endif
