// PPSSPP as the system layer for a recompiled PSP game: PPSSPP's Core boots
// the game and runs its kernel, HLE modules, timing and GPU; the recompiled
// code stands in for PPSSPP's CPU core. See pphle.h.
//
// PPSSPP is GPLv2+, so a binary that links this is GPL as a whole.

#include "ppsspp_config.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <csignal>
#include <map>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <pthread.h>
#include <vector>

#include <SDL.h>

#ifndef USING_GLES2
#include <GL/glew.h>
#endif

#include "Common/CPUDetect.h"
#include "Common/File/FileUtil.h"
#include "Common/File/VFS/DirectoryReader.h"
#include "Common/File/VFS/VFS.h"
#include "Common/GPU/GraphicsContext.h"
#include "Common/GPU/OpenGL/GLFeatures.h"
#include "Common/GPU/OpenGL/GLRenderManager.h"
#include "Common/GPU/thin3d.h"
#include "Common/GPU/thin3d_create.h"
#include "Common/Log/LogManager.h"
#include "Common/System/Display.h"
#include "Common/System/System.h"
#include "Common/System/Request.h"
#include "Common/Thread/ThreadManager.h"
#include "Common/TimeUtil.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/Core.h"
#include "Core/CoreParameter.h"
#include "Core/CoreTiming.h"
#include "Core/FrameTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/sceCtrl.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/HLE/sceUtility.h"
#include "Core/HW/StereoResampler.h"
#include "Core/HW/GranularMixer.h"
#include "Core/HW/Display.h"
#include "Core/MemMap.h"
#include "Core/MIPS/MIPS.h"
#include "Core/MIPS/MIPSCodeUtils.h"
#include "Core/System.h"
#include "GPU/GPU.h"
#include "GPU/GPUCommon.h"
#include "GPU/GPUState.h"
#include "GPU/Common/FramebufferManagerCommon.h"
#include "GPU/Common/PpgpuHooks.h"
#include "Core/HLE/sceDisplay.h"

#include "psprecomp/runtime.hpp"
#include "psprecomp/runtime_hooks.hpp"

#include "pphle.h"

void *ppgpu_vulkan_context_ptr();
Draw::DrawContext *ppgpu_vulkan_init(SDL_Window *window, int *backbuffer_width, int *backbuffer_height);
void ppgpu_vulkan_shutdown(Draw::DrawContext *draw);

namespace {

using psprecomp::AllegrexContext;
using psprecomp::Runtime;

// ---------------------------------------------------------------------------
// Host side: window, graphics context, audio, input.

SDL_Window *g_window = nullptr;
SDL_GLContext g_gl = nullptr;
Draw::DrawContext *g_draw = nullptr;
GLRenderManager *g_render_manager = nullptr;
std::thread g_render_thread;
bool g_vulkan = false;
bool g_booted = false;

class HostGraphicsContext : public GraphicsContext {
public:
    void Resize() override {}
    void *GetAPIContext() override { return g_vulkan ? ppgpu_vulkan_context_ptr() : nullptr; }
    Draw::DrawContext *GetDrawContext() override { return g_draw; }
};
HostGraphicsContext g_graphics_context;

const DisplayLayoutConfig &layout() { return g_Config.GetDisplayLayoutConfig(DeviceOrientation::Landscape); }

void set_display_size(int width, int height) {
    g_display.Recalculate(width, height, 1.0f, 1.0f, 1.0f);
    PSP_CoreParameter().pixelWidth = width;
    PSP_CoreParameter().pixelHeight = height;
    if (gpu) gpu->NotifyDisplayResized();
}

void render_thread_main() {
    SDL_GL_MakeCurrent(g_window, g_gl);
    g_render_manager->ThreadStart(g_draw);
    while (g_render_manager->ThreadFrame()) {
    }
    g_render_manager->ThreadEnd();
    SDL_GL_MakeCurrent(g_window, nullptr);
}

bool create_graphics(SDL_Window *window, std::string *error) {
    g_window = window;
    int width = 0, height = 0;
    if (g_vulkan) {
        g_draw = ppgpu_vulkan_init(window, &width, &height);
        if (g_draw == nullptr) {
            *error = "Vulkan init failed";
            return false;
        }
        set_display_size(width, height);
        return true;
    }
    g_gl = SDL_GL_CreateContext(window);
    if (g_gl == nullptr) {
        *error = std::string("SDL_GL_CreateContext: ") + SDL_GetError();
        return false;
    }
    SDL_GL_MakeCurrent(window, g_gl);
    SDL_GL_SetSwapInterval(std::getenv("PPGPU_VSYNC") != nullptr ? 1 : 0);
#ifndef USING_GLES2
    glewExperimental = true;
    if (glewInit() != GLEW_OK) {
        *error = "glewInit failed";
        return false;
    }
    glGetError();
#endif
    if (!CheckGLExtensions()) {
        *error = "CheckGLExtensions failed";
        return false;
    }
    std::fprintf(stderr, "[pphle] GL: %s / %s\n", (const char *)glGetString(GL_RENDERER),
                 (const char *)glGetString(GL_VERSION));
    SDL_GL_GetDrawableSize(window, &width, &height);
    set_display_size(width, height);
    g_draw = Draw::T3DCreateGLContext(false);
    g_render_manager =
        reinterpret_cast<GLRenderManager *>((uintptr_t)g_draw->GetNativeObject(Draw::NativeObject::RENDER_MANAGER));
    g_render_manager->SetInflightFrames(g_Config.iInflightFrames);
    if (!g_draw->CreatePresets()) {
        *error = "CreatePresets failed";
        return false;
    }
    g_render_manager->SetSwapFunction([] { SDL_GL_SwapWindow(g_window); });
    SDL_GL_MakeCurrent(window, nullptr);
    g_render_thread = std::thread(render_thread_main);
    return true;
}

// Audio: PPSSPP pushes mixed PSP output, SDL pulls. Like PPSSPP's frontend:
// the granular mixer by default (it rides out uneven frame times), the
// classic resampler with PPHLE_AUDIO=classic.
StereoResampler g_resampler;
GranularMixer g_granular;
bool g_audio_granular = true;
SDL_AudioDeviceID g_audio_device = 0;
constexpr int kAudioRate = 44100;

void audio_callback(void *, Uint8 *stream, int len) {
    if (g_audio_granular) {
        float vps = 60.0f, fps = 60.0f, actual = 60.0f;
        __DisplayGetFPS(&vps, &fps, &actual);
        g_granular.Mix(reinterpret_cast<s16 *>(stream), (unsigned)len / 4u, kAudioRate, fps);
    } else {
        g_resampler.Mix(reinterpret_cast<s16 *>(stream), (unsigned)len / 4u, false, kAudioRate);
    }
}

void start_audio() {
    SDL_AudioSpec want{}, have{};
    want.freq = kAudioRate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    // Small pulls, as PPSSPP's SDL frontend does: the emulator produces audio in
    // bursts (a frame's worth, then the frame-pacing sleep), and 1024-frame pulls
    // drained the queue in chunks big enough to run it dry. PPHLE_AUDIO_FRAMES overrides.
    want.samples = 256;
    if (const char *env = std::getenv("PPHLE_AUDIO_FRAMES")) want.samples = (Uint16)std::clamp(std::atoi(env), 64, 4096);
    want.callback = audio_callback;
    g_audio_device = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audio_device == 0) {
        std::fprintf(stderr, "[pphle] no audio: %s\n", SDL_GetError());
        return;
    }
    SDL_PauseAudioDevice(g_audio_device, 0);
}

// Input: keyboard and the first game controller, straight to sceCtrl.
SDL_GameController *g_pad = nullptr;
u32 g_key_buttons = 0, g_pad_buttons = 0;

u32 key_to_button(SDL_Keycode key) {
    switch (key) {
    case SDLK_UP: return CTRL_UP;
    case SDLK_DOWN: return CTRL_DOWN;
    case SDLK_LEFT: return CTRL_LEFT;
    case SDLK_RIGHT: return CTRL_RIGHT;
    case SDLK_x: case SDLK_k: return CTRL_CROSS;
    case SDLK_z: case SDLK_l: return CTRL_CIRCLE;
    case SDLK_a: case SDLK_j: return CTRL_SQUARE;
    case SDLK_s: case SDLK_i: return CTRL_TRIANGLE;
    case SDLK_q: return CTRL_LTRIGGER;
    case SDLK_e: return CTRL_RTRIGGER;
    case SDLK_RETURN: return CTRL_START;
    case SDLK_SPACE: case SDLK_BACKSPACE: return CTRL_SELECT;
    default: return 0;
    }
}

u32 pad_to_button(int button) {
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A: return CTRL_CROSS;
    case SDL_CONTROLLER_BUTTON_B: return CTRL_CIRCLE;
    case SDL_CONTROLLER_BUTTON_X: return CTRL_SQUARE;
    case SDL_CONTROLLER_BUTTON_Y: return CTRL_TRIANGLE;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return CTRL_LTRIGGER;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return CTRL_RTRIGGER;
    case SDL_CONTROLLER_BUTTON_START: return CTRL_START;
    case SDL_CONTROLLER_BUTTON_BACK: return CTRL_SELECT;
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return CTRL_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return CTRL_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return CTRL_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return CTRL_RIGHT;
    default: return 0;
    }
}

pphle::InputProvider g_input_provider = nullptr;
pphle::FrameCallback g_frame_callback = nullptr;
std::uint32_t g_last_shown_fb = 0;
int g_last_switch_vcount = -1;
std::uint64_t g_rhythm[6] = {};  // [n] = frame switches n vblanks apart (5 = 5 or more)

// Returns false when the window was closed.
bool pump_events() {
    SDL_Event event;
    bool keep = true;
    float stick_x = 0.0f, stick_y = 0.0f;
    bool stick_moved = false;
    u32 provided = 0;
    if (g_input_provider != nullptr) {
        std::uint8_t raw_x = 128, raw_y = 128;
        keep = g_input_provider(&provided, &raw_x, &raw_y);
        // Inverse of __CtrlSetAnalogXY's scaling (ceil(x * 127.5 + 127.5), Y negated), so the
        // raw byte arrives unchanged. The quarter-step offset keeps float error from rounding
        // up past it: centre 128 used to arrive as 129, a constant drift right and down.
        stick_x = (raw_x - 127.75f) / 127.5f;
        stick_y = (127.75f - raw_y) / 127.5f;
        stick_moved = true;
    }
    while (g_input_provider == nullptr && SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_QUIT: keep = false; break;
        case SDL_KEYDOWN:
        case SDL_KEYUP:
            if (event.key.repeat) break;
            if (const u32 b = key_to_button(event.key.keysym.sym)) {
                if (event.type == SDL_KEYDOWN) g_key_buttons |= b; else g_key_buttons &= ~b;
            }
            if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE) keep = false;
            break;
        case SDL_CONTROLLERDEVICEADDED:
            if (g_pad == nullptr) g_pad = SDL_GameControllerOpen(event.cdevice.which);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            if (const u32 b = pad_to_button(event.cbutton.button)) {
                if (event.type == SDL_CONTROLLERBUTTONDOWN) g_pad_buttons |= b; else g_pad_buttons &= ~b;
            }
            break;
        default: break;
        }
    }
    if (g_input_provider == nullptr && g_pad != nullptr) {
        stick_x = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) / 32767.0f;
        stick_y = -SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) / 32767.0f;
        stick_moved = true;
    }
    // PPHLE_PRESS=<emu seconds>:<button>[,...] (start, select, cross, circle, square,
    // triangle, up, down, left, right, l, r): scripted 0.2 s presses for unattended tests.
    u32 scripted = 0;
    static const char *press_env = std::getenv("PPHLE_PRESS");
    if (press_env != nullptr) {
        const double now = CoreTiming::GetGlobalTimeUs() / 1e6;
        static const struct { const char *name; u32 bit; } names[] = {
            {"start", CTRL_START}, {"select", CTRL_SELECT}, {"cross", CTRL_CROSS}, {"circle", CTRL_CIRCLE},
            {"square", CTRL_SQUARE}, {"triangle", CTRL_TRIANGLE}, {"up", CTRL_UP}, {"down", CTRL_DOWN},
            {"left", CTRL_LEFT}, {"right", CTRL_RIGHT}, {"l", CTRL_LTRIGGER}, {"r", CTRL_RTRIGGER}};
        for (const char *p = press_env; *p;) {
            char *end = nullptr;
            const double at = std::strtod(p, &end);
            if (end == p || *end != ':') break;
            p = end + 1;
            const char *comma = std::strchr(p, ',');
            const std::string name(p, comma ? comma - p : std::strlen(p));
            for (const auto &n : names)
                if (name == n.name && now >= at && now < at + 0.2) scripted |= n.bit;
            p = comma ? comma + 1 : p + name.size();
        }
    }
    const u32 held = g_key_buttons | g_pad_buttons | scripted | provided;
    static const bool button_trace = std::getenv("PPHLE_BUTTON_TRACE") != nullptr;
    static u32 last_held = 0;
    if (button_trace && held != last_held) {
        std::fprintf(stderr, "[buttons] %05x at emu %.3f\n", held, CoreTiming::GetGlobalTimeUs() / 1e6);
        last_held = held;
    }
    __CtrlUpdateButtons(held, ~held & 0xFFFFu);
    if (stick_moved) __CtrlSetAnalogXY(CTRL_STICK_LEFT, std::clamp(stick_x, -1.0f, 1.0f), std::clamp(stick_y, -1.0f, 1.0f));
    return keep;
}

// PPHLE_PROFILE (on by default, cheap): where the emulator thread's time goes,
// printed with the 5 s status line.
struct TimeBucket {
    std::string name;
    double seconds = 0.0, last = 0.0, frame_last = 0.0;
    std::uint64_t calls = 0;
};
std::vector<TimeBucket *> g_buckets;
TimeBucket *bucket(std::string name) {
    for (TimeBucket *b : g_buckets)
        if (b->name == name) return b;
    g_buckets.push_back(new TimeBucket{std::move(name)});
    return g_buckets.back();
}
// Exclusive time: a scope's own time, without the scopes nested inside it.
struct TimeScope {
    TimeBucket *b;
    double start, children = 0.0;
    TimeScope *parent;
    static inline thread_local TimeScope *current = nullptr;
    explicit TimeScope(TimeBucket *bucket_) : b(bucket_), start(time_now_d()), parent(current) { current = this; }
    ~TimeScope() {
        const double elapsed = time_now_d() - start;
        b->seconds += elapsed - children;
        ++b->calls;
        if (parent) parent->children += elapsed;
        current = parent;
    }
};
TimeBucket *g_t_ge_sync = bucket("GE lists run synchronously");
TimeBucket *g_t_events = bucket("CoreTiming events");
TimeBucket *g_t_present = bucket("frame output");
TimeBucket *g_t_interp = bucket("interpreter");
TimeBucket *g_t_pacing = bucket("pacing sleep");

std::uint64_t g_draws = 0;

// ---- Display aspect and the game's per-draw hook for 2D draws ----
float g_display_aspect = 0.0f;  // 0 = the frame's own shape
std::uint32_t g_main_target = 0;  // the frame's render target (last frame's display buffer)
float g_frame_width = 480.0f, g_frame_height = 272.0f;

pphle::ThroughDrawHook g_through_draw_hook = nullptr;
std::atomic<std::uint64_t> g_remaps{0}, g_through_draws{0};  // stats
int g_hud_trace_frame = 0;  // frames output (GE side)

void through_hook(TransformedVertex *verts, int count, int prim) {
    bool remapped = false;
    if (count > 0 && g_through_draw_hook != nullptr) {
        pphle::ThroughDraw draw;
        draw.prim = prim;
        draw.vertex_count = count;
        draw.min_x = draw.max_x = verts[0].x;
        draw.min_y = draw.max_y = verts[0].y;
        for (int i = 1; i < count; ++i) {
            draw.min_x = std::min(draw.min_x, verts[i].x); draw.max_x = std::max(draw.max_x, verts[i].x);
            draw.min_y = std::min(draw.min_y, verts[i].y); draw.max_y = std::max(draw.max_y, verts[i].y);
        }
        // The size of the buffer this draw goes to, as PPSSPP sees it now (the
        // frame's buffer can be bigger than the 480x272 shown, e.g. LCS in 4:3).
        draw.frame_width = g_frame_width;
        draw.frame_height = g_frame_height;
        if (FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon())
            if (VirtualFramebuffer *vfb = fbm->GetCurrentRenderVFB()) {
                draw.frame_width = (float)vfb->width;
                draw.frame_height = (float)vfb->height;
            }
        // The frame is where its 3D went: games often draw it (and the HUD) off
        // screen and copy it to the display buffer at the end (LCS does).
        draw.to_frame = g_ppgpuNonThroughPrims > 0 && (gstate.getFrameBufRawAddress() & 0x1FFFFFu) == (g_ppgpuLast3DTarget & 0x1FFFFFu);
        draw.clear = gstate.isModeClear();
        draw.depth_test = gstate.isDepthTestEnabled();
        draw.depth_write = gstate.isDepthWriteEnabled();
        draw.texture_is_framebuffer = gstate.isTextureMapEnabled() && gstate_c.textureIsFramebuffer;
        draw.textured = gstate.isTextureMapEnabled();
        draw.draws_3d_this_frame = g_ppgpuNonThroughPrims;
        const pphle::DrawRemap remap = g_through_draw_hook(draw);
        // PPHLE_HUD_TRACE=1: the 2D draws of one frame in 600 (why a HUD hook does or doesn't apply);
        // PPHLE_HUD_TRACE=<n> (n > 1): one frame in n.
        static const char *trace_env = std::getenv("PPHLE_HUD_TRACE");
        static const bool trace = trace_env != nullptr;
        static const int trace_period = trace && std::atoi(trace_env) > 1 ? std::atoi(trace_env) : 600;
        static int traced_frame = -1;
        if (trace && g_hud_trace_frame % trace_period == trace_period / 2) traced_frame = g_hud_trace_frame;
        if (trace && traced_frame == g_hud_trace_frame)
            std::fprintf(stderr, "[hud] prim %d n %d x %.0f-%.0f y %.0f-%.0f frame %.0fx%.0f fb %06x 3d-target %06x to_frame %d clear %d dt %d dw %d tex %d texfb %d 3d %d -> %d\n",
                         prim, count, draw.min_x, draw.max_x, draw.min_y, draw.max_y, draw.frame_width, draw.frame_height,
                         gstate.getFrameBufRawAddress() & 0x1FFFFFu, g_ppgpuLast3DTarget & 0x1FFFFFu, draw.to_frame, draw.clear,
                         draw.depth_test, draw.depth_write, draw.textured, draw.texture_is_framebuffer, draw.draws_3d_this_frame,
                         remap.apply);
        g_through_draws.fetch_add(1, std::memory_order_relaxed);
        if (remap.apply) {
            g_remaps.fetch_add(1, std::memory_order_relaxed);
            for (int i = 0; i < count; ++i) {
                verts[i].y = remap.anchor_y + (verts[i].y - remap.anchor_y) * remap.scale_y;
                if (remap.snap_y) verts[i].y = std::floor(verts[i].y + 0.5f);
            }
            g_ppgpuScissorAnchor = remap.anchor_y;
            g_ppgpuScissorScale = remap.scale_y;
            remapped = true;
        }
    }
    if (remapped || g_ppgpuScissorActive) {
        g_ppgpuScissorActive = remapped;
        gstate_c.Dirty(DIRTY_VIEWPORTSCISSOR_STATE);
    }
}

// Before each output: GE-drawn frames (in VRAM) at the set aspect, CPU-drawn
// ones (movies, in RAM) at their own; and a new frame starts unsqueezed.
void apply_aspect(std::uint32_t display_fb) {
    if (g_display_aspect <= 0.0f && g_ppgpuThroughHook == nullptr) return;
    const bool ge_frame = (display_fb & 0x0F000000u) == 0x04000000u;
    g_main_target = display_fb;
    ++g_hud_trace_frame;
    const float shown = ge_frame && g_display_aspect > 0.0f ? g_display_aspect : 480.0f / 272.0f;
    g_Config.GetDisplayLayoutConfig(DeviceOrientation::Landscape).fDisplayAspectRatio = shown / (480.0f / 272.0f);
    g_ppgpuNonThroughPrims = 0;
    if (g_ppgpuScissorActive) {
        g_ppgpuScissorActive = false;
        gstate_c.Dirty(DIRTY_VIEWPORTSCISSOR_STATE);
    }
}

// PPHLE_TRACE=1: every 120 frames, the display buffer sceDisplay shows and the GE's render target.
void trace_frame(std::uint32_t display_fb, std::uint32_t stride, int fmt) {
    static const bool on = std::getenv("PPHLE_TRACE") != nullptr;
    static int frame = 0;
    if (!on || ++frame % 120 != 0) return;
    struct { std::uint32_t ptr; } top{display_fb};
    FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon();
    VirtualFramebuffer *vfb = fbm ? fbm->GetCurrentRenderVFB() : nullptr;
    std::fprintf(stderr, "[pphle] frame %d display %08x/%u fmt %d, render vfb %08x %ux%u (buffer %ux%u) stride %u\n", frame,
                 top.ptr, stride, (int)fmt, vfb ? vfb->fb_address : 0u, vfb ? vfb->width : 0u, vfb ? vfb->height : 0u,
                 vfb ? vfb->bufferWidth : 0u, vfb ? vfb->bufferHeight : 0u, vfb ? vfb->fb_stride : 0u);
}

// The frame's output (on the GE worker when it is on), for the frame buffer
// sceDisplay showed when the frame ended. Frame pacing stays with the caller.
void present_frame(std::uint32_t display_fb, std::uint32_t stride, int fmt) {
    // PPHLE_SLOW_PRESENT_MS: debug, a slow device's output (ordering races).
    static const int slow_ms = std::getenv("PPHLE_SLOW_PRESENT_MS") ? std::atoi(std::getenv("PPHLE_SLOW_PRESENT_MS")) : 0;
    if (slow_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms));
    trace_frame(display_fb, stride, fmt);
    apply_aspect(display_fb);
    g_draws += gpuStats.perFrame.numDrawCalls;
    gpuStats.ResetFrame();
    if (!g_vulkan) {
        int width = 0, height = 0;
        SDL_GL_GetDrawableSize(g_window, &width, &height);
        if (width > 0 && height > 0 &&
            (width != PSP_CoreParameter().pixelWidth || height != PSP_CoreParameter().pixelHeight)) {
            g_draw->HandleEvent(Draw::Event::LOST_BACKBUFFER, PSP_CoreParameter().pixelWidth,
                                PSP_CoreParameter().pixelHeight);
            set_display_size(width, height);
            g_draw->HandleEvent(Draw::Event::GOT_BACKBUFFER, width, height);
        }
    }
    gpu->PrepareCopyDisplayToOutput(layout());
    gpu->EndHostFrame();
    g_draw->BindFramebufferAsRenderTarget(g_draw->GetPrimarySwapchain(),
                                          {Draw::RPAction::CLEAR, Draw::RPAction::CLEAR, Draw::RPAction::CLEAR,
                                           0xFF000000u, 0.0f, 0},
                                          "BackBuffer");
    gpu->CopyDisplayToOutput(layout());
    g_draw->EndFrame();
    g_draw->Present(Draw::PresentMode::FIFO);
    g_draw->BeginFrame(Draw::DebugFlags::NONE);
    gpu->BeginHostFrame(layout());
}

// ---------------------------------------------------------------------------
// GE on a worker thread (Options::ge_async, off by default). PPSSPP runs
// display lists synchronously inside the GE syscalls; here
// GPUCommon::ProcessDLQueue hands them to a worker so the game's code and the
// GE use two cores, closer to the real PSP, where the GE runs alongside. The
// emulator thread waits for the worker ("join") before anything that touches
// GPU or GE state: GE/display/utility/mpeg/DMA calls, cache flushes, frame
// output, interpreted kernel code, and CoreTiming events not known to be
// GPU-free. The GE's kernel side effects (sync events, GE interrupts) are
// queued on the worker and run at the join. A game whose code rewrites a list
// right after enqueueing it says which lists must run synchronously
// (set_ge_list_policy). PPHLE_GE_ASYNC=0/1 overrides the option.


bool g_ge_async = false;
pphle::GeListPolicy g_ge_policy = nullptr;
bool g_options_ge_async = false;
std::thread g_ge_thread;
std::mutex g_ge_mutex;
std::condition_variable g_ge_cv;
std::atomic<bool> g_ge_busy{false};
bool g_ge_request = false, g_ge_quit = false;
double g_ge_wait_s = 0.0;  // emulator-thread time spent waiting at joins
thread_local bool t_ge_worker = false;
std::uint64_t g_ge_posted = 0, g_ge_sync_runs = 0;

// GPU jobs outside display lists (the frame's output, sceDisplay's flip
// bookkeeping), run by the worker in order with the lists: a job waits until
// every list enqueued before it has finished drawing, and lists enqueued after
// it don't start before it ran. seq numbers order lists and jobs.
struct GpuJob {
    std::uint64_t seq;
    std::function<void()> run;
};
std::deque<GpuJob> g_jobs;                    // guarded by g_ge_mutex
std::atomic<std::uint64_t> g_enqueue_seq{0};  // last list's seq
std::uint64_t g_list_seq[64] = {};            // per display list id (emulator thread writes, under the queue lock)
std::uint64_t g_presents_posted = 0;          // emulator thread
std::atomic<std::uint64_t> g_presents_done{0};

void on_enqueue(int list_id) {
    if (list_id >= 0 && list_id < 64) g_list_seq[list_id] = ++g_enqueue_seq;
}

// ProcessDLQueue, before starting a list (queue lock held): not before an
// earlier job.
bool before_list_start(int list_id) {
    std::lock_guard<std::mutex> lock(g_ge_mutex);
    return g_jobs.empty() || list_id < 0 || list_id >= 64 || g_list_seq[list_id] <= g_jobs.front().seq;
}

// With the queue lock held: has the GE gone as far as it can with the lists
// enqueued up to seq? Walking the queue in the GE's order, it stops at a list
// that waits for its finish/signal interrupt (delivered by the emulator
// thread), is paused, or has reached its stall address (the game appends more
// later) -- the point PPSSPP's synchronous GE reaches before the frame ends.
bool lists_drawn_up_to(std::uint64_t seq) {
    for (int id : gpu->GetDisplayListQueue()) {
        if (id < 0 || id >= 64 || g_list_seq[id] > seq) return true;
        const DisplayList &list = gpu->GetDisplayList(id);
        if (list.state == PSP_GE_DL_STATE_COMPLETED) continue;
        if (list.pendingInterrupt || list.state == PSP_GE_DL_STATE_PAUSED) return true;
        if (list.started && list.pc == list.stall) return true;
        return false;  // the GE can still draw it
    }
    return true;
}

void post_gpu_job(std::function<void()> job) {
    if (!g_ge_async || t_ge_worker) {
        job();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_ge_mutex);
        g_jobs.push_back({g_enqueue_seq.load(), std::move(job)});
        g_ge_busy = true;
        g_ge_request = true;
    }
    g_ge_cv.notify_all();
}

// Worker: run the jobs whose lists are drawn. Returns true if it ran any (lists
// held back behind them may start now).
void worker_note_display_dirty();
bool run_ready_jobs() {
    bool ran = false;
    for (;;) {
        GpuJob job;
        {
            std::lock_guard<std::mutex> ge(g_ppgpuGeLock);
            std::lock_guard<std::mutex> lock(g_ge_mutex);
            if (g_jobs.empty() || !lists_drawn_up_to(g_jobs.front().seq)) return ran;
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        job.run();  // without the queue lock: the output may wait on the display
        worker_note_display_dirty();
        ran = true;
    }
}

// sceDisplay's "drawn since the last flip?" (FramebufferManager's
// ConsumeDisplayDirty: the shown frame buffer was drawn to after it was shown,
// or the display switched). Only the worker may touch the framebuffer manager:
// it consumes those flags after each list and job and publishes them here.
std::atomic<bool> g_disp_dirty{false}, g_disp_really_dirty{false};
void worker_note_display_dirty() {
    if (FramebufferManagerCommon *fbm = gpu->GetFramebufferManagerCommon()) {
        if (fbm->ConsumeDisplayDirty(false)) g_disp_dirty = true;
        if (fbm->ConsumeDisplayDirty(true)) g_disp_really_dirty = true;
    }
}
// The emulator thread's side; also dirty when the shown buffer changed (movies
// are drawn by the CPU into alternating buffers, no list involved).
std::uint32_t g_fb_at_flip = 0;
bool framebuffer_dirty(bool really) {
    PSPPointer<u8> top;
    u32 stride = 0;
    GEBufferFormat fmt{};
    __DisplayGetFramebuf(&top, &stride, &fmt, 0);
    const bool switched = top.ptr != g_fb_at_flip;
    const bool drawn = really ? g_disp_really_dirty.exchange(false) : g_disp_dirty.exchange(false);
    if (really) g_fb_at_flip = top.ptr;
    return drawn || switched;
}

void ge_worker_main() {
    pthread_setname_np(pthread_self(), "GEworker");
    t_ge_worker = true;
    g_ppgpuGeDeferHle = true;
    std::unique_lock<std::mutex> lock(g_ge_mutex);
    for (;;) {
        g_ge_cv.wait(lock, [] { return g_ge_request || g_ge_quit; });
        if (g_ge_quit) return;
        // Lists enqueued while this ran (sceGeListEnQueue no longer waits) set the
        // request again: keep going until there is nothing left.
        while (g_ge_request) {
            g_ge_request = false;
            lock.unlock();
            {
                std::lock_guard<std::mutex> ge(g_ppgpuGeLock);  // ProcessDLQueue drops it while executing a list
                gpu->ProcessDLQueue();
            }
            worker_note_display_dirty();
            const bool ran = run_ready_jobs();
            lock.lock();
            if (ran) g_ge_request = true;  // lists held back behind a job
        }
        // Idle. Jobs may still be queued, waiting for a list's finish interrupt,
        // which only the emulator thread can deliver: it must not wait on us now.
        g_ge_busy = false;
        g_ge_cv.notify_all();
    }
}

// The emulator thread's hold on the GE queue lock (g_ppgpuGeLock), for the GE
// calls that may run while the worker executes a list: enqueueing, GE
// interrupts and their return. Taken only around those, never across a join.
thread_local bool t_holds_ge_lock = false;
struct GeLockScope {
    bool taken = false;
    explicit GeLockScope(bool want) {
        if (want && g_ge_async && !t_holds_ge_lock) {
            g_ppgpuGeLock.lock();
            t_holds_ge_lock = taken = true;
        }
    }
    ~GeLockScope() {
        if (taken) {
            t_holds_ge_lock = false;
            g_ppgpuGeLock.unlock();
        }
    }
};

// The GE's kernel side effects, queued on the worker: run them on the emulator
// thread as soon as possible (they only schedule events and queue interrupts),
// so a list's finish interrupt is delivered and the next list can start.
void ge_replay_deferred() {
    std::vector<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> guard(g_ppgpuGeDeferredMutex);
        if (g_ppgpuGeDeferred.empty()) return;
        pending.swap(g_ppgpuGeDeferred);
    }
    for (auto &action : pending) action();
}

void ge_join() {
    if (!g_ge_async || t_ge_worker) return;
    if (g_ge_busy) {
        // PPHLE_JOIN_TRACE=1: which call (or event) had to wait for the worker.
        static const bool join_trace = std::getenv("PPHLE_JOIN_TRACE") != nullptr;
        if (join_trace) {
            static std::map<std::string, int> joins;
            static double last_print = 0.0;
            ++joins[TimeScope::current ? TimeScope::current->b->name : std::string("(top level)")];
            if (time_now_d() - last_print > 5.0) {
                last_print = time_now_d();
                std::string line;
                for (auto &[name, count] : joins) line += " " + name + "=" + std::to_string(count);
                std::fprintf(stderr, "[joins]%s\n", line.c_str());
                joins.clear();
            }
        }
        static TimeBucket *wait_bucket = bucket("waiting for GE worker");
        TimeScope t(wait_bucket);
        const double start = time_now_d();
        std::unique_lock<std::mutex> lock(g_ge_mutex);
        g_ge_cv.wait(lock, [] { return !g_ge_busy; });
        g_ge_wait_s += time_now_d() - start;
    }
    ge_replay_deferred();
}

// Called by GPUCommon::ProcessDLQueue on the emulator thread: either with the
// worker idle (the caller joined) or holding the GE queue lock.
bool dl_queue_hook() {
    if (t_ge_worker || !g_ge_async) return false;
    bool sync = false;
    if (g_ge_policy != nullptr) {
        for (const DisplayList &list : gpu->ActiveDisplayLists())
            if (list.pc == list.startpc) sync |= g_ge_policy(list.startpc);  // not started yet: ask once
    }
    if (sync) {
        // Run it here, with the worker idle and the queue lock held exactly once.
        const bool held = t_holds_ge_lock;
        if (held) {
            t_holds_ge_lock = false;
            g_ppgpuGeLock.unlock();
        }
        ge_join();
        // Earlier GPU jobs (the last frame's output) come first, or ProcessDLQueue
        // would leave this list queued behind them: run the ready ones here (the
        // worker is idle).
        run_ready_jobs();
        bool jobs_pending;
        {
            std::lock_guard<std::mutex> lock(g_ge_mutex);
            jobs_pending = !g_jobs.empty();
        }
        if (jobs_pending) {
            // Still blocked behind an unfinished list: the worker runs it all in
            // order, and the game waits for that as it would for the list run
            // here (it rewrites the list as soon as it gets control back).
            {
                std::lock_guard<std::mutex> lock(g_ge_mutex);
                g_ge_busy = true;
                g_ge_request = true;
            }
            ++g_ge_posted;
            g_ge_cv.notify_all();
            ge_join();
            ++g_ge_sync_runs;
            if (held) {
                g_ppgpuGeLock.lock();
                t_holds_ge_lock = true;
            }
            return true;
        }
        g_ppgpuGeLock.lock();
        ++g_ge_sync_runs;
        {
            TimeScope t(g_t_ge_sync);
            t_ge_worker = true;  // so this nested call runs the lists here, kernel effects inline
            g_ppgpuGeDeferHle = false;
            gpu->ProcessDLQueue();
            t_ge_worker = false;
        }
        if (held) t_holds_ge_lock = true;
        else g_ppgpuGeLock.unlock();
        return true;
    }
    {
        // Busy or not: the worker runs whatever is queued before it goes idle.
        std::lock_guard<std::mutex> lock(g_ge_mutex);
        g_ge_busy = true;
        g_ge_request = true;
    }
    ++g_ge_posted;
    g_ge_cv.notify_all();
    return true;
}

void ge_start(bool enabled) {
    g_ge_async = enabled;
    if (const char *env = std::getenv("PPHLE_GE_ASYNC")) g_ge_async = std::atoi(env) != 0;
    if (!g_ge_async) return;
    g_ppgpuGeLockActive = true;
    g_ge_thread = std::thread(ge_worker_main);
    g_ppgpuOnEnqueueHook = &on_enqueue;
    g_ppgpuBeforeListStartHook = &before_list_start;
    g_ppgpuFramebufferDirtyHook = &framebuffer_dirty;
    g_ppgpuGpuJobHook = &post_gpu_job;
    g_ppgpuDLQueueHook = &dl_queue_hook;
}

void ge_stop() {
    if (!g_ge_thread.joinable()) return;
    ge_join();
    g_ppgpuDLQueueHook = nullptr;
    g_ppgpuGpuJobHook = nullptr;
    g_ppgpuFramebufferDirtyHook = nullptr;
    g_ppgpuBeforeListStartHook = nullptr;
    g_ppgpuOnEnqueueHook = nullptr;
    g_ppgpuGeLockActive = false;
    {
        // Jobs still waiting (their lists never finished): run them here.
        std::deque<GpuJob> left;
        {
            std::lock_guard<std::mutex> lock(g_ge_mutex);
            left.swap(g_jobs);
        }
        for (auto &job : left) job.run();
    }
    {
        std::lock_guard<std::mutex> lock(g_ge_mutex);
        g_ge_quit = true;
    }
    g_ge_cv.notify_all();
    g_ge_thread.join();
}

// What an import needs while the worker may be drawing: nothing, the GE queue
// lock (enqueueing a list), or the worker idle.
enum class GeAccess { Free, Lock, Join };
bool import_needs_join(std::string_view library, const char *name);
GeAccess import_ge_access(std::string_view library, const char *name) {
    if (library == "sceGe_user" && name && std::strcmp(name, "sceGeListEnQueue") == 0) return GeAccess::Lock;
    return import_needs_join(library, name) ? GeAccess::Join : GeAccess::Free;
}

// Imports that never touch GPU/GE state may run while the worker draws.
bool import_needs_join(std::string_view library, const char *name) {
    static const char *const kFree[] = {
        "ThreadManForUser", "IoFileMgrForUser", "sceAudio", "sceSasCore", "sceAtrac3plus", "sceCtrl", "sceRtc",
        "sceUmdUser", "SysMemUserForUser", "LoadExecForUser", "scePower", "sceSuspendForUser", "StdioForUser",
        "UtilsForUser", "InterruptManager", "ModuleMgrForUser", "sceWlanDrv"};
    const std::string_view fn = name ? name : "";
    // Cache flushes (UtilsForUser) invalidate the texture cache; memcpy/memset may notify the GPU.
    if (fn.find("cache") != std::string_view::npos || fn.find("Cache") != std::string_view::npos ||
        fn.find("Memcpy") != std::string_view::npos || fn.find("Memset") != std::string_view::npos)
        return true;
    // sceDisplay: waiting for and reading the vblank state is GPU-free; setting the frame buffer is not.
    if (library == "sceDisplay")
        return fn.find("Wait") == std::string_view::npos && fn.find("Get") == std::string_view::npos;
    for (const char *free : kFree)
        if (library == free) return false;
    return true;
}

// What the CoreTiming events up to `until` need while the worker may draw:
// GE events (sync, interrupt) the queue lock, anything not known GPU-free a join.
GeAccess events_ge_access(s64 until) {
    static const char *const kFree[] = {
        "ScheduledWakeup", "WaitTimeout", "HLEDelayedResult", "AudioUpdate", "AudioUpdateHost", "SasMix",
        "AtracOutput", "IoAsyncNotify", "IoSyncNotify", "CtrlSampleTimer", "BusySyscallDone", "Alarm", "VTimer",
        "UmdTimeout", "UmdChange", "UmdInsertChange", "VBlankWake",
        // sceDisplay's GPU calls are GPU jobs (ppgpuRunGpu) while the worker is on.
        "EnterVBlank", "LeaveVBlank", "AfterFlip"};
    static const char *const kGe[] = {"GeInterruptEvent", "GeSyncEvent", "GeCycleEvent"};
    GeAccess need = GeAccess::Free;
    const auto &types = CoreTiming::GetEventTypes();
    for (const CoreTiming::Event *ev = CoreTiming::GetFirstEvent(); ev != nullptr && ev->time <= until; ev = ev->next) {
        const char *name = ev->type >= 0 && ev->type < (int)types.size() ? types[ev->type].name : nullptr;
        bool known = false;
        for (const char *f : kFree) known |= name != nullptr && std::strcmp(name, f) == 0;
        if (known) continue;
        for (const char *g : kGe) known |= name != nullptr && std::strcmp(name, g) == 0;
        if (!known) return GeAccess::Join;
        need = GeAccess::Lock;
    }
    return need;
}

// Before CoreTiming::Advance: join when an event about to fire may touch the GPU.
bool due_event_needs_join() {
    static const char *const kFree[] = {
        "ScheduledWakeup", "WaitTimeout", "HLEDelayedResult", "AudioUpdate", "AudioUpdateHost", "SasMix",
        "AtracOutput", "IoAsyncNotify", "IoSyncNotify", "CtrlSampleTimer", "BusySyscallDone", "Alarm", "VTimer",
        "UmdTimeout", "UmdChange", "UmdInsertChange", "VBlankWake"};
    const s64 now = (s64)CoreTiming::GetTicks(currentMIPS);
    const auto &types = CoreTiming::GetEventTypes();
    for (const CoreTiming::Event *ev = CoreTiming::GetFirstEvent(); ev != nullptr && ev->time <= now; ev = ev->next) {
        const char *name = ev->type >= 0 && ev->type < (int)types.size() ? types[ev->type].name : nullptr;
        bool free = false;
        for (const char *f : kFree) free |= name != nullptr && std::strcmp(name, f) == 0;
        if (!free) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// CPU side: the recompiled code as PPSSPP's MIPS core.

Runtime *g_runtime = nullptr;
int g_cycles_per_dispatch = 20;
std::uint64_t g_dispatch_interval = 64;
SceUID g_current_thread = -1;
// Stutter tracing ([spike] lines): wall time per guest thread this frame (from
// one switch to the next, syscalls and waits included) and per interpreted
// start address.
struct FrameTimeEntry { std::string name; double ms = 0.0; };
std::map<SceUID, FrameTimeEntry> g_thread_frame_ms;
std::map<std::uint32_t, FrameTimeEntry> g_interp_frame_ms;
double g_thread_since = 0.0;
void account_thread_time(double now) {
    if (g_thread_since > 0.0 && g_current_thread >= 0) {
        FrameTimeEntry &e = g_thread_frame_ms[g_current_thread];
        if (e.name.empty()) {
            const char *name = __KernelGetThreadName(g_current_thread);
            e.name = name ? name : "?";
        }
        e.ms += (now - g_thread_since) * 1000.0;
    }
    g_thread_since = now;
}
std::uint64_t g_syscalls = 0, g_frames = 0;

inline MIPSState *mips() { return currentMIPS; }
inline std::uint32_t read32(std::uint32_t address) {
    return Memory::IsValidRange(address, 4) ? Memory::ReadUnchecked_U32(address) : 0u;
}

void to_mips(const AllegrexContext &ctx) {
    MIPSState *m = mips();
    std::memcpy(m->r, ctx.gpr.data(), sizeof(m->r));
    std::memcpy(m->f, ctx.fpr.data(), sizeof(m->f));
    std::memcpy(m->v, ctx.vfpu.data(), sizeof(m->v));
    std::memcpy(m->vfpuCtrl, ctx.vfpu_ctrl.data(), sizeof(m->vfpuCtrl));
    m->hi = ctx.hi;
    m->lo = ctx.lo;
    m->pc = ctx.pc;
    m->fcr31 = ctx.fcr31 & ~(1u << 23);
    m->fpcond = (ctx.fcr31 >> 23) & 1u;
}

void from_mips(AllegrexContext &ctx) {
    const MIPSState *m = mips();
    std::memcpy(ctx.gpr.data(), m->r, sizeof(m->r));
    std::memcpy(ctx.fpr.data(), m->f, sizeof(m->f));
    std::memcpy(ctx.vfpu.data(), m->v, sizeof(m->v));
    std::memcpy(ctx.vfpu_ctrl.data(), m->vfpuCtrl, sizeof(m->vfpuCtrl));
    ctx.hi = m->hi;
    ctx.lo = m->lo;
    ctx.pc = m->pc;
    ctx.fcr31 = (m->fcr31 & ~(1u << 23)) | ((m->fpcond & 1u) << 23);
    ctx.gpr[0] = 0;
}

// Tells the runtime when PPSSPP switched threads or redirected the current
// one (interrupt, callback), so nested native frames don't resume.
void note_context(std::uint32_t expected_pc, std::uint32_t pc) {
    const SceUID thread = __KernelGetCurThread();
    if (thread != g_current_thread) {
        account_thread_time(time_now_d());
        g_current_thread = thread;
        const char *name = __KernelGetThreadName(thread);
        psprecomp::set_runtime_thread_identity(thread, name ? name : "?");
    }
    if (pc != expected_pc) psprecomp::runtime_invalidate_execution_context();
}

// SIGTERM/SIGINT (PortMaster's exit hotkey sends SIGTERM first): stop at the
// next safe point and shut down normally, so PPSSPP saves what it keeps on exit
// (the shader cache).
std::atomic<bool> g_quit_requested{false};
extern "C" void on_quit_signal(int) { g_quit_requested.store(true); }

// Everything PPSSPP's Core_RunLoopUntil would do between CPU slices: GE
// execution a syscall asked for, CoreTiming events, frame ends.
void service_core() {
    if (g_quit_requested.load(std::memory_order_relaxed) && g_runtime != nullptr && !g_runtime->stopped()) {
        g_runtime->stop("Quit requested (signal)");
        return;
    }
    for (int guard = 0; guard < 100000; ++guard) {
        switch (coreState) {
        case CORE_RUNNING_GE:
            ge_join();
            gpu->ProcessDLQueue();
            coreState = CORE_RUNNING_CPU;
            hleFinishSyscallAfterGe(mips());
            continue;
        case CORE_NEXTFRAME: {
            coreState = CORE_RUNNING_CPU;
            ++g_frames;
            PSPPointer<u8> shown;
            u32 shown_stride = 0;
            GEBufferFormat shown_fmt{};
            __DisplayGetFramebuf(&shown, &shown_stride, &shown_fmt, 0);
            if (g_ge_async) {
                // At most one frame in flight: the previous frame's output first (the
                // worker draws this frame meanwhile). Stop waiting if the worker went
                // idle, though: then it waits for a GE interrupt only we can deliver.
                {
                    TimeScope t(g_t_present);
                    std::unique_lock<std::mutex> lock(g_ge_mutex);
                    g_ge_cv.wait(lock, [] { return g_presents_done.load() >= g_presents_posted || !g_ge_busy; });
                }
                ++g_presents_posted;
                const std::uint32_t fb = shown.ptr, stride = shown_stride;
                const int fmt = (int)shown_fmt;
                post_gpu_job([fb, stride, fmt] {
                    present_frame(fb, stride, fmt);
                    g_presents_done.fetch_add(1);
                    std::lock_guard<std::mutex> lock(g_ge_mutex);
                    g_ge_cv.notify_all();
                });
            } else {
                TimeScope t(g_t_present);
                present_frame(shown.ptr, shown_stride, (int)shown_fmt);
            }
            {
                TimeScope t(g_t_pacing);
                g_frameTiming.PostSubmit();
            }
            {
                // PPHLE_SPIKE_MS (default 50, 0 = off): a frame that took longer is printed with
                // where its time went, so stutter can be traced to a call.
                static const double spike_ms = std::getenv("PPHLE_SPIKE_MS") ? std::atof(std::getenv("PPHLE_SPIKE_MS")) : 50.0;
                static double last_frame_at = 0.0;
                static int last_pipelines = 0;
                const int pipelines = gpuStats.totals.numPipelinesCreated - last_pipelines;
                last_pipelines = gpuStats.totals.numPipelinesCreated;
                const double now_s = time_now_d();
                const double frame_ms = last_frame_at > 0.0 ? (now_s - last_frame_at) * 1000.0 : 0.0;
                last_frame_at = now_s;
                if (spike_ms > 0.0 && frame_ms >= spike_ms) {
                    std::vector<std::pair<double, TimeBucket *>> top;
                    double covered = 0.0;
                    for (TimeBucket *b : g_buckets) {
                        const double d = (b->seconds - b->frame_last) * 1000.0;
                        if (d > 0.05) top.push_back({d, b});
                        covered += d;
                    }
                    std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                    std::string line;
                    for (size_t i = 0; i < top.size() && i < 5; ++i) {
                        char part[160];
                        std::snprintf(part, sizeof part, ", %s %.1f", top[i].second->name.c_str(), top[i].first);
                        line += part;
                    }
                    // CLOCK_MONOTONIC at the frame's end, to match `perf record -k CLOCK_MONOTONIC` samples.
                    timespec mono{};
                    clock_gettime(CLOCK_MONOTONIC, &mono);
                    std::fprintf(stderr, "[spike] %.0f ms at emu %.2fs mono %.3f (%d new pipelines): game code etc %.1f%s\n", frame_ms,
                                 CoreTiming::GetGlobalTimeUs() / 1e6, mono.tv_sec + mono.tv_nsec / 1e9, pipelines,
                                 std::max(0.0, frame_ms - covered), line.c_str());
                    account_thread_time(now_s);
                    auto print_top = [](const char *what, auto &entries, bool with_addr) {
                        std::vector<std::pair<double, std::string>> top;
                        for (auto &[key, e] : entries) {
                            if (e.ms < 0.5) continue;
                            char label[96];
                            if (with_addr) std::snprintf(label, sizeof label, "%08x (%s)", (unsigned)key, e.name.c_str());
                            else std::snprintf(label, sizeof label, "%s", e.name.c_str());
                            top.push_back({e.ms, label});
                        }
                        if (top.empty()) return;
                        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                        std::string out;
                        for (size_t i = 0; i < top.size() && i < 6; ++i) {
                            char part[128];
                            std::snprintf(part, sizeof part, "%s%s %.1f", i ? ", " : "", top[i].second.c_str(), top[i].first);
                            out += part;
                        }
                        std::fprintf(stderr, "[spike]   %s: %s\n", what, out.c_str());
                    };
                    print_top("guest threads", g_thread_frame_ms, false);
                    print_top("interpreted from", g_interp_frame_ms, true);
                }
                account_thread_time(now_s);
                g_thread_frame_ms.clear();
                g_interp_frame_ms.clear();
                for (TimeBucket *b : g_buckets) b->frame_last = b->seconds;
            }
            {
                // Game frame rhythm: vblanks between switches of the shown frame buffer.
                PSPPointer<u8> top;
                u32 stride = 0;
                GEBufferFormat fmt{};
                __DisplayGetFramebuf(&top, &stride, &fmt, 0);
                const int vcount = (int)(CoreTiming::GetGlobalTimeUs() * 60 / 1001 / 1000);  // vblank index (59.94 Hz)
                if (top.ptr != g_last_shown_fb) {
                    const int gap = vcount - g_last_switch_vcount;
                    if (g_last_switch_vcount >= 0 && gap > 0) ++g_rhythm[std::min(gap, 5)];
                    g_last_shown_fb = top.ptr;
                    g_last_switch_vcount = vcount;
                }
            }
            if (g_frame_callback != nullptr) {
                PSPPointer<u8> top;
                u32 stride = 0;
                GEBufferFormat fmt{};
                __DisplayGetFramebuf(&top, &stride, &fmt, 0);
                g_frame_callback(top.ptr, stride, (std::uint32_t)fmt);
            }
            if (!pump_events()) Core_Stop();
            continue;
        }
        case CORE_REENTER_DISPATCH:
            coreState = CORE_RUNNING_CPU;
            continue;
        case CORE_RUNNING_CPU:
            break;
        default:
            // Powerdown, error, stepping: nothing runs the CPU any more.
            if (g_runtime != nullptr && !g_runtime->stopped())
                g_runtime->stop(std::string("PPSSPP core state ") + CoreStateToString(coreState));
            return;
        }
        if (mips()->downcount < 0) {
            ge_replay_deferred();
            const GeAccess need = g_ge_busy ? events_ge_access((s64)CoreTiming::GetTicks(currentMIPS)) : GeAccess::Free;
            if (need == GeAccess::Join) ge_join();
            GeLockScope ge(need == GeAccess::Lock);
            TimeScope t(g_t_events);
            CoreTiming::Advance(mips());
            continue;
        }
        return;
    }
}

// Runs PPSSPP's handler for one syscall instruction. ctx.pc is the address
// execution continues at afterwards (normally the caller's ra).
thread_local GeAccess t_import_access = GeAccess::Free;

void run_syscall(AllegrexContext &ctx, std::uint32_t op, std::uint32_t resume_pc) {
    ++g_syscalls;
    to_mips(ctx);
    mips()->pc = resume_pc;
    {
        GeLockScope ge(t_import_access == GeAccess::Lock);
        CallSyscall(mips(), MIPSOpcode(op));
    }
    service_core();
    from_mips(ctx);
    note_context(resume_pc, ctx.pc);
}

// Import wrapper: ctx.pc is the stub, which PPSSPP linked as "jr ra; syscall".
void import_call(Runtime &runtime, AllegrexContext &ctx) {
    const std::uint32_t stub = ctx.pc;
    const std::uint32_t first = read32(stub);
    const std::uint32_t second = read32(stub + 4);
    if (first == MIPS_MAKE_JR_RA() && (second & 0xFC00003Fu) == 0x0000000Cu) {
        run_syscall(ctx, second, ctx.gpr[31]);
        return;
    }
    if (first == MIPS_MAKE_JR_RA() && second == 0u) {
        // Left as "jr ra; nop" (an import PPSSPP patches out): returns at once.
        static std::vector<std::uint32_t> seen;
        if (std::find(seen.begin(), seen.end(), stub) == seen.end()) {
            seen.push_back(stub);
            std::fprintf(stderr, "[pphle] import stub %08x is a no-op (jr ra; nop)\n", stub);
        }
        ctx.pc = ctx.gpr[31];
        return;
    }
    if ((first & 0xFC000000u) == 0x08000000u) {
        // Linked to a real module's export: jump there (needs its code recompiled).
        ctx.pc = (stub & 0xF0000000u) | ((first & 0x03FFFFFFu) << 2);
        psprecomp::runtime_invalidate_execution_context();
        return;
    }
    char message[128];
    std::snprintf(message, sizeof message, "pphle: import stub %08x not linked by PPSSPP (%08x %08x)", stub, first, second);
    runtime.stop(message);
}

bool missing_import(Runtime &runtime, std::string_view library, std::uint32_t nid) {
    const char *name = GetHLEFuncName(library, nid);
    const GeAccess access = import_ge_access(library, name);
    TimeBucket *b = bucket(name && *name ? std::string(name) : std::string(library));
    runtime.register_hle(std::string(library), nid, [access, b](Runtime &rt, AllegrexContext &ctx) {
        TimeScope t(b);
        if (access == GeAccess::Join) ge_join();
        t_import_access = access;
        import_call(rt, ctx);
        t_import_access = GeAccess::Free;
    });
    return true;
}

// Code with no recompiled version: PPSSPP's kernel stubs (idle loop,
// thread/callback/interrupt returns, the return stub on each new thread's
// stack) and helper threads it writes into kernel memory (sceUtility's
// ScePafJob ...). PPSSPP's interpreter runs it until execution reaches
// recompiled code again.
struct InterpFrameTimer {
    std::uint32_t start;
    double t0 = time_now_d();
    ~InterpFrameTimer() {
        FrameTimeEntry &e = g_interp_frame_ms[start];
        if (e.name.empty()) {
            const char *name = __KernelGetThreadName(__KernelGetCurThread());
            e.name = name ? name : "?";
        }
        e.ms += (time_now_d() - t0) * 1000.0;
    }
};
bool unknown_pc(Runtime &runtime, AllegrexContext &ctx) {
    TimeScope t(g_t_interp);
    MIPSState *m = mips();
    to_mips(ctx);
    const std::uint32_t start = ctx.pc;
    InterpFrameTimer interp_timer{start};
    for (int step = 0; step < 200000 && !runtime.stopped(); ++step) {
        if (!m->inDelaySlot && step > 0 && runtime.has_function(m->pc)) break;
        if (!Memory::IsValidRange(m->pc, 4)) {
            std::fprintf(stderr, "[pphle] interpreter: bad pc %08x (from %08x, ra %08x, thread %s)\n", m->pc, start,
                         m->r[MIPS_REG_RA], __KernelGetThreadName(__KernelGetCurThread()));
            from_mips(ctx);
            return false;
        }
        // Syscalls in interpreted code while the worker may draw: the idle loop jumps
        // to the next CoreTiming event and runs it (classify it like any event);
        // PPSSPP's own return stubs (interrupt/callback/thread return, where a GE
        // interrupt ends and the next list starts) need the queue lock; anything
        // else waits for the worker.
        GeAccess need = GeAccess::Free;
        if (g_ge_busy) {
            const std::uint32_t op = read32(m->pc);
            if ((op & 0xFC00003Fu) == 0x0000000Cu) {
                const HLEFunction *f = GetSyscallFunctionData(MIPSOpcode(op), m->pc);
                const char *fname = f != nullptr && f->name != nullptr ? f->name : "";
                if (std::strcmp(fname, "_sceKernelIdle") == 0) {
                    const CoreTiming::Event *next = CoreTiming::GetFirstEvent();
                    need = next != nullptr ? events_ge_access(next->time) : GeAccess::Free;
                } else if (std::strcmp(fname, "__KernelReturnFromInterrupt") == 0 ||
                           std::strcmp(fname, "__KernelReturnFromThread") == 0) {
                    need = GeAccess::Lock;
                } else {
                    need = GeAccess::Join;
                }
            }
        }
        if (need == GeAccess::Join) ge_join();
        {
            GeLockScope ge(need == GeAccess::Lock);
            m->SingleStep();
        }
        if (!m->inDelaySlot && (coreState != CORE_RUNNING_CPU || m->downcount < 0)) service_core();
    }
    from_mips(ctx);
    note_context(start, ctx.pc);
    psprecomp::runtime_invalidate_execution_context();
    return true;
}

// Every g_dispatch_interval dispatches: charge the work to CoreTiming and run
// what came due (vblank, timers, wakeups, interrupts).
void timing_hook(Runtime &, AllegrexContext &ctx) {
    if (g_ge_async) ge_replay_deferred();
    mips()->downcount -= (int)(g_dispatch_interval * (std::uint64_t)g_cycles_per_dispatch);
    if (mips()->downcount >= 0 && coreState == CORE_RUNNING_CPU) return;
    to_mips(ctx);
    const std::uint32_t pc = ctx.pc;
    service_core();
    from_mips(ctx);
    note_context(pc, ctx.pc);
}

void report(std::uint64_t dispatch, std::uint32_t pc) {
    static std::uint64_t last_dispatch = 0;
    static double last = time_now_d();
    static std::uint64_t last_frames = 0, last_syscalls = 0, last_draws = 0;
    const double now = time_now_d();
    if (now - last < 5.0) return;
    const std::uint64_t frames = g_frames - last_frames;
    std::fprintf(stderr, "[pphle] %.1f fps, %.0f draws/frame, %.1fM dispatches/s, %.0f syscalls/s, pc %08x thread %s, emu time %.2fs\n",
                 frames / (now - last), frames ? double(g_draws - last_draws) / frames : 0.0,
                 (dispatch - last_dispatch) / (now - last) / 1e6,
                 (g_syscalls - last_syscalls) / (now - last), pc, __KernelGetThreadName(__KernelGetCurThread()),
                 CoreTiming::GetGlobalTimeUs() / 1e6);
    if (g_through_draw_hook != nullptr) {
        static std::uint64_t last_remaps = 0, last_through = 0;
        const std::uint64_t r = g_remaps.load(), t = g_through_draws.load();
        std::fprintf(stderr, "[pphle]   2D draws/frame %.1f, remapped %.1f\n", frames ? double(t - last_through) / frames : 0.0,
                     frames ? double(r - last_remaps) / frames : 0.0);
        last_remaps = r;
        last_through = t;
    }
    {
        static unsigned last_tested = 0, last_culled = 0, last_hashes = 0;
        const unsigned tested = g_ppgpuCullTested, culled = g_ppgpuCullCulled, hashes = g_ppgpuTexHashes;
        if (frames)
            std::fprintf(stderr, "[pphle]   CPU frustum test %.0f draws/frame, culled %.0f; texture hashes/frame %.1f\n",
                         double(tested - last_tested) / frames, double(culled - last_culled) / frames,
                         double(hashes - last_hashes) / frames);
        last_tested = tested;
        last_culled = culled;
        last_hashes = hashes;
    }
    if (g_ge_async) {
        static double last_wait = 0.0;
        static std::uint64_t last_posted = 0, last_sync = 0;
        std::fprintf(stderr, "[pphle]   GE worker: %llu lists async, %llu sync, waited %.0f%% of the time\n",
                     (unsigned long long)(g_ge_posted - last_posted), (unsigned long long)(g_ge_sync_runs - last_sync),
                     100.0 * (g_ge_wait_s - last_wait) / (now - last));
        last_wait = g_ge_wait_s;
        last_posted = g_ge_posted;
        last_sync = g_ge_sync_runs;
    }
    {
        // Nested scopes (events/output inside a syscall) count in both; good enough to rank.
        std::vector<std::pair<double, TimeBucket *>> top;
        double total = 0.0;
        for (TimeBucket *b : g_buckets) {
            const double d = b->seconds - b->last;
            b->last = b->seconds;
            if (d > 0.0) top.push_back({d, b});
        }
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::string line;
        for (size_t i = 0; i < top.size() && i < 6; ++i) {
            char part[160];
            std::snprintf(part, sizeof part, "%s%s %.0f%%", i ? ", " : "", top[i].second->name.c_str(),
                          100.0 * top[i].first / (now - last));
            line += part;
        }
        (void)total;
        std::fprintf(stderr, "[pphle]   time: %s\n", line.c_str());
    }
    {
        static std::uint64_t last_rhythm[6] = {};
        std::uint64_t d[6];
        for (int i = 1; i < 6; ++i) { d[i] = g_rhythm[i] - last_rhythm[i]; last_rhythm[i] = g_rhythm[i]; }
        std::fprintf(stderr, "[pphle]   frame switches every 1/2/3/4/5+ vblanks: %llu %llu %llu %llu %llu\n",
                     (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3],
                     (unsigned long long)d[4], (unsigned long long)d[5]);
    }
    {
        char audio[256];
        if (g_audio_granular) g_granular.GetAudioDebugStats(audio, sizeof audio);
        else g_resampler.GetAudioDebugStats(audio, sizeof audio);
        for (char *c = audio; *c; ++c) if (*c == '\n') *c = ' ';
        std::fprintf(stderr, "[pphle]   audio: %s\n", audio);
    }
    last_draws = g_draws;
    last_dispatch = dispatch;
    last = now;
    last_frames = g_frames;
    last_syscalls = g_syscalls;
}

void configure(const pphle::Options &options) {
    g_Config.Init();
    g_Config.RestoreDefaults(RestoreSettingsBits::SETTINGS | RestoreSettingsBits::CONTROLS, false);
    if (!g_threadManager.IsInitialized()) g_threadManager.Init(cpu_info.num_cores, cpu_info.logical_cpu_count);
    g_Config.bEnableLogging = std::getenv("PPHLE_LOG") != nullptr;
    g_logManager.Init(&g_Config.bEnableLogging, false);
    if (g_Config.bEnableLogging) {
        // PPHLE_LOG=<level 1-5> (default 4 = info): PPSSPP's log on stdout.
        const int level = std::clamp(std::atoi(std::getenv("PPHLE_LOG")), 1, 6);
        for (int i = 0; i < (int)Log::NUMBER_OF_LOGS; ++i) {
            g_logManager.SetEnabled((Log)i, true);
            g_logManager.SetLogLevel((Log)i, (LogLevel)(level ? level : 4));
        }
        g_logManager.EnableOutput(LogOutput::Printf);
    }
    g_Config.memStickDirectory = Path(options.memstick);
    // flash0: (fonts) comes from <nand root>/flash0, which the assets dir has.
    g_Config.nandRootDirectory = Path(options.assets);
    g_VFS.Register("", new DirectoryReader(Path(options.assets)));
    g_Config.bSoftwareRendering = false;
    g_Config.bHardwareTransform = true;
    g_Config.bVertexDecoderJit = true;
    g_Config.iInternalResolution = std::max(1, options.render_scale);
    g_Config.iGPUBackend = (int)(g_vulkan ? GPUBackend::VULKAN : GPUBackend::OPENGL);
    g_Config.bVSync = false;
    // GPU defaults as the ppgpu bridge used them (cheap on handhelds); PPSSPP's
    // own defaults add 4x anisotropic filtering.
    g_Config.iAnisotropyLevel = 0;
    g_Config.iTexFiltering = 1;
    g_Config.bSmart2DTexFiltering = false;
    g_Config.iMultiSampleLevel = 0;
    g_Config.iTexScalingLevel = 1;
    g_Config.bTexHardwareScaling = false;
    g_Config.bTexDeposterize = false;
    g_Config.bSkipBufferEffects = false;
    g_Config.iSkipGPUReadbackMode = 0;
    g_Config.bHighQualityDepth = true;
    if (const char *env = std::getenv("PPGPU_ANISO")) g_Config.iAnisotropyLevel = std::atoi(env);
    if (const char *env = std::getenv("PPHLE_AUDIO")) g_audio_granular = std::strcmp(env, "classic") != 0;
    g_Config.iInflightFrames = 2;
    g_Config.bRenderMultiThreading = true;
    g_Config.bShaderCache = options.shader_cache;
    if (std::getenv("PPHLE_SHADER_CACHE")) g_Config.bShaderCache = std::atoi(std::getenv("PPHLE_SHADER_CACHE")) != 0;
    // Speed trade-offs on the GE thread (see Options::cpu_cull / tex_rehash_frames).
    g_ppgpuCpuCull = options.cpu_cull;
    if (const char *env = std::getenv("PPHLE_CPU_CULL")) g_ppgpuCpuCull = std::atoi(env) != 0;
    g_ppgpuTexRehashFrames = options.tex_rehash_frames;
    if (const char *env = std::getenv("PPHLE_TEX_REHASH")) g_ppgpuTexRehashFrames = std::atoi(env);
    std::fprintf(stderr, "[pphle] CPU frustum test %s, texture rehash every %d frame(s)\n", g_ppgpuCpuCull ? "on" : "off",
                 std::max(1, g_ppgpuTexRehashFrames));
    // B: PPSSPP's own sceMpeg instead of the disc's library (see Options::native_video).
    if (options.native_video) g_Config.iForceEnableHLE |= (int)DisableHLEFlags::sceMpeg;
    if (const char *env = std::getenv("PPHLE_NATIVE_VIDEO")) {
        if (std::atoi(env)) g_Config.iForceEnableHLE |= (int)DisableHLEFlags::sceMpeg;
        else g_Config.iForceEnableHLE &= ~(int)DisableHLEFlags::sceMpeg;
    }
    g_Config.bEnableSound = true;
    g_Config.bMemStickInserted = true;
    g_Config.iPSPModel = PSP_MODEL_SLIM;
    g_Config.bFirstRun = false;
    g_Config.bAutoSaveSymbolMap = false;
    g_Config.bEnableCheats = false;
    g_Config.iLanguage = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    g_Config.iButtonPreference = PSP_SYSTEMPARAM_BUTTON_CROSS;
    if (const char *env = std::getenv("PPGPU_RES")) g_Config.iInternalResolution = std::atoi(env);
    if (options.cycles_per_dispatch > 0) g_cycles_per_dispatch = options.cycles_per_dispatch;
    if (const char *env = std::getenv("PPHLE_CPD")) g_cycles_per_dispatch = std::max(1, std::atoi(env));
}

}  // namespace

// ---------------------------------------------------------------------------
// What PPSSPP's Core expects a frontend to provide.

void NativeFrame(GraphicsContext *) {}
void NativeResized() {}
void System_LaunchUrl(LaunchUrlType, std::string_view) {}
std::string System_GetProperty(SystemProperty) { return ""; }
std::vector<std::string> System_GetPropertyStringVec(SystemProperty) { return {}; }
int64_t System_GetPropertyInt(SystemProperty prop) {
    switch (prop) {
    case SYSPROP_SYSTEMVERSION: return 31;
    case SYSPROP_AUDIO_SAMPLE_RATE: return kAudioRate;
    default: return -1;
    }
}
float System_GetPropertyFloat(SystemProperty prop) {
    switch (prop) {
    case SYSPROP_DISPLAY_REFRESH_RATE: return 60.0f;
    case SYSPROP_DISPLAY_DPI: return 96.0f;
    case SYSPROP_DISPLAY_SAFE_INSET_LEFT:
    case SYSPROP_DISPLAY_SAFE_INSET_RIGHT:
    case SYSPROP_DISPLAY_SAFE_INSET_TOP:
    case SYSPROP_DISPLAY_SAFE_INSET_BOTTOM: return 0.0f;
    default: return -1.0f;
    }
}
bool System_GetPropertyBool(SystemProperty prop) {
    switch (prop) {
    case SYSPROP_CAN_JIT: return true;
    case SYSPROP_HAS_KEYBOARD: return true;
    default: return false;
    }
}
void System_Notify(SystemNotification) {}
void System_PostUIMessage(UIMessage, std::string_view) {}
void System_RunOnMainThread(std::function<void()> func) { func(); }
std::vector<std::string> System_GetCameraDeviceList() { return {}; }
void System_AskForPermission(SystemPermission) {}
PermissionStatus System_GetPermissionStatus(SystemPermission) { return PERMISSION_STATUS_GRANTED; }
void System_AudioGetDebugStats(char *buf, size_t) { if (buf) buf[0] = '\0'; }
void System_AudioClear() { g_resampler.Clear(); }
void System_AudioPushSamples(const s32 *audio, int numSamples, float volume) {
    if (!audio) return;
    if (g_audio_granular) g_granular.PushSamples(audio, numSamples, volume);
    else g_resampler.PushSamples(audio, numSamples, volume);
}
bool System_MakeRequest(SystemRequestType, int, const std::string &, const std::string &, int64_t, int64_t) {
    return false;
}
bool System_AudioRecordingIsAvailable() { return false; }
bool NativeSaveSecret(std::string_view, std::string_view) { return false; }
std::string NativeLoadSecret(std::string_view) { return ""; }

// ---------------------------------------------------------------------------

namespace pphle {

std::uint32_t prepare_window(const Options &options) {
    g_vulkan = options.vulkan;
    if (const char *backend = std::getenv("PPGPU_BACKEND"))
        g_vulkan = std::strcmp(backend, "vulkan") == 0 || std::strcmp(backend, "vk") == 0;
    if (g_vulkan) return SDL_WINDOW_VULKAN;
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

bool boot(const Options &options, SDL_Window *window, std::string *error) {
    TimeInit();
    configure(options);
    if (!create_graphics(window, error)) return false;

    CoreParameter param;
    param.cpuCore = CPUCore::INTERPRETER;  // never runs: the recompiled code is the CPU
    param.gpuCore = g_vulkan ? GPUCORE_VULKAN : GPUCORE_GLES;
    param.bUseVertexDecoderJit = true;
    param.graphicsContext = &g_graphics_context;
    param.enableSound = true;
    param.fileToStart = Path(options.game);
    param.nandRoot = g_Config.nandRootDirectory;
    param.headLess = false;
    param.startBreak = false;
    param.loadGameConfigs = false;
    param.renderScaleFactor = g_Config.iInternalResolution;
    param.renderWidth = 480 * param.renderScaleFactor;
    param.renderHeight = 272 * param.renderScaleFactor;
    param.pixelWidth = PSP_CoreParameter().pixelWidth;
    param.pixelHeight = PSP_CoreParameter().pixelHeight;
    param.fastForward = false;
    param.updateRecent = false;
    param.mapExtraRam = options.extra_ram;
    g_options_ge_async = options.ge_async;
    if (!PSP_InitStart(param)) {
        *error = "PSP_InitStart failed for " + options.game;
        return false;
    }
    BootState state;
    while ((state = PSP_InitUpdate(error)) == BootState::Booting) sleep_ms(1, "pphle-boot");
    if (!PSP_IsInited()) {
        if (error->empty()) *error = "PPSSPP could not boot " + options.game;
        return false;
    }
    set_display_size(PSP_CoreParameter().pixelWidth, PSP_CoreParameter().pixelHeight);
    g_draw->BeginFrame(Draw::DebugFlags::NONE);
    gpu->BeginHostFrame(layout());
    coreState = CORE_RUNNING_CPU;
    start_audio();
    g_booted = true;
    std::fprintf(stderr, "[pphle] booted %s: RAM %u MiB, entry pc %08x, thread %s\n", options.game.c_str(),
                 Memory::g_MemorySize >> 20, mips()->pc, __KernelGetThreadName(__KernelGetCurThread()));
    return true;
}

bool storage_provider(std::uint32_t size, std::uint8_t **ram, std::uint8_t **vram) {
    if (Memory::base == nullptr || size > Memory::g_MemorySize) {
        std::fprintf(stderr, "[pphle] RAM request %u MiB, PPSSPP has %u MiB\n", size >> 20, Memory::g_MemorySize >> 20);
        return false;
    }
    *ram = Memory::base + 0x08000000u;
    *vram = Memory::base + 0x04000000u;
    return true;
}

std::uint32_t ram_size() { return Memory::g_MemorySize; }

std::uint32_t attach(Runtime &runtime) {
    g_runtime = &runtime;
    std::signal(SIGTERM, on_quit_signal);
    std::signal(SIGINT, on_quit_signal);
    psprecomp::set_runtime_missing_import_hook(&missing_import);
    psprecomp::set_runtime_unknown_pc_hook(&unknown_pc);
    if (const char *env = std::getenv("PPHLE_INTERVAL")) g_dispatch_interval = std::max(1, std::atoi(env));
    ge_start(g_options_ge_async);
    psprecomp::set_runtime_starvation_hook(&timing_hook, g_dispatch_interval);
    psprecomp::set_runtime_heartbeat_hook(&report, 1u << 12);
    from_mips(runtime.cpu());
    note_context(runtime.cpu().pc, runtime.cpu().pc);
    if (const char *env = std::getenv("PPHLE_PEEK")) {
        const std::uint32_t a = (std::uint32_t)std::strtoul(env, nullptr, 16);
        std::fprintf(stderr, "[pphle] peek %08x: ppsspp %08x %08x, runtime %08x %08x\n", a, read32(a), read32(a + 4),
                     runtime.memory().load32(a), runtime.memory().load32(a + 4));
    }
    std::fprintf(stderr, "[pphle] CPU = recompiled code, %d cycles per dispatch, timing every %llu dispatches, GE %s\n",
                 g_cycles_per_dispatch, (unsigned long long)g_dispatch_interval, g_ge_async ? "on a worker thread" : "inline");
    return runtime.cpu().pc;
}

void set_input_provider(InputProvider provider) { g_input_provider = provider; }
void set_frame_callback(FrameCallback callback) { g_frame_callback = callback; }

void set_display_aspect(float display_aspect) {
    g_display_aspect = display_aspect > 0.0f ? display_aspect : 0.0f;
    std::fprintf(stderr, "[pphle] display aspect %.4f (0 = frame shape)\n", g_display_aspect);
}

void set_through_draw_hook(ThroughDrawHook hook) {
    g_through_draw_hook = hook;
    g_ppgpuThroughHook = hook != nullptr ? &through_hook : nullptr;
}

void set_ge_list_policy(GeListPolicy policy) { g_ge_policy = policy; }

void shutdown() {
    if (!g_booted) return;
    g_booted = false;
    ge_stop();
    if (g_audio_device) SDL_CloseAudioDevice(g_audio_device);
    gpu->EndHostFrame();
    g_draw->EndFrame();
    PSP_Shutdown(true);
    if (g_vulkan) {
        ppgpu_vulkan_shutdown(g_draw);
        g_draw = nullptr;
        return;
    }
    g_render_manager->NotifyEmuThreadExit();
    if (g_render_thread.joinable()) g_render_thread.join();
}

}  // namespace pphle
