#pragma once

#include <array>
#include <cstdint>
#include <cstddef>

struct PPCInterpreter_t;

namespace PoyoBridge
{
	// True when CEMU_POYO=1 is set in the environment.
	bool IsEnabled();

	// Called from memory_init() when IsEnabled(): reserves the 4 GiB guest space + Poyo side tables below it.
	uint8_t* ReserveGuestMemory();

	// Called from MMU.cpp / coreinit_MemoryMapping.cpp whenever pages inside memory_base are mapped/unmapped.
	void NotifyMemoryMapped(uint32_t address, uint32_t size, bool writable);
	void NotifyMemoryUnmapped(uint32_t address, uint32_t size);

	// Two-level inline dirty tracking (64B line map + 64 KiB chunk map) for CowTracker hot-page narrowing.
	uint8_t* GetDirtyLineMap();
	uint8_t* GetDirtyChunkMap();
	bool IsDirtyTrackingEnabled();
	void MarkDirtyRange(uint32_t address, uint32_t size);
	// Lock-free, signal/VEH-safe check: true when hostPc lies inside Poyo's JIT code arena.
	bool IsHostPcInJit(uintptr_t hostPc) noexcept;

	// Lifecycle (called from PPCRecompiler_init / PPCRecompiler_Shutdown).
	void Init();
	void Shutdown();

	enum class HleHookKind : uint8_t
	{
		Normal = 0,
		Leaf,
		LockMutex,
		UnlockMutex,
		TryLockMutex,
		LockFastMutex,
		UnlockFastMutex,
		TryLockFastMutex,
		WaitSemaphore,
		SignalSemaphore,
		TryWaitSemaphore,
		GetCoreId,
		DCZeroRange,
		GX2Invalidate,
		Gx2Leaf,
		Gx2FloatLeaf,
	};

	// Register a Cemu HLE trampoline at guest PC `codeAddr` for `hleFuncId`.
	// Set kind=Leaf only for pure C leaf HLE functions that never switch fibers, invoke guest callbacks,
	// invalidate code, or touch FPR/FPSCR/GQR/callee-saved registers.
	void RegisterHleTrampoline(uint32_t codeAddr, int32_t hleFuncId, HleHookKind kind = HleHookKind::Normal,
	                           uint16_t skipReserve = 0, uint16_t skipWritten = 0, bool skipZeroR3 = false);

	// Invalidate compiled code in [startAddress, endAddress).
	void InvalidateRange(uint32_t startAddress, uint32_t endAddress);

	// Queue guest function entry PCs for background precompilation.
	void PrecompileFunctions(const uint32_t* pcs, size_t count);

	// Release deferred RPL precompile queue once guest CRT/OSInit has initialized r2/r13 (SDA) and GQR0..7.
	void ReleaseDeferredPrecompile();

	// Per-fiber Poyo State lifetime (owned by coreinit::OSHostThread).
	void* CreateThreadState();
	void DestroyThreadState(void* state);

	// Rollback helpers for snapshotting/restoring Poyo thread states and activations.
	size_t GetThreadStateByteSize();
	void CopyThreadState(void* dstBytes, const void* state);
	void RestoreThreadState(void* state, const void* srcBytes);
	void RebuildActivations(const void* const* states, size_t count);
	void WaitForPrecompile();
	uint64_t GetCompiledCount();

	// Install resim-only guest function skip hooks (called once rollback arms, so boot timing is untouched).
	void InstallResimSkipHooks();
	void LogResimSkipStats();

	// Generic guest PC hook API (used by Smash4Online Layer A/C hooks).
	enum class GuestHookAction : uint8_t
	{
		RunOriginal = 0,
		Return,
		ContinueAt,
		Exit,
	};

	struct GuestHookContext
	{
		uint32_t* gpr = nullptr; // state.gpr[32]
		uint32_t* lr = nullptr;
		uint32_t* pc = nullptr;
		uint32_t coreId = 0;
		void* opaqueState = nullptr;
	};

	using GuestHookFn = GuestHookAction (*)(GuestHookContext& ctx, void* user) noexcept;

	// Verify exact 4-instruction big-endian PPC opcode signature at guest VA.
	bool VerifyGuestSig4(uint32_t va, const std::array<uint32_t, 4>& expectedBe);

	// Register a native C++ hook on a guest PC. Safe before or after Init(); leaf=true uses zero-exit SetLeafHook.
	bool RegisterGuestHook(uint32_t pc, GuestHookFn fn, void* user = nullptr, bool leaf = true);

	// Invoke a nested guest PPC function from inside a non-leaf GuestHookFn (preserves caller LR/PC).
	uint32_t CallGuest(GuestHookContext& ctx, uint32_t pc, uint32_t r3 = 0, uint32_t r4 = 0, uint32_t r5 = 0) noexcept;

	// Execute guest PPC code on `hCPU` until `remainingCycles <= 0` or `instructionPointer == 0` (callback exit).
	// If `threadState` is null, looks up the current fiber's Poyo state (for nested PPCCore_executeCallbackInternal).
	void ExecuteTimeslice(PPCInterpreter_t* hCPU, void* threadState = nullptr);
}
