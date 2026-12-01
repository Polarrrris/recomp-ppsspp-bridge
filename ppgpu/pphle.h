#pragma once
// PPSSPP as the system layer for a recompiled PSP game.
//
// PPSSPP's own Core boots the game (loader, kernel, threads, CoreTiming,
// sceDisplay/sceGe/audio/IO/savedata ...) and its GPU draws; only the CPU is
// replaced: the recompiled code runs where PPSSPP's interpreter/JIT would.
// Every import the game calls goes to PPSSPP's HLE function for it.
//
// Free of PPSSPP headers so game hosts can include it. PPSSPP is GPLv2+.

#include <cstdint>
#include <string>

struct SDL_Window;

namespace psprecomp {
class Runtime;
}

namespace pphle {

struct Options {
    std::string game;        // ISO/CSO file or a directory holding PSP_GAME/
    std::string memstick;    // memory stick root (PSP/SAVEDATA ...)
    std::string assets;      // PPSSPP assets dir (flash0 fonts, ppge atlas, compat.ini)
    bool vulkan = false;
    int render_scale = 1;    // internal resolution multiplier
    // Guest cycles charged per recompiled-code dispatch (CoreTiming has no
    // instruction count to go by). 0 = default.
    int cycles_per_dispatch = 0;
    // Map the PSP-2000's extra 32 MB (0x0A000000-0x0C000000) outside the
    // kernel's user partition, for game code that keeps its own data there.
    bool extra_ram = false;
    // Run GE display lists on a worker thread, in parallel with the game's
    // code (as the real GE does), instead of PPSSPP's synchronous way. Faster
    // on multi-core devices; only safe for a game that does not rewrite a list
    // right after enqueueing it -- see set_ge_list_policy(). Off by default.
    // PPHLE_GE_ASYNC=0/1 overrides.
    bool ge_async = false;
    // Movies through PPSSPP's own sceMpeg (native code, FFmpeg on several
    // threads) instead of the disc's mpeg library, which has no recompiled
    // code and runs in PPSSPP's interpreter. PPSSPP prefers the real library
    // for accuracy; this trades that for speed on slow devices.
    bool native_video = false;
    // Keep PPSSPP's shader/pipeline cache (<memstick>/PSP/SYSTEM/CACHE), so
    // effects compiled once don't stall the next run.
    bool shader_cache = false;
    // PPSSPP tests every 3D draw against the view on the CPU (scanning all its
    // vertices) to skip the ones off screen. A game that culls its own objects
    // gains little from it: false sends every draw to the GPU, which clips it.
    // PPHLE_CPU_CULL=0/1 overrides.
    bool cpu_cull = true;
    // PPSSPP re-hashes a texture's memory each time the game syncs with the GE,
    // to see whether it changed. N > 0: at most once per N frames per texture
    // (a change shows up to N frames late). PPHLE_TEX_REHASH=N overrides.
    int tex_rehash_frames = 0;
};

// Call before SDL_CreateWindow: GL attributes; returns the window flags.
std::uint32_t prepare_window(const Options &options);

// Creates the graphics context on the window and boots the game in PPSSPP
// (game loaded and relocated, main thread created). Returns false with a
// message on failure.
bool boot(const Options &options, SDL_Window *window, std::string *error);

// GuestMemory storage provider handing out PPSSPP's RAM and VRAM (call
// psprecomp::set_guest_storage_provider(pphle::storage_provider) after boot,
// before constructing the Runtime).
bool storage_provider(std::uint32_t ram_size, std::uint8_t **ram, std::uint8_t **vram);
std::uint32_t ram_size();

// Hooks the runtime up to PPSSPP (imports, kernel stubs, timing) and loads
// the boot thread's registers into it. Returns the PC to run from.
std::uint32_t attach(psprecomp::Runtime &runtime);

// Optional: the host's own input (key bindings, mouse, pad). Called once per
// frame instead of pphle's built-in SDL handling; it owns the SDL event queue.
// Fills PSP button bits (sceCtrl layout) and the raw left stick (0-255, 128
// centre, 0 = up/left). Returns false when the window was closed.
using InputProvider = bool (*)(std::uint32_t *buttons, std::uint8_t *stick_x, std::uint8_t *stick_y);
void set_input_provider(InputProvider provider);

// Optional: called on the emulator thread after each frame went to the
// screen, with the frame buffer sceDisplay shows (frame logs, test rigs).
using FrameCallback = void (*)(std::uint32_t framebuffer, std::uint32_t stride, std::uint32_t pixel_format);
void set_frame_callback(FrameCallback callback);

// With ge_async: called once for each display list as it is about to start;
// return true to run that list synchronously (the game rewrites it right
// after enqueueing). Without a policy every list runs on the worker.
using GeListPolicy = bool (*)(std::uint32_t list_start);
void set_ge_list_policy(GeListPolicy policy);

// GE-drawn frames (in VRAM) shown at display_aspect (width/height; 0 = the
// frame's own shape). CPU-drawn ones (movies) keep theirs.
void set_display_aspect(float display_aspect);

// Per-draw hook for the game's 2D (through-mode) draws: pphle describes each
// one, the game may answer with a vertical remap y' = anchor + (y - anchor) *
// scale, applied to the vertices and the scissor (e.g. keeping a 16:9 game's
// HUD in shape on a 4:3 screen). Runs on the GE thread.
struct ThroughDraw {
    int prim{};                  // GE primitive type (3 triangles, 6 rectangles ...)
    int vertex_count{};
    float min_x{}, min_y{}, max_x{}, max_y{};
    float frame_width{}, frame_height{};  // the frame being drawn
    bool to_frame{};             // targets the buffer the frame's latest 3D draw went to
    bool clear{};                // clear mode
    bool depth_test{}, depth_write{};
    bool texture_is_framebuffer{};
    bool textured{};             // texture mapping on
    int draws_3d_this_frame{};   // non-through draws so far in this frame
};
struct DrawRemap {
    bool apply{};
    float anchor_y{};
    float scale_y{1.0f};
    // Round the remapped Y to whole pixels: a textured quad whose edge lands on a
    // half pixel samples the texture's opposite edge there (a thin line).
    bool snap_y{};
};
using ThroughDrawHook = DrawRemap (*)(const ThroughDraw &draw);
void set_through_draw_hook(ThroughDrawHook hook);

void shutdown();

}  // namespace pphle
