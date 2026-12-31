#pragma once

// Per-guest-frame timing telemetry for measuring how much faster than real time
// the emulator could run (rollback feasibility study).
//
// Enabled by setting CEMU_TELEMETRY_DIR=<dir>. Writes:
//   <dir>/frames.csv   one row per GX2SwapScanBuffers on the GX2 main core
//   <dir>/summary.log  one line per second of wall time
//   <dir>/shaders.csv  shader invalidation, first-bind, and first-draw events
// Reads <dir>/control every ~250 ms. Recognised lines:
//   hz=<N>   override the emulated vsync rate (0 = stock ~59.94 Hz)
//   mark=<s> label written into subsequent csv rows / summary lines
//
// "Busy" for a PPC core = wall time the host scheduler thread spends running a
// guest thread fiber (i.e. not in the core idle loop). For the GPU thread it is
// wall time minus time spent spinning for new command words / flips / semaphores.

#include <cstdint>

namespace FrameTelemetry
{
	bool Enabled();

	void CoreBusyBegin(int coreIndex);
	void CoreBusyEnd(int coreIndex);

	void GpuWaitBegin();
	void GpuWaitEnd();

	// called from GX2SwapScanBuffers on the GX2 main core
	void OnGuestSwap();

	// >0 when the control file overrides the vsync rate
	int VsyncOverrideHz();

	// monotonic count of GX2SwapScanBuffers frames since boot
	uint64_t CurrentFrame();

	// Shader lifecycle timing log (all no-ops when !Enabled())
	void OnShaderInvalidate(uint32_t vaddr, uint32_t paddr, uint32_t size, uint32_t flags);
	void OnShaderBound(char stage, uint32_t headerVaddr, uint32_t progVaddr, uint32_t progPaddr, uint32_t progSize, const void* progData, bool inDisplayList);
	void OnScanBufferTarget(uint32_t colorBufferPaddr);
	void OnShaderDraw(char stage, uint32_t progPaddr, uint32_t progSize, const void* progData, uint64_t baseHash, uint64_t auxHash, uint32_t indexCount, uint32_t fboColor0Paddr, bool hasDepth, bool skipped, bool occQueryActive);
	void OnDrawOcclusionQuery(bool skipped);
}
