// Minimal stand-ins for the parts of PPSSPP's Core that its GPU module links
// against. The recompiled game owns the CPU, kernel, threads and timing; this
// file only gives the GPU what it needs to interpret display lists and draw.
//
// PPSSPP is GPLv2+, so a binary that links this bridge is GPL as a whole.

#include "ppsspp_config.h"

#include <cstring>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/File/Path.h"
#include "Common/System/System.h"
#include "Common/GPU/thin3d.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/ControlMapper.h"
#include "Core/Core.h"
#include "Core/CoreParameter.h"
#include "Core/CoreTiming.h"
#include "Core/Debugger/MemBlockInfo.h"
#include "Core/Debugger/SymbolMap.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/FrameTiming.h"
#include "Core/HDRemaster.h"
#include "Core/HLE/sceDisplay.h"
#include "Core/HLE/sceGe.h"
#include "Core/HLE/sceKernelInterrupt.h"
#include "Core/HLE/sceKernelMemory.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/HLE/scePower.h"
#include "Core/HW/Display.h"
#include "Core/KeyMap.h"
#include "Core/MemMap.h"
#include "Core/MemMapHelpers.h"
#include "Core/MIPS/JitCommon/JitCommon.h"
#include "Core/MIPS/MIPS.h"
#include "Core/Reporting.h"
#include "Core/System.h"
#include "Core/Util/PPGeDraw.h"
#include "Core/Util/PathUtil.h"

#include "ppgpu_internal.h"

// ---- Config -------------------------------------------------------------
// Zero-initialized as a global; ppgpu_apply_default_config() fills in what
// the GPU reads.
Config g_Config;
Config::~Config() {}
bool DisplayLayoutConfig::InternalRotationIsPortrait() const {
	return iInternalScreenRotation == ROTATION_LOCKED_VERTICAL || iInternalScreenRotation == ROTATION_LOCKED_VERTICAL180;
}
bool DisplayLayoutConfig::ResetToDefault(std::string_view) { return false; }
std::unique_ptr<ConfigBlock> DisplayLayoutConfig::NewDefault(std::string_view) const { return nullptr; }

const char *PPSSPP_GIT_VERSION = "lcs-ppgpu";

// ---- System -------------------------------------------------------------
CoreParameter g_CoreParameter;
bool g_coreCollectDebugStats = false;
bool g_DoubleTextureCoordinates = false;
volatile CoreState coreState = CORE_RUNNING_CPU;
ParamSFOData g_paramSFO;
std::string ParamSFOData::GetDiscID() { return "ULUS10041"; }
SymbolMap *g_symbolMap = nullptr;
bool SymbolMap::GetLabelValue(const char *, u32 &) { return false; }
FrameTiming g_frameTiming;
void FrameTiming::ComputePresentMode(Draw::DrawContext *, bool) {
	presentMode_ = Draw::PresentMode::FIFO;
	fastForwardSkipFlip_ = false;
}
void FrameTiming::DeferWaitUntil(double, double *) {}
void FrameTiming::PostSubmit() {}

GlobalUIState GetUIState() { return UISTATE_INGAME; }
bool Core_IsStepping() { return false; }
Path GetSysDirectory(PSPDirectories) { return Path(); }
bool HasParentDirComponent(std::string_view path) { return path.find("..") != std::string_view::npos; }
bool HasPathTraversal(std::string_view path) { return path.find("..") != std::string_view::npos; }
bool IsSafePathComponent(std::string_view name) { return name.find('/') == std::string_view::npos && name != ".."; }

std::string System_GetProperty(SystemProperty) { return ""; }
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

namespace Reporting {
void NotifyDebugger() {}
void UpdateConfig() {}
}

std::vector<std::string> DisassembleX86(const u8 *, int, std::vector<int> *) { return {}; }
#if PPSSPP_ARCH(ARM64)
std::vector<std::string> DisassembleArm64(const u8 *, int) { return {}; }
#endif

// ---- Timing / kernel ----------------------------------------------------
// The GPU only uses ticks to model GE execution time for sync waits. The game
// thread never blocks on PPSSPP's model, so a fixed clock is enough.
int CPU_HZ = 222000000;
MIPSState *currentMIPS = nullptr;
namespace CoreTiming {
u64 GetTicks(MIPSState *) { return ppgpu_now_ticks(); }
}
bool __KernelIsDispatchEnabled() { return true; }
bool __IsInInterrupt() { return false; }
bool __InterruptsEnabled() { return true; }
int sceKernelGetCompiledSdkVersion() { return 0x06060010; }
int PowerScaleFromDefaultClock(int us) { return us; }

// sceGe sync hooks. The recompiled HLE layer does its own callbacks and
// sync, so these only report "nothing waiting".
bool __GeTriggerSync(GPUSyncType, int, u64) { return false; }
bool __GeTriggerInterrupt(int, u32, u64) { return false; }
void __GeCancelRaisedInterrupts(bool) {}
void __GeWaitCurrentThread(GPUSyncType, SceUID, const char *) {}
bool __GeTriggerWait(GPUSyncType, SceUID) { return false; }

// ---- Display ------------------------------------------------------------
int __DisplayGetFlipCount() { return ppgpu_flip_count(); }
int __DisplayGetVCount() { return ppgpu_flip_count(); }
void __DisplayGetFPS(float *vps, float *fps, float *actual) {
	if (vps) *vps = 60.0f;
	if (fps) *fps = 60.0f;
	if (actual) *actual = 60.0f;
}
bool __DisplayGetFramebuf(PSPPointer<u8> *topaddr, u32 *linesize, GEBufferFormat *fmt, int) {
	u32 addr = 0, stride = 0, format = 0;
	ppgpu_display_framebuffer(&addr, &stride, &format);
	if (topaddr) topaddr->ptr = addr;
	if (linesize) *linesize = stride;
	if (fmt) *fmt = (GEBufferFormat)format;
	return true;
}
bool __DisplayLimitTo30FPS() { return false; }
u64 __DisplayPaceFrameEnd(u64, u64 doneTicks) { return doneTicks; }

// ---- Memory -------------------------------------------------------------
namespace Memory {
u8 *base = nullptr;
u32 g_MemorySize = 0;
u32 g_PSPModel = 0;
u32 g_UserPartitionSize = 0;
int g_depthTranslationIndex = 0;

u8 *GetPointerWriteOrException(const u32 address) {
	return IsValidAddress(address) ? GetPointerWriteUnchecked(address) : nullptr;
}
const u8 *GetPointerOrException(const u32 address) {
	return IsValidAddress(address) ? GetPointerUnchecked(address) : nullptr;
}
void Memset(const u32 address, const u8 value, const u32 length, const char *) {
	if (IsValidRange(address, length)) std::memset(GetPointerWriteUnchecked(address), value, length);
}
}
u32 g_ppgeAtlasFakeSize = 0;

void NotifyMemInfo(MemBlockFlags, uint32_t, uint32_t, const char *, size_t) {}
void NotifyMemInfoCopy(uint32_t, uint32_t, uint32_t, const char *, size_t) {}
size_t FormatMemWriteTagAt(char *buf, size_t sz, const char *, size_t, uint32_t, uint32_t) {
	if (sz) buf[0] = 0;
	return 0;
}
bool MemBlockInfoDetailed() { return false; }

// ---- PPGe / input (unused) ----------------------------------------------
const u8 *PPGeAtlasGetData() { return nullptr; }
void PPGeSetDrawContext(Draw::DrawContext *) {}
namespace KeyMap {
bool InputMappingToPspButton(const InputMapping &, std::vector<int> *) { return false; }
}

// ---- Odds and ends the GPU objects reference -----------------------------
#include "Core/Compatibility.h"
void Compatibility::Clear() {
	flags_ = {};
	vrCompat_ = {};
	activeList_.clear();
	filesLoaded_.clear();
}
bool currentDialogActive = false;
ControlMapper g_controlMapper;
void ControlMapper::ReleaseAll() {}
bool TouchControlConfig::ResetToDefault(std::string_view) { return false; }
std::unique_ptr<ConfigBlock> TouchControlConfig::NewDefault(std::string_view) const { return nullptr; }
bool GestureControlConfig::ResetToDefault(std::string_view) { return false; }
std::unique_ptr<ConfigBlock> GestureControlConfig::NewDefault(std::string_view) const { return nullptr; }
