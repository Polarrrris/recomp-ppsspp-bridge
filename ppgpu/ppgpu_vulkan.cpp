// Vulkan setup for the bridge. Follows PPSSPP's VulkanGraphicsContext, but
// takes the instance extensions and the surface from SDL2, so the same code
// works on X11/Wayland (PC) and KMSDRM/VK_KHR_display (R36S).

#include "ppsspp_config.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "Common/GPU/Vulkan/VulkanLoader.h"
#include "Common/GPU/Vulkan/VulkanContext.h"
#include "Common/GPU/Vulkan/VulkanRenderManager.h"
#include "Common/GPU/thin3d.h"
#include "Common/GPU/thin3d_create.h"
#include "Core/Config.h"
#include "GPU/Vulkan/VulkanUtil.h"

#include <SDL.h>
#include <SDL_vulkan.h>

#include "ppgpu_internal.h"

namespace {

VulkanContext *g_vulkan = nullptr;

VkResult create_surface(VkInstance instance, void *window, VkSurfaceKHR *surface) {
    if (!SDL_Vulkan_CreateSurface(static_cast<SDL_Window *>(window), instance, surface)) {
        std::fprintf(stderr, "[ppgpu] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

}  // namespace

void *ppgpu_vulkan_context_ptr() { return g_vulkan; }

Draw::DrawContext *ppgpu_vulkan_init(SDL_Window *window, int *backbuffer_width, int *backbuffer_height) {
    std::string error;
    if (!VulkanLoad(&error)) {
        std::fprintf(stderr, "[ppgpu] VulkanLoad: %s\n", error.c_str());
        return nullptr;
    }
    init_glslang();
    g_vulkan = new VulkanContext();
    VulkanContext::CreateInfo info{};
    InitVulkanCreateInfoFromConfig(&info);
    unsigned int count = 0;
    SDL_Vulkan_GetInstanceExtensions(window, &count, nullptr);
    std::vector<const char *> names(count);
    SDL_Vulkan_GetInstanceExtensions(window, &count, names.data());
    for (const char *name : names) info.extraInstanceExtensions.emplace_back(name);
    if (g_vulkan->CreateInstance(info) != VK_SUCCESS) {
        std::fprintf(stderr, "[ppgpu] CreateInstance: %s\n", g_vulkan->InitError().c_str());
        return nullptr;
    }
    const int device = g_vulkan->GetBestPhysicalDevice();
    static const std::vector<const char *> no_extensions;
    if (g_vulkan->CreateDevice(device, no_extensions) != VK_SUCCESS) {
        std::fprintf(stderr, "[ppgpu] CreateDevice: %s\n", g_vulkan->InitError().c_str());
        return nullptr;
    }
    if (g_vulkan->InitSurface(WINDOWSYSTEM_SDL, (void *)&create_surface, window) != VK_SUCCESS) {
        std::fprintf(stderr, "[ppgpu] InitSurface: %s\n", g_vulkan->InitError().c_str());
        return nullptr;
    }
    const bool threaded = g_Config.bRenderMultiThreading && g_Config.iInflightFrames > 1;
    Draw::DrawContext *draw = Draw::T3DCreateVulkanContext(g_vulkan, threaded);

    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (std::getenv("PPGPU_VSYNC") == nullptr) {
        for (VkPresentModeKHR wanted : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
            bool found = false;
            for (VkPresentModeKHR available : g_vulkan->GetAvailablePresentModes())
                found |= available == wanted;
            if (found) {
                mode = wanted;
                break;
            }
        }
    }
    if (!g_vulkan->InitSwapchain(mode)) {
        std::fprintf(stderr, "[ppgpu] InitSwapchain: %s\n", g_vulkan->InitError().c_str());
        return nullptr;
    }
    if (!draw->CreatePresets()) {
        std::fprintf(stderr, "[ppgpu] CreatePresets failed\n");
        return nullptr;
    }
    draw->HandleEvent(Draw::Event::GOT_BACKBUFFER, g_vulkan->GetBackbufferWidth(), g_vulkan->GetBackbufferHeight());
    auto *render_manager =
        reinterpret_cast<VulkanRenderManager *>((uintptr_t)draw->GetNativeObject(Draw::NativeObject::RENDER_MANAGER));
    render_manager->SetInflightFrames(g_Config.iInflightFrames);
    *backbuffer_width = g_vulkan->GetBackbufferWidth();
    *backbuffer_height = g_vulkan->GetBackbufferHeight();
    std::fprintf(stderr, "[ppgpu] Vulkan: %s, present mode %d\n",
                 g_vulkan->GetPhysicalDeviceProperties().properties.deviceName, (int)mode);
    return draw;
}

void ppgpu_vulkan_shutdown(Draw::DrawContext *draw) {
    if (g_vulkan == nullptr) return;
    draw->HandleEvent(Draw::Event::LOST_BACKBUFFER, g_vulkan->GetBackbufferWidth(), g_vulkan->GetBackbufferHeight());
    delete draw;
    g_vulkan->WaitUntilQueueIdle();
    g_vulkan->DestroySwapchain();
    g_vulkan->DestroySurface();
    g_vulkan->DestroyDevice();
    g_vulkan->DestroyInstance();
    delete g_vulkan;
    g_vulkan = nullptr;
}
