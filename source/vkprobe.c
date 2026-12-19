/*
 * XboxNX — v0.18.93: primera etapa de Vulkan (NVK de mesa-switch, el mismo
 * driver que usa h2nx). Al arrancar se prueba que el driver funciona en esta
 * Switch: instancia (con la superficie de la ventana, VK_NN_vi_surface),
 * el dispositivo, una cola y un envío vacío esperado con una fence. Nada se
 * dibuja todavía con Vulkan; lo que sale va al resumen y a gpu_log.txt.
 */
#include "vkprobe.h"

#include <stdio.h>
#include <string.h>

static char g_info[192] = "no probado";

const char *vk_probe_info(void) { return g_info; }

#if defined(XBOXNX_VULKAN) && defined(__SWITCH__)
#include <switch.h>
#define VK_USE_PLATFORM_VI_NN 1
#include <vulkan/vulkan.h>

bool vk_probe(void)
{
    u64 t0 = armGetSystemTick();
    bool vi = false;
    uint32_t ne = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &ne, NULL) == VK_SUCCESS && ne) {
        VkExtensionProperties ext[64];
        if (ne > 64) {
            ne = 64;
        }
        if (vkEnumerateInstanceExtensionProperties(NULL, &ne, ext) >= 0) {
            for (uint32_t i = 0; i < ne; i++) {
                vi |= !strcmp(ext[i].extensionName, VK_NN_VI_SURFACE_EXTENSION_NAME);
            }
        }
    }
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "XboxNX";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ii, NULL, &inst);
    if (r != VK_SUCCESS) {
        snprintf(g_info, sizeof(g_info), "no: vkCreateInstance %d", (int)r);
        return false;
    }
    uint32_t np = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(inst, &np, &phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !np || !phys) {
        snprintf(g_info, sizeof(g_info), "no: sin dispositivo (%d)", (int)r);
        vkDestroyInstance(inst, NULL);
        return false;
    }
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(phys, &p);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, NULL);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) {
        nq = 8;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    uint32_t fam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            fam = i;
            break;
        }
    }
    const char *step = "dispositivo";
    VkDevice dev = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;
    if (fam != UINT32_MAX) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = fam;
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        r = vkCreateDevice(phys, &di, NULL, &dev);
        if (r == VK_SUCCESS) {
            /* un envío vacío y esperarlo: que el chip de verdad responda */
            step = "envío";
            VkQueue q;
            vkGetDeviceQueue(dev, fam, 0, &q);
            VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.queueFamilyIndex = fam;
            VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateCommandPool(dev, &pi, NULL, &pool) == VK_SUCCESS &&
                vkCreateFence(dev, &fi, NULL, &fence) == VK_SUCCESS) {
                VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                ai.commandPool = pool;
                ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                ai.commandBufferCount = 1;
                VkCommandBuffer cb;
                VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                if (vkAllocateCommandBuffers(dev, &ai, &cb) == VK_SUCCESS && vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS &&
                    vkEndCommandBuffer(cb) == VK_SUCCESS) {
                    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
                    si.commandBufferCount = 1;
                    si.pCommandBuffers = &cb;
                    r = vkQueueSubmit(q, 1, &si, fence);
                    if (r == VK_SUCCESS) {
                        r = vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull);
                        ok = r == VK_SUCCESS;
                    }
                }
            }
        }
    }
    unsigned ms = (unsigned)(armTicksToNs(armGetSystemTick() - t0) / 1000000);
    if (ok) {
        snprintf(g_info, sizeof(g_info), "sí: %s, Vulkan %u.%u.%u, superficie de la ventana %s, %u ms", p.deviceName,
                 VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
                 vi ? "sí" : "no", ms);
    } else {
        snprintf(g_info, sizeof(g_info), "a medias: %s (Vulkan %u.%u), falló en %s (%d)", p.deviceName,
                 VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), step, (int)r);
    }
    if (dev) {
        if (fence) {
            vkDestroyFence(dev, fence, NULL);
        }
        if (pool) {
            vkDestroyCommandPool(dev, pool, NULL);
        }
        vkDestroyDevice(dev, NULL);
    }
    vkDestroyInstance(inst, NULL);
    return ok;
}

#else

bool vk_probe(void)
{
    snprintf(g_info, sizeof(g_info), "no (compilado sin Vulkan)");
    return false;
}

#endif

void vk_probe_skip(const char *why) { snprintf(g_info, sizeof(g_info), "%s", why); }
