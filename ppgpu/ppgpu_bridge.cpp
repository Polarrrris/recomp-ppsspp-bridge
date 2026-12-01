// PPSSPP GPU bridge for the recompiled LCS: the game (native code) writes
// display lists into PSP memory, and PPSSPP's GLES GPU interprets and draws
// them. Memory is shared: GuestMemory's RAM/VRAM are views of the address
// space PPSSPP's Memory::base points at.

#include "ppsspp_config.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <sys/mman.h>
#include <unistd.h>

#include <SDL.h>

#ifndef USING_GLES2
#include <GL/glew.h>
#endif

#include "Common/GPU/GraphicsContext.h"
#include "Common/GPU/OpenGL/GLFeatures.h"
#include "Common/GPU/OpenGL/GLRenderManager.h"
#include "Common/GPU/thin3d.h"
#include "Common/GPU/thin3d_create.h"
#include "Common/System/Display.h"
#include "Common/Thread/ThreadManager.h"
#include "Common/CPUDetect.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/CoreParameter.h"
#include "Core/MemMap.h"
#include "Core/System.h"
#include "GPU/GPU.h"
#include "GPU/GPUCommon.h"
#include "GPU/GPUState.h"
#include "GPU/Common/GPUDebugInterface.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/Common/PpgpuHooks.h"
#include "GPU/GPUDefinitions.h"
#include "GPU/ge_constants.h"

#include "ppgpu.h"
#include "ppgpu_internal.h"

void *ppgpu_vulkan_context_ptr();

namespace {

constexpr std::uint64_t kArenaSize = 0x100000000ull;  // whole 32-bit PSP space
constexpr std::uint32_t kVramSize = 0x00200000u;

std::uint8_t *g_arena = nullptr;
std::uint32_t g_ram_size = 0;

std::atomic<std::uint64_t> g_ticks{1};
std::atomic<int> g_flips{0};
std::atomic<std::uint32_t> g_fb_addr{0x04000000u};
std::atomic<std::uint32_t> g_fb_stride{512u};
std::atomic<std::uint32_t> g_fb_format{3u};

SDL_Window *g_window = nullptr;
SDL_GLContext g_gl = nullptr;
Draw::DrawContext *g_draw = nullptr;
GLRenderManager *g_render_manager = nullptr;
std::thread g_render_thread;
bool g_active = false;
bool g_use_vulkan = false;
bool g_frame_dirty = false;
std::uint64_t g_lists_since_present = 0;

ppgpu::Stats g_stats;
std::mutex g_stats_mutex;

class BridgeGraphicsContext : public GraphicsContext {
public:
    void Resize() override {}
    void *GetAPIContext() override { return ppgpu_vulkan_context_ptr(); }
    Draw::DrawContext *GetDrawContext() override { return g_draw; }
};
BridgeGraphicsContext g_graphics_context;

int map_view(int fd, std::uint32_t address, std::size_t size) {
    void *target = g_arena + address;
    void *mapped = mmap(target, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (mapped != target) {
        std::fprintf(stderr, "[ppgpu] mmap view %08x failed\n", address);
        return -1;
    }
    return 0;
}

void apply_default_config() {
    if (!g_threadManager.IsInitialized())
        g_threadManager.Init(cpu_info.num_cores, cpu_info.logical_cpu_count);
    g_Config.bVendorBugChecksEnabled = true;
    g_Config.bSkipBufferEffects = false;
    g_Config.iDepthRasterMode = 0;
    g_Config.bSoftwareRendering = false;
    g_Config.bHardwareTransform = true;
    g_Config.iTexFiltering = 1;
    g_Config.bSmart2DTexFiltering = false;
    g_Config.iInternalResolution = 1;
    g_Config.bHighQualityDepth = true;
    g_Config.iAnisotropyLevel = 0;
    g_Config.iMultiSampleLevel = 0;
    g_Config.bVertexDecoderJit = true;
    g_Config.bDisplayCropTo16x9 = true;
    g_Config.bReplaceTextures = false;
    g_Config.bSaveNewTextures = false;
    g_Config.iTexScalingLevel = 1;
    g_Config.iTexScalingType = 0;
    g_Config.bTexDeposterize = false;
    g_Config.bTexHardwareScaling = false;
    g_Config.iBloomHack = 0;
    g_Config.iSkipGPUReadbackMode = 0;
    g_Config.iInflightFrames = 2;
    g_Config.bRenderMultiThreading = true;
    g_Config.bShaderCache = false;
    g_Config.bUberShaderVertex = true;
    g_Config.iGPUBackend = (int)(g_use_vulkan ? GPUBackend::VULKAN : GPUBackend::OPENGL);
    g_Config.fHeadUpDisplayScale = 1.0f;
    g_Config.iDisplayRefreshRate = 60;
    g_Config.bHideSlowWarnings = true;
    g_Config.sStereoToMonoShader = "RedBlue";
    g_Config.sTextureShaderName = "Off";
    g_Config.bVSync = false;
    if (const char *env = std::getenv("PPGPU_RES")) g_Config.iInternalResolution = std::atoi(env);
    if (const char *env = std::getenv("PPGPU_HWT")) g_Config.bHardwareTransform = std::atoi(env) != 0;
    if (const char *env = std::getenv("PPGPU_SKIPFX")) g_Config.bSkipBufferEffects = std::atoi(env) != 0;
    if (const char *env = std::getenv("PPGPU_READBACK")) g_Config.iSkipGPUReadbackMode = std::atoi(env);
    PSP_CoreParameter().gpuCore = g_use_vulkan ? GPUCORE_VULKAN : GPUCORE_GLES;
    PSP_CoreParameter().renderWidth = 480 * g_Config.iInternalResolution;
    PSP_CoreParameter().renderHeight = 272 * g_Config.iInternalResolution;
    PSP_CoreParameter().renderScaleFactor = g_Config.iInternalResolution;
    PSP_CoreParameter().graphicsContext = &g_graphics_context;
}

// The output size PPSSPP lays the frame out in (its frontends keep these in sync with the window).
void set_display_size(int width, int height) {
    g_display.Recalculate(width, height, 1.0f, 1.0f, 1.0f);
    PSP_CoreParameter().pixelWidth = width;
    PSP_CoreParameter().pixelHeight = height;
    if (gpu) gpu->NotifyDisplayResized();
}

const DisplayLayoutConfig &layout() { return g_Config.GetDisplayLayoutConfig(DeviceOrientation::Landscape); }

void render_thread_main() {
    SDL_GL_MakeCurrent(g_window, g_gl);
    g_render_manager->ThreadStart(g_draw);
    while (g_render_manager->ThreadFrame()) {
    }
    g_render_manager->ThreadEnd();
    SDL_GL_MakeCurrent(g_window, nullptr);
}

// PPGPU_DUMP=<prefix>, PPGPU_DUMP_AT=<frame>[,<frame>...]: writes the display
// framebuffer as <prefix>-<frame>.ppm, read back through PPSSPP's debug API.
std::atomic<int> g_dump_extra{-1};
std::string g_2d_frame_log;        // PPGPU_2DTRACE=auto: this frame's 2D draws
bool g_2d_frame_fullscreen = false; // ... printed when one was a full-screen texture  // debug: one more frame to dump (set by the 2D trace)
void maybe_dump(int frame, std::uint32_t width, std::uint32_t height) {
    static const char *prefix = std::getenv("PPGPU_DUMP");
    static const char *at = std::getenv("PPGPU_DUMP_AT");
    if (prefix == nullptr || at == nullptr) return;
    bool wanted = frame == g_dump_extra.load();
    for (const char *p = at; *p;) {
        char *end = nullptr;
        const long value = std::strtol(p, &end, 10);
        if (end == p) break;
        if (value == frame) wanted = true;
        p = *end == ',' ? end + 1 : end;
    }
    if (!wanted) return;
    {
        // What the CPU left in the display buffer (movies, loading screens).
        const std::uint32_t addr = g_fb_addr.load(), stride = g_fb_stride.load(), fmt = g_fb_format.load();
        const std::uint32_t bpp = fmt == 3u ? 4u : 2u;
        const std::string path = std::string(prefix) + "-ram-" + std::to_string(frame) + ".ppm";
        if (FILE *file = Memory::IsValidRange(addr, stride * 272u * bpp) ? std::fopen(path.c_str(), "wb") : nullptr) {
            std::fprintf(file, "P6\n480 272\n255\n");
            const std::uint8_t *base = Memory::GetPointerUnchecked(addr);
            for (std::uint32_t y = 0; y < 272u; ++y) {
                for (std::uint32_t x = 0; x < 480u; ++x) {
                    const std::uint8_t *p = base + (y * stride + x) * bpp;
                    std::uint8_t rgb[3];
                    if (bpp == 4u) {
                        rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = p[2];
                    } else {
                        const std::uint16_t v = (std::uint16_t)(p[0] | (p[1] << 8));
                        rgb[0] = (v & 0x1F) << 3; rgb[1] = ((v >> 5) & 0x3F) << 2; rgb[2] = ((v >> 11) & 0x1F) << 3;
                    }
                    std::fwrite(rgb, 1, 3, file);
                }
            }
            std::fclose(file);
            std::fprintf(stderr, "[ppgpu] dumped %s (display %08x/%u fmt %u)\n", path.c_str(), addr, stride, fmt);
        }
    }
    GPUDebugBuffer buffer;
    // The displayed frame at full size (the region source_width x source_height is shown).
    if (!gpu->GetCurrentFramebuffer(buffer, GPU_DBG_FRAMEBUF_RENDER, 1)) {
        std::fprintf(stderr, "[ppgpu] dump %d: readback failed\n", frame);
        return;
    }
    const std::uint32_t h = std::min<std::uint32_t>(height, buffer.GetHeight());
    const std::uint32_t w = std::min<std::uint32_t>(width, buffer.GetStride());
    const std::string path = std::string(prefix) + "-" + std::to_string(frame) + ".ppm";
    FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) return;
    std::fprintf(file, "P6\n%u %u\n255\n", w, h);
    const int format = buffer.GetFormat() & 3;
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint32_t sy = buffer.GetFlipped() ? h - 1 - y : y;
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t px = buffer.GetRawPixel((int)x, (int)sy);
            std::uint8_t rgb[3];
            if (format == GPU_DBG_FORMAT_8888) {
                rgb[0] = px & 0xFF; rgb[1] = (px >> 8) & 0xFF; rgb[2] = (px >> 16) & 0xFF;
            } else if (format == GPU_DBG_FORMAT_565) {
                rgb[0] = (px & 0x1F) << 3; rgb[1] = ((px >> 5) & 0x3F) << 2; rgb[2] = ((px >> 11) & 0x1F) << 3;
            } else if (format == GPU_DBG_FORMAT_5551) {
                rgb[0] = (px & 0x1F) << 3; rgb[1] = ((px >> 5) & 0x1F) << 3; rgb[2] = ((px >> 10) & 0x1F) << 3;
            } else {
                rgb[0] = (px & 0xF) << 4; rgb[1] = ((px >> 4) & 0xF) << 4; rgb[2] = ((px >> 8) & 0xF) << 4;
            }
            std::fwrite(rgb, 1, 3, file);
        }
    }
    std::fclose(file);
    std::fprintf(stderr, "[ppgpu] dumped %s (%ux%u, fmt %d)\n", path.c_str(), w, h, (int)buffer.GetFormat());
}

double ms_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

std::uint64_t ppgpu_now_ticks() { return g_ticks.load(std::memory_order_relaxed); }
int ppgpu_flip_count() { return g_flips.load(std::memory_order_relaxed); }
void ppgpu_display_framebuffer(std::uint32_t *addr, std::uint32_t *stride, std::uint32_t *format) {
    *addr = g_fb_addr.load();
    *stride = g_fb_stride.load();
    *format = g_fb_format.load();
}

// Core/System.cpp stand-ins that need the bridge's state.
void SetGPUBackend(GPUBackend, std::string_view) {}
GPUBackend GetGPUBackend() { return g_use_vulkan ? GPUBackend::VULKAN : GPUBackend::OPENGL; }

Draw::DrawContext *ppgpu_vulkan_init(SDL_Window *window, int *backbuffer_width, int *backbuffer_height);
void ppgpu_vulkan_shutdown(Draw::DrawContext *draw);

namespace ppgpu {

bool storage_provider(std::uint32_t ram_size, std::uint8_t **ram, std::uint8_t **vram) {
    if (g_arena != nullptr) return false;
    void *arena = mmap(nullptr, kArenaSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) {
        std::perror("[ppgpu] reserve address space");
        return false;
    }
    g_arena = static_cast<std::uint8_t *>(arena);
    const int ram_fd = memfd_create("ppgpu-ram", 0);
    const int vram_fd = memfd_create("ppgpu-vram", 0);
    const int scratch_fd = memfd_create("ppgpu-scratch", 0);
    if (ram_fd < 0 || vram_fd < 0 || scratch_fd < 0 || ftruncate(ram_fd, ram_size) != 0 ||
        ftruncate(vram_fd, kVramSize) != 0 || ftruncate(scratch_fd, 0x4000) != 0) {
        std::perror("[ppgpu] memfd");
        return false;
    }
    int failures = 0;
    for (std::uint32_t mirror : {0x08000000u, 0x48000000u, 0x88000000u, 0xC8000000u})
        failures += map_view(ram_fd, mirror, ram_size);
    for (std::uint32_t base : {0x04000000u, 0x44000000u})
        for (std::uint32_t i = 0; i < 4u; ++i)
            failures += map_view(vram_fd, base + i * kVramSize, kVramSize);
    for (std::uint32_t mirror : {0x00010000u, 0x40010000u, 0x80010000u, 0xC0010000u})
        failures += map_view(scratch_fd, mirror, 0x4000);
    close(ram_fd);
    close(vram_fd);
    close(scratch_fd);
    if (failures != 0) return false;
    g_ram_size = ram_size;
    Memory::base = g_arena;
    Memory::g_MemorySize = ram_size;
    Memory::g_PSPModel = ram_size > 0x02000000u ? PSP_MODEL_SLIM : PSP_MODEL_FAT;
    *ram = g_arena + 0x08000000u;
    *vram = g_arena + 0x04000000u;
    std::fprintf(stderr, "[ppgpu] PSP address space at %p, RAM %u MiB\n", arena, ram_size >> 20);
    return true;
}

std::uint32_t prepare_window() {
    if (const char *backend = std::getenv("PPGPU_BACKEND"))
        g_use_vulkan = std::strcmp(backend, "vulkan") == 0 || std::strcmp(backend, "vk") == 0;
    if (g_use_vulkan) return SDL_WINDOW_VULKAN;
#ifdef USING_GLES2
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#endif
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    return SDL_WINDOW_OPENGL;
}

bool init(SDL_Window *window) {
    if (g_active) return true;
    if (Memory::base == nullptr) {
        std::fprintf(stderr, "[ppgpu] guest memory was not provided by the bridge\n");
        return false;
    }
    g_window = window;
    if (g_use_vulkan) {
        apply_default_config();
        int width = 0, height = 0;
        g_draw = ppgpu_vulkan_init(window, &width, &height);
        if (g_draw == nullptr) return false;
        set_display_size(width, height);
        if (!GPU_Init(GPUCORE_VULKAN, &g_graphics_context, g_draw)) {
            std::fprintf(stderr, "[ppgpu] GPU_Init (Vulkan) failed\n");
            return false;
        }
        g_draw->BeginFrame(Draw::DebugFlags::NONE);
        gpu->NotifyDisplayResized();
        gpu->BeginHostFrame(layout());
        g_active = true;
        std::fprintf(stderr, "[ppgpu] PPSSPP Vulkan GPU up, %dx%d swapchain, internal res %dx\n", width, height,
                     g_Config.iInternalResolution);
        return true;
    }
    g_gl = SDL_GL_CreateContext(window);
    if (g_gl == nullptr) {
        std::fprintf(stderr, "[ppgpu] SDL_GL_CreateContext: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(window, g_gl);
    SDL_GL_SetSwapInterval(std::getenv("PPGPU_VSYNC") != nullptr ? 1 : 0);
#ifndef USING_GLES2
    glewExperimental = true;
    if (glewInit() != GLEW_OK) {
        std::fprintf(stderr, "[ppgpu] glewInit failed\n");
        return false;
    }
    glGetError();
#endif
    if (!CheckGLExtensions()) {
        std::fprintf(stderr, "[ppgpu] CheckGLExtensions failed\n");
        return false;
    }
    std::fprintf(stderr, "[ppgpu] GL: %s / %s\n", (const char *)glGetString(GL_RENDERER),
                 (const char *)glGetString(GL_VERSION));

    apply_default_config();

    int width = 0, height = 0;
    SDL_GL_GetDrawableSize(window, &width, &height);
    set_display_size(width, height);

    g_draw = Draw::T3DCreateGLContext(false);
    g_render_manager = reinterpret_cast<GLRenderManager *>((uintptr_t)g_draw->GetNativeObject(Draw::NativeObject::RENDER_MANAGER));
    g_render_manager->SetInflightFrames(g_Config.iInflightFrames);
    if (!g_draw->CreatePresets()) {
        std::fprintf(stderr, "[ppgpu] CreatePresets failed\n");
        return false;
    }
    g_render_manager->SetSwapFunction([] { SDL_GL_SwapWindow(g_window); });
    SDL_GL_MakeCurrent(window, nullptr);
    g_render_thread = std::thread(render_thread_main);

    if (!GPU_Init(GPUCORE_GLES, &g_graphics_context, g_draw)) {
        std::fprintf(stderr, "[ppgpu] GPU_Init failed\n");
        return false;
    }
    g_draw->BeginFrame(Draw::DebugFlags::NONE);
    gpu->NotifyDisplayResized();
    gpu->BeginHostFrame(layout());
    g_active = true;
    std::fprintf(stderr, "[ppgpu] PPSSPP GLES GPU up, %dx%d window, internal res %dx\n", width, height,
                 g_Config.iInternalResolution);
    return true;
}

bool active() { return g_active; }

namespace {

float g_display_aspect = 0.0f;
float g_hud_shrink = 1.0f;
float g_game_width = 480.0f;
float g_game_height = 272.0f;

// HUD detection for PPSSPP's batches. A 2D (through-mode) draw counts as HUD
// when it comes after this frame's 3D (sky layers come before it), targets
// the game's frame, is not a clear, a depth-tested sprite (particles,
// coronas), a framebuffer read-back, full width/height or partly off screen
// (rain and cloud sprites). It is squeezed vertically toward the screen edge
// (or middle) it sits nearest, as the recomp's own renderer does.
void through_hook(TransformedVertex *verts, int count, int prim) {
    bool squeeze = false;
    float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
    if (count > 0) {
        min_x = max_x = verts[0].x;
        min_y = max_y = verts[0].y;
        for (int i = 1; i < count; ++i) {
            min_x = std::min(min_x, verts[i].x); max_x = std::max(max_x, verts[i].x);
            min_y = std::min(min_y, verts[i].y); max_y = std::max(max_y, verts[i].y);
        }
    }
    const float width = g_game_width, height = g_game_height;
    const bool main_target = (gstate.getFrameBufRawAddress() & 0x1FFFFFu) == (g_fb_addr.load() & 0x1FFFFFu);
    if (count > 0 && g_ppgpuNonThroughPrims > 0 && main_target &&
        (prim == GE_PRIM_TRIANGLES || prim == GE_PRIM_RECTANGLES) && !gstate.isModeClear() &&
        !(gstate.isDepthTestEnabled() && !gstate.isDepthWriteEnabled()) &&
        !(gstate.isTextureMapEnabled() && gstate_c.textureIsFramebuffer) &&
        min_x >= -16.0f && max_x <= width + 16.0f && min_y >= -16.0f && max_y <= height + 16.0f &&
        max_x - min_x < 0.9f * width && max_y - min_y < 0.9f * height) {
        const float centre = 0.5f * (min_y + max_y);
        const float anchor = centre < height / 3.0f ? 0.0f : centre > height * 2.0f / 3.0f ? height : 0.5f * height;
        for (int i = 0; i < count; ++i) verts[i].y = anchor + (verts[i].y - anchor) * g_hud_shrink;
        g_ppgpuScissorAnchor = anchor;
        g_ppgpuScissorScale = g_hud_shrink;
        squeeze = true;
    }
    static const bool hud_trace = std::getenv("PPGPU_HUDTRACE") != nullptr;
    if (hud_trace && g_flips.load() % 300 == 150 && count > 0)
        std::fprintf(stderr, "[hud] prim %d n %d 3d %d main %d clear %d tex %d ztest %d zwrite %d fbtex %d box %.0f,%.0f-%.0f,%.0f -> %d\n",
                     prim, count, g_ppgpuNonThroughPrims, (int)main_target, (int)gstate.isModeClear(),
                     (int)gstate.isTextureMapEnabled(), (int)gstate.isDepthTestEnabled(),
                     (int)gstate.isDepthWriteEnabled(), (int)gstate_c.textureIsFramebuffer, min_x, min_y, max_x, max_y,
                     (int)squeeze);
    // Debug: every 2D draw of a frame with no 3D (loading screens, menus).
    // PPGPU_2DTRACE=1: every 30th frame; PPGPU_2DTRACE=<from>-<to>: every frame in that range.
    static const char *trace_env = std::getenv("PPGPU_2DTRACE");
    static int trace_from = -1, trace_to = -1;
    static const bool trace_parsed = trace_env && std::sscanf(trace_env, "%d-%d", &trace_from, &trace_to) == 2;
    const int flip_now = g_flips.load();
    const bool trace_auto = trace_env && std::strcmp(trace_env, "auto") == 0;
    const bool trace_frame = trace_env && (trace_auto || (trace_parsed ? flip_now >= trace_from && flip_now <= trace_to
                                                         : flip_now % 30 == 0 && g_ppgpuNonThroughPrims == 0));
    if (trace_frame && count > 0) {
        float min_u = verts[0].u, max_u = verts[0].u, min_v = verts[0].v, max_v = verts[0].v;
        for (int i = 1; i < count; ++i) {
            min_u = std::min(min_u, verts[i].u); max_u = std::max(max_u, verts[i].u);
            min_v = std::min(min_v, verts[i].v); max_v = std::max(max_v, verts[i].v);
        }
        char line[512];
        std::snprintf(line, sizeof line,
                     "[2d] f%u prim %d n %d fb %06x box %.2f,%.2f-%.2f,%.2f uv %.2f,%.2f-%.2f,%.2f tex %d %08x %dx%d "
                     "filt %d/%d clamp %d%d scis %d,%d-%d,%d clr %d zt %d zf %d zw %d at %d st %d bl %d\n",
                     g_flips.load(), prim, count, gstate.getFrameBufRawAddress(), min_x, min_y, max_x, max_y, min_u,
                     min_v, max_u, max_v, (int)gstate.isTextureMapEnabled(), gstate.getTextureAddress(0),
                     gstate.getTextureWidth(0), gstate.getTextureHeight(0), (int)gstate.isMinifyFilteringEnabled(),
                     (int)gstate.isMagnifyFilteringEnabled(), (int)gstate.isTexCoordClampedS(),
                     (int)gstate.isTexCoordClampedT(), gstate.getScissorX1(), gstate.getScissorY1(),
                     gstate.getScissorX2(), gstate.getScissorY2(), (int)gstate.isModeClear(),
                     (int)gstate.isDepthTestEnabled(), (int)gstate.getDepthTestFunction(),
                     (int)gstate.isDepthWriteEnabled(), (int)gstate.isAlphaTestEnabled(),
                     (int)gstate.isStencilTestEnabled(), (int)gstate.isAlphaBlendEnabled());
        if (trace_auto) {
            g_2d_frame_log += line;
            if (count <= 8) {
                for (int i = 0; i < count; ++i) {
                    char v[200];
                    std::snprintf(v, sizeof v, "    v%d %.2f,%.2f z %.1f uv %.3f,%.3f col %08x\n", i, verts[i].x, verts[i].y,
                                  verts[i].z, verts[i].u, verts[i].v, verts[i].color0_32);
                    g_2d_frame_log += v;
                }
            }
            if (gstate.isTextureMapEnabled() && max_x - min_x >= width - 1 && max_y - min_y >= height - 1)
                g_2d_frame_fullscreen = true;
        } else {
            std::fputs(line, stderr);
        }
    }
    // Raw dump of a full-screen texture (loading screens): fmt, swizzle, texels, CLUT.
    static const char *dump_dir = std::getenv("PPGPU_2DDUMP");
    if (dump_dir && count > 0 && g_ppgpuNonThroughPrims == 0 && gstate.isTextureMapEnabled() && max_x - min_x >= width - 1 && max_y - min_y >= height - 1) {
        const u32 addr = gstate.getTextureAddress(0);
        static u32 last = 0;
        if (addr != last) {
            last = addr;
            const int tw = gstate.getTextureWidth(0), th = gstate.getTextureHeight(0);
            const int fmt = gstate.getTextureFormat();
            const int bpp4 = fmt == GE_TFMT_CLUT4 ? 1 : fmt == GE_TFMT_CLUT8 ? 2 : fmt <= GE_TFMT_4444 || fmt == GE_TFMT_CLUT16 ? 4 : 8;
            const int bufw = gstate.getTextureWidth(0) > 0 ? (gstate.texbufwidth[0] & 0x7FF) : tw;
            char path[512];
            std::snprintf(path, sizeof path, "%s/tex-%08x-%dx%d-buf%d-fmt%d-sw%d-clut%d.bin", dump_dir, addr, tw, th,
                          bufw, fmt, (int)gstate.isTextureSwizzled(), (int)gstate.getClutPaletteFormat());
            if (FILE *f = std::fopen(path, "wb")) {
                const size_t bytes = (size_t)bufw * th * bpp4 / 2;
                if (const u8 *p = Memory::GetPointerUnchecked(addr)) std::fwrite(p, 1, bytes, f);
                std::fclose(f);
            }
            std::snprintf(path, sizeof path, "%s/clut-%08x.bin", dump_dir, addr);
            if (FILE *f = std::fopen(path, "wb")) {
                if (const u8 *p = Memory::GetPointerUnchecked(gstate.getClutAddress())) std::fwrite(p, 1, 1024, f);
                std::fclose(f);
            }
            std::fprintf(stderr, "[2d] dumped texture %08x fmt %d (frame dump at %d)\n", addr, fmt, g_flips.load() + 1);
            g_dump_extra = g_flips.load() + 1;
        }
    }
    if (squeeze || g_ppgpuScissorActive) {
        g_ppgpuScissorActive = squeeze;
        gstate_c.Dirty(DIRTY_VIEWPORTSCISSOR_STATE);
    }
}

}  // namespace

void set_aspect(float display_aspect, float hud_shrink) {
    g_display_aspect = display_aspect > 0.0f ? display_aspect : 0.0f;
    g_hud_shrink = hud_shrink > 0.0f && hud_shrink < 0.999f ? hud_shrink : 1.0f;
    g_ppgpuThroughHook = g_hud_shrink < 1.0f ? &through_hook : nullptr;
    std::fprintf(stderr, "[ppgpu] display aspect %.4f (0 = frame shape), HUD shrink %.3f\n", g_display_aspect,
                 g_hud_shrink);
}

void run_list(std::uint32_t list_address) {
    if (!g_active) return;
    const auto start = std::chrono::steady_clock::now();
    // Every earlier list counts as long finished: the game's own HLE layer
    // already handled sync, so PPSSPP's completed-list ids free up at once.
    g_ticks.fetch_add(1ull << 40, std::memory_order_relaxed);
    bool run = false;
    const u32 id = gpu->EnqueueList(list_address, 0u, -1, PSPPointer<PspGeListArgs>::Create(0u), false, &run);
    if ((int)id < 0) {
        static int warned = 0;
        if (warned++ < 8) std::fprintf(stderr, "[ppgpu] EnqueueList(%08x) failed: %08x\n", list_address, id);
    } else if (run) {
        gpu->ProcessDLQueue();
    }
    gpu->DrawSync(1);
    ++g_lists_since_present;
    const double elapsed = ms_since(start);
    std::lock_guard<std::mutex> guard(g_stats_mutex);
    ++g_stats.lists;
    g_stats.list_ms += elapsed;
}

bool present(std::uint32_t framebuffer, std::uint32_t stride, std::uint32_t pixel_format,
             std::uint32_t source_width, std::uint32_t source_height) {
    if (!g_active) return false;
    // No display list since the last vblank (movies, loading screens): the CPU
    // wrote the frame into the display buffer, so show that buffer as it is.
    // Presenting every vblank also gets the window its first buffer, which
    // Wayland/Xwayland need before they map it.
    const bool drew = g_lists_since_present != 0;
    g_lists_since_present = 0;
    // At 30 fps the game draws every other vblank. Re-presenting on the idle
    // one would switch to the (never drawn) sceDisplay buffer for a frame:
    // flicker, stale colours. Keep the last frame on screen instead, and only
    // treat a longer gap (movies, loading) as CPU-drawn output.
    static int idle_vblanks = 1 << 20;
    idle_vblanks = drew ? 0 : idle_vblanks + 1;
    if (!drew && idle_vblanks <= 8) return false;
    // LCS points sceDisplay at a VRAM buffer it never draws (it renders to a
    // separate target, shown below). Showing that buffer during a load gives a
    // frame of leftover VRAM (green). CPU-drawn output (movies) lives in RAM.
    if (!drew && (framebuffer & 0x0F000000u) == 0x04000000u) return false;
    static const bool idle_trace = std::getenv("PPGPU_2DTRACE") != nullptr;
    if (idle_trace && !drew && (idle_vblanks == 9 || idle_vblanks % 60 == 0))
        std::fprintf(stderr, "[2d] idle present #%d after flip %d: display %08x/%u fmt %u\n", idle_vblanks,
                     g_flips.load(), framebuffer, stride, pixel_format);
    if (!drew) {
        source_width = 480u;
        source_height = 272u;
    }
    static const bool dp_trace = std::getenv("PPGPU_DPTRACE") != nullptr;  // debug: present source changes
    if (dp_trace) {
        static std::uint32_t last_fb = 0; static bool last_drew = false;
        if (framebuffer != last_fb || drew != last_drew)
            std::fprintf(stderr, "[present] flip %d drew %d display %08x/%u fmt %u src %ux%u\n", g_flips.load(), (int)drew,
                         framebuffer, stride, pixel_format, source_width, source_height);
        last_fb = framebuffer; last_drew = drew;
    }
    const auto start = std::chrono::steady_clock::now();
    // Like the recomp's own present: when the GE's last render target is not
    // the buffer sceDisplaySetFrameBuf named, show the render target.
    static const bool use_display = std::getenv("PPGPU_USE_DISPLAY") != nullptr;
    if (!use_display && drew) {
        FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon();
        VirtualFramebuffer *render = fbm ? fbm->GetCurrentRenderVFB() : nullptr;
        if (render != nullptr && (render->fb_address & 0x1FFFFFu) != (framebuffer & 0x1FFFFFu)) {
            framebuffer = 0x04000000u | (render->fb_address & 0x1FFFFFu);
            stride = render->fb_stride;
            pixel_format = (std::uint32_t)render->fb_format;
        }
    }
    g_fb_addr = framebuffer;
    g_fb_stride = stride;
    g_fb_format = pixel_format;
    g_flips.fetch_add(1);
    gpu->SetDisplayFramebuffer(framebuffer, stride, (GEBufferFormat)pixel_format);
    if (source_width < 240u || source_width > stride || source_height < 136u || source_height > 512u) {
        source_width = 480u;
        source_height = 272u;
    }
    if (FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon())
        fbm->SetDisplaySourceSize((int)source_width, (int)source_height);
    if (drew) {
        if (g_2d_frame_fullscreen) std::fputs(g_2d_frame_log.c_str(), stderr);
        g_2d_frame_log.clear();
        g_2d_frame_fullscreen = false;
        g_game_width = (float)source_width;
        g_game_height = (float)source_height;
        g_ppgpuNonThroughPrims = 0;
        if (g_ppgpuScissorActive) {  // a new frame starts unsqueezed
            g_ppgpuScissorActive = false;
            gstate_c.Dirty(DIRTY_VIEWPORTSCISSOR_STATE);
        }
    }
    // Layout assumes a 480x272 source; keep the real frame's shape, or show
    // drawn frames at the configured aspect (movies keep theirs).
    const float frame_aspect = (float)source_width / (float)source_height;
    const float shown_aspect = drew && g_display_aspect > 0.0f ? g_display_aspect : frame_aspect;
    g_Config.GetDisplayLayoutConfig(DeviceOrientation::Landscape).fDisplayAspectRatio =
        shown_aspect / (480.0f / 272.0f);
    static const bool trace = std::getenv("PPGPU_TRACE") != nullptr;
    if (trace && g_flips.load() % 120 == 0) {
        FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon();
        VirtualFramebuffer *render = fbm ? fbm->GetCurrentRenderVFB() : nullptr;
        std::fprintf(stderr,
                     "[ppgpu] flip %d vfb %ux%u display=%08x/%u fmt %u shown_vfb=%08x render_vfb=%08x gstate_fb=%08x "
                     "draws=%d verts=%d flushes=%d enq=%d fbos=%d\n",
                     g_flips.load(), render ? render->width : 0, render ? render->height : 0, framebuffer, stride, pixel_format, fbm ? fbm->CurrentDisplayFramebufAddr() : 0,
                     render ? render->fb_address : 0, gstate.getFrameBufAddress(), gpuStats.perFrame.numDrawCalls,
                     gpuStats.perFrame.numVertsSubmitted, gpuStats.perFrame.numFlushes,
                     gpuStats.perFrame.numEnqueue, gpuStats.perFrame.numFBOsCreated);
    }
    if (trace) gpuStats.ResetFrame();
    if (!g_use_vulkan) {
        // The window manager or fullscreen can resize the window at any time.
        int width = 0, height = 0;
        SDL_GL_GetDrawableSize(g_window, &width, &height);
        if (width > 0 && height > 0 && (width != PSP_CoreParameter().pixelWidth || height != PSP_CoreParameter().pixelHeight)) {
            g_draw->HandleEvent(Draw::Event::LOST_BACKBUFFER, PSP_CoreParameter().pixelWidth, PSP_CoreParameter().pixelHeight);
            set_display_size(width, height);
            g_draw->HandleEvent(Draw::Event::GOT_BACKBUFFER, width, height);
        }
    }
    // sceDisplay (the recomp's) flipped: let PPSSPP pick up the current display address.
    gpu->SetCurFramebufferDirty(true);
    gpu->PrepareCopyDisplayToOutput(layout());
    gpu->EndHostFrame();
    // As PPSSPP's own frontend does: the output pass draws into the bound backbuffer.
    static const std::uint32_t clear_color =
        std::getenv("PPGPU_CLEAR") ? (std::uint32_t)std::strtoul(std::getenv("PPGPU_CLEAR"), nullptr, 16) : 0xFF000000u;
    g_draw->BindFramebufferAsRenderTarget(g_draw->GetPrimarySwapchain(),
                                          {Draw::RPAction::CLEAR, Draw::RPAction::CLEAR, Draw::RPAction::CLEAR,
                                           clear_color, 0.0f, 0},
                                          "BackBuffer");
    gpu->CopyDisplayToOutput(layout());
    maybe_dump(g_flips.load(), source_width, source_height);
    g_draw->EndFrame();
    g_draw->Present(Draw::PresentMode::FIFO);
    g_draw->BeginFrame(Draw::DebugFlags::NONE);
    gpu->BeginHostFrame(layout());
    const double elapsed = ms_since(start);
    std::lock_guard<std::mutex> guard(g_stats_mutex);
    ++g_stats.presents;
    g_stats.present_ms += elapsed;
    return drew;
}

void shutdown() {
    if (!g_active) return;
    g_active = false;
    gpu->EndHostFrame();
    g_draw->EndFrame();
    GPU_Shutdown();
    if (g_use_vulkan) {
        ppgpu_vulkan_shutdown(g_draw);
        g_draw = nullptr;
        return;
    }
    g_render_manager->NotifyEmuThreadExit();
    if (g_render_thread.joinable()) g_render_thread.join();
}

Stats take_stats() {
    std::lock_guard<std::mutex> guard(g_stats_mutex);
    Stats out = g_stats;
    g_stats = Stats{};
    return out;
}

}  // namespace ppgpu
