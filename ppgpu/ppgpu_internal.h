#pragma once
#include <cstdint>

// Hooks the Core stand-ins read from the bridge.
std::uint64_t ppgpu_now_ticks();
int ppgpu_flip_count();
void ppgpu_display_framebuffer(std::uint32_t *addr, std::uint32_t *stride, std::uint32_t *format);
