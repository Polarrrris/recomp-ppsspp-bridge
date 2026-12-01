#pragma once
// Public interface of the PPSSPP GPU bridge. Deliberately free of PPSSPP
// headers so the recompiled game's sources can include it.

#include <cstdint>

struct SDL_Window;

namespace ppgpu {

// GuestMemory storage provider: reserves PSP address space laid out the way
// PPSSPP expects (RAM at 0x08000000 and mirrors, VRAM at 0x04000000 and
// mirrors) and hands RAM/VRAM pointers to the recompiled runtime.
bool storage_provider(std::uint32_t ram_size, std::uint8_t **ram, std::uint8_t **vram);

// Call before SDL_CreateWindow. Sets GL attributes and returns the window
// flags the window needs (SDL_WINDOW_OPENGL).
std::uint32_t prepare_window();

// Creates the GL context on the window, starts the render thread and the
// PPSSPP GPU. Call once, from the thread that created the window.
bool init(SDL_Window *window);
bool active();

// Interprets one display list to its end, on the calling thread. All of
// run_list/present must come from the same thread.
void run_list(std::uint32_t list_address);

// Shows the display framebuffer if anything was drawn since the last call.
// source_width/height: the region of it to show (0 = PSP's 480x272).
// Returns true when a new frame went to the screen.
bool present(std::uint32_t framebuffer, std::uint32_t stride, std::uint32_t pixel_format,
             std::uint32_t source_width = 0, std::uint32_t source_height = 0);

// Shows drawn frames at display_aspect (width/height; 0 = the frame's own
// shape) and squeezes the game's 2D HUD draws vertically by hud_shrink
// (< 1, e.g. 0.75 for a 16:9 game on a 4:3 screen) toward the nearest
// screen edge, so HUD shapes stay right. Call before init().
void set_aspect(float display_aspect, float hud_shrink);

void shutdown();

struct Stats {
    std::uint64_t lists{};
    std::uint64_t presents{};
    double list_ms{};
    double present_ms{};
};
Stats take_stats();

}  // namespace ppgpu
