/*
 * XboxNX — v0.20.18: lo que dice la gráfica (vkr.c, gpu_vk.c y el propio
 * controlador), a un archivo de la SD.
 *
 * En la Switch stderr no llega a ningún lado: si la gráfica se caía, no quedaba
 * nada anotado. Aquí todo va a una memoria chica, y solo cuando hay un error (o
 * al salir, o al pedir un volcado) se escribe vulkan.txt: escribir en la SD en
 * medio del juego lo frena.
 */
#ifndef XBOXNX_VK_LOG_H
#define XBOXNX_VK_LOG_H

#include <stdbool.h>

#if defined(__GNUC__) || defined(__clang__)
#define VKL_FMT __attribute__((format(printf, 1, 2)))
#else
#define VKL_FMT
#endif

/* una línea (con su \n) */
void vk_say(const char *fmt, ...) VKL_FMT;
/* lo mismo, y es un error: el archivo se escribe ya */
void vk_say_error(const char *fmt, ...) VKL_FMT;
/* vulkan.txt con lo que haya, si hay algo nuevo; path NULL: el de siempre */
bool vk_log_save(const char *path);
/* cuántos errores van */
unsigned vk_log_errors(void);

#endif
