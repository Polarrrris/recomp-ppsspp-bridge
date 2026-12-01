# recomp-ppsspp-bridge

Run a statically recompiled PSP game (a [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp)-style
runtime and its generated C++) on top of [PPSSPP](https://github.com/hrydgard/ppsspp):

| Mode | Header | What PPSSPP does | What the recomp host keeps |
| --- | --- | --- | --- |
| **ppgpu** | `ppgpu/ppgpu.h` | GE/GPU only (GL, GLES or Vulkan) | its own HLE, timing, audio |
| **pphle** | `ppgpu/pphle.h` | the whole Core: disc boot, loader, kernel, threads, CoreTiming, HLE modules, audio, savedata, sceMpeg, GE/GPU | **only the CPU** (the generated code) |

Games using it: GTA Liberty City Stories (`Polarrrris/lcs-ppgpu`), GTA Vice City Stories (in progress).

No game data is in this repository. License: GPL-2.0-or-later (PPSSPP is GPL; PSPRecomp is MIT).

## Layout

| Path | What |
| --- | --- |
| `ppgpu/` | The bridge library (CMake project): `ppgpu` (GPU only) and, with `-DPPGPU_HLE=ON`, `pphle` (Core as the system layer) |
| `ppsspp/` | Submodule: PPSSPP `recomp-bridge` branch (Polarrrris/ppsspp, upstream `b00192d` + one commit of hooks) |
| `patches/psprecomp-hooks.patch` | The framework changes a PSPRecomp tree needs (applies to PSPRecomp `f6e7d41` and lcs-recomp `2d58632`) |
| `cmake/aarch64-r36s.cmake` | Cross toolchain for the R36S (RK3326); sysroot from `$R36S_SYSROOT` or `~/r36s-lcs/sysroot` |
| `tools/make_save_sfo.py` | Adds a PARAM.SFO to a raw save so PPSSPP's savedata module loads it |

## PSPRecomp framework patch

`patches/psprecomp-hooks.patch` touches only `include/psprecomp/` and `src/`:

- `GuestMemory` storage provider (`set_guest_storage_provider`): RAM/VRAM come from PPSSPP's address space, nothing is copied, and provider memory is not cleared (it holds the game PPSSPP loaded).
- `include/psprecomp/runtime_hooks.hpp` (new; kept out of `runtime.hpp` so the generated units do not rebuild):
  - `set_runtime_unknown_pc_hook`: PCs without generated code go to PPSSPP's interpreter until a recompiled PC is reached.
  - `set_runtime_missing_import_hook`: an import without host HLE is registered on first use and routed to PPSSPP's syscall.
  - `runtime_invalidate_execution_context`: thread switches, interrupts and callbacks done by PPSSPP.

```sh
git -C <pspRecompTree> apply /path/to/recomp-ppsspp-bridge/patches/psprecomp-hooks.patch
```

## pphle API (`ppgpu/pphle.h`)

| API | Use |
| --- | --- |
| `Options` (game, memstick, vulkan, render_scale, cycles_per_dispatch, `extra_ram`, `ge_async`, `native_video`, `shader_cache`, `cpu_cull`) | boot options |
| `boot` / `storage_provider` / `attach` / `shutdown` | lifecycle |
| `set_input_provider` | the game's own key/pad/mouse mapping → sceCtrl |
| `set_frame_callback` | after each presented frame (logs, test scripts) |
| `set_ge_list_policy` | with `ge_async`, which display lists must run synchronously |
| `set_display_aspect` | present GE frames at a given aspect (movies keep theirs) |
| `set_through_draw_hook` | generic 2D (through-mode) draw hook: the game returns a Y remap (HUD squeeze for 4:3, etc.) |

Game-specific rules (input mapping, list policy, HUD rules) belong in the game's host, not here.

**Porting a new game:** start with `ge_async=false` (PPSSPP's own synchronous GE), check whether the game rewrites a display list right after enqueueing it before writing a list policy, and calibrate `cycles_per_dispatch` per game. The generated code must be built for the executable PPSSPP loads (same load base, e.g. `0x08804000`).

## Build (PC)

```sh
git clone --recurse-submodules https://github.com/Polarrrris/recomp-ppsspp-bridge.git
cd recomp-ppsspp-bridge
# pphle needs the PPSSPP Core target (and system FFmpeg, or the disc's sceMpeg_library will not start)
cmake -S ppsspp -B ppsspp/build-x86-hle -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DHEADLESS=ON -DHEADLESS_CROSS=ON -DUSE_DISCORD=OFF -DUSE_MINIUPNPC=OFF -DUSE_FFMPEG=ON -DUSE_SYSTEM_FFMPEG=ON -DUNITTEST=OFF
ninja -C ppsspp/build-x86-hle Core
```

The game's CMake then adds `ppgpu/` as a subdirectory with `PPSSPP_BUILD=<that build tree>` and
`PPGPU_HLE=ON` (or OFF for GPU only; then the PPSSPP targets `Common GPU` are enough).
On a system without Vulkan headers add `-isystem <repo>/ppsspp/ext` to the C++ flags.

R36S: `-DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-r36s.cmake`; PPSSPP with
`-DUSING_GLES2=ON -DUSING_EGL=ON -DUSE_VULKAN_DISPLAY_KHR=ON -DUSING_X11_VULKAN=OFF -DUSE_WAYLAND_WSI=OFF -DPPSSPP_NO_X11=ON`;
the bridge with `-DPPGPU_GLES=ON`.

## Updating PPSSPP

Work on the `recomp-bridge` branch inside `ppsspp/`, push to `Polarrrris/ppsspp`, then commit the new
submodule pointer here. To move to a newer upstream: `git -C ppsspp fetch origin && git -C ppsspp rebase origin/master`.
