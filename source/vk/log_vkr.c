/* XboxNX: log_msg del núcleo Vulkan (vkr.c), a vulkan.txt (vk_log.h). */
#include "log_vkr.h"
#include "vk_log.h"
#include <stdarg.h>
#include <stdio.h>

void log_msg(int level, const char *cat, const char *fmt, ...)
{
    static const char *const lv[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR", "CRIT"};
    va_list ap;
    char b[512];
    if (level < LOG_INFO)
        return;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    (level >= LOG_ERROR ? vk_say_error : vk_say)("[%s %s] %s\n", cat, level <= LOG_CRITICAL ? lv[level] : "?", b);
}

/* Lo que vkr.c toma del toolkit de h2nx (xboxrecomp), para XboxNX. */
#include <stdint.h>
#if defined(__SWITCH__)
#include <switch.h>
void xbox_switch_thread_core(int ideal)
{
    if (ideal >= 0 && ideal <= 2)
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, ideal, 0x7);
}
void xbox_switch_host_priority(int priority)
{
    int p = 0x2C - priority;            /* THREAD_PRIORITY_*: más alto, antes */
    if (priority >= 15) p = 0x1C;
    if (p < 0x1C) p = 0x1C;
    if (p > 0x3B) p = 0x3B;
    svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)p);
}
#endif
void xbox_nx_thread_name(const char *name) { (void)name; }
void xbox_nx_game_first(int on) { (void)on; }
/* v0.20.0: la ventana, el brillo y el contador de FPS del swapchain: gpu_vk.c */
