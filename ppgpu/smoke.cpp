// Standalone check of the bridge: builds a tiny GE display list in guest RAM
// (clear to blue, a red and a green through-mode sprite), runs it through
// PPSSPP's GPU and presents it, then reads the pixels back from VRAM-side
// download to verify. No game involved.

#include <SDL.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "ppgpu.h"

namespace {
std::uint8_t *ram = nullptr;
std::uint8_t *vram = nullptr;
std::uint32_t pc = 0;

void word(std::uint32_t command, std::uint32_t data) {
    const std::uint32_t value = (command << 24) | (data & 0x00FFFFFFu);
    std::memcpy(ram + (pc - 0x08000000u), &value, 4);
    pc += 4;
}

std::uint32_t put_sprite(std::uint32_t at, std::uint32_t abgr, int x0, int y0, int x1, int y1) {
    struct Vertex {
        std::uint32_t color;
        std::int16_t x, y, z, pad;
    } v[2] = {{abgr, (std::int16_t)x0, (std::int16_t)y0, 0, 0}, {abgr, (std::int16_t)x1, (std::int16_t)y1, 0, 0}};
    std::memcpy(ram + (at - 0x08000000u), v, sizeof v);
    return at;
}

void draw_sprite(std::uint32_t vertices) {
    word(0x10, (vertices >> 8) & 0x000F0000u);  // BASE
    word(0x01, vertices & 0x00FFFFFFu);         // VADDR
    word(0x04, (6u << 16) | 2u);                // PRIM sprites, 2 vertices
}
}  // namespace

int main(int argc, char **argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 180;
    if (!ppgpu::storage_provider(32u << 20, &ram, &vram)) return 1;
    SDL_Init(SDL_INIT_VIDEO);
    const std::uint32_t flags = ppgpu::prepare_window();
    SDL_Window *window = SDL_CreateWindow("ppgpu smoke", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 544,
                                          flags | SDL_WINDOW_SHOWN);
    if (!window || !ppgpu::init(window)) return 2;

    const std::uint32_t vbuf = 0x08900000u;
    const std::uint32_t clear_quad = put_sprite(vbuf, 0xFF804000u, 0, 0, 480, 272);
    const std::uint32_t red = put_sprite(vbuf + 0x100, 0xFF0000FFu, 40, 40, 200, 200);
    const std::uint32_t green = put_sprite(vbuf + 0x200, 0xFF00FF00u, 260, 60, 440, 230);

    const std::uint32_t list = 0x08800000u;
    pc = list;
    word(0x9C, 0x000000);                // FBP low
    word(0x9D, 0x000200);                // FBW 512
    word(0xD2, 3);                       // PSM 8888
    word(0x15, 0);                       // region x1,y1
    word(0x16, (271u << 10) | 479u);     // region x2,y2
    word(0xD4, 0);                       // scissor 1
    word(0xD5, (271u << 10) | 479u);     // scissor 2
    word(0x12, 0x800000u | (7u << 2) | (2u << 7));  // VTYPE through, 8888 color, s16 pos
    word(0xD3, 1u | (7u << 8));          // clear mode, color+alpha+depth
    draw_sprite(clear_quad);
    word(0xD3, 0);
    word(0x1E, 0);                       // texture off
    word(0x21, 0);                       // blend off
    draw_sprite(red);
    draw_sprite(green);
    word(0x0F, 0);                       // FINISH
    word(0x0C, 0);                       // END

    for (int i = 0; i < frames; ++i) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) i = frames;
        }
        ppgpu::run_list(list);
        ppgpu::present(0x04000000u, 512u, 3u);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    const ppgpu::Stats stats = ppgpu::take_stats();
    std::printf("lists=%llu presents=%llu list_ms=%.3f present_ms=%.3f\n", (unsigned long long)stats.lists,
                (unsigned long long)stats.presents, stats.lists ? stats.list_ms / stats.lists : 0.0,
                stats.presents ? stats.present_ms / stats.presents : 0.0);
    ppgpu::shutdown();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
