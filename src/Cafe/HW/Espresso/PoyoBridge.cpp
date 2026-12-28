#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/EspressoISA.h"
#include "Cafe/HW/Espresso/DragoonEngine.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/gx2/GX2_Command.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/LaunchSettings.h"

#include "poyo/engine.h"
#include "poyo/state.h"
#include "mem/guest_memory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace coreinit
{
	void __OSThreadSwitchToNext();
}

namespace PoyoBridge
{
	namespace
	{
		struct TrampolineEntry
		{
			uint32_t addr;
			int32_t id;
			HleHookKind kind;
			uint16_t skipReserve;
			uint16_t skipWritten;
			bool skipZeroR3;
		};

		// Set by fast leaf hooks when hitting a rare slow path that may switch fibers
		// (e.g. contended mutex, waiter wakeup, or non-rollback command buffer full).
		// Consumed immediately by ExecuteTimeslice / CallGuest on ExitKind::HookExit.
#if BOOST_OS_WINDOWS
		DWORD GetDeferredHleTlsSlot() noexcept
		{
			static const DWORD s_slot = ::TlsAlloc();
			return s_slot;
		}

		TLS_WORKAROUND_NOINLINE int32_t GetDeferredHleFuncId() noexcept
		{
			// Stored biased by +1 so default zero-initialized TLS reads as -1.
			return static_cast<int32_t>(reinterpret_cast<intptr_t>(::TlsGetValue(GetDeferredHleTlsSlot()))) - 1;
		}

		TLS_WORKAROUND_NOINLINE void SetDeferredHleFuncId(int32_t id) noexcept
		{
			::TlsSetValue(GetDeferredHleTlsSlot(), reinterpret_cast<void*>(static_cast<intptr_t>(id) + 1));
		}
#else
		thread_local int32_t t_deferredHleFuncId = -1;

		TLS_WORKAROUND_NOINLINE int32_t GetDeferredHleFuncId() noexcept { return t_deferredHleFuncId; }
		TLS_WORKAROUND_NOINLINE void SetDeferredHleFuncId(int32_t id) noexcept { t_deferredHleFuncId = id; }
#endif

		constexpr uintptr_t PackGx2User(int32_t hleFuncId, uint16_t skipReserve, uint16_t skipWritten, bool skipZeroR3) noexcept
		{
			return static_cast<uintptr_t>(static_cast<uint32_t>(hleFuncId) & 0xFFFFu)
				| (static_cast<uintptr_t>(skipReserve & 0xFFu) << 16)
				| (static_cast<uintptr_t>(skipWritten & 0xFFu) << 24)
				| (static_cast<uintptr_t>(skipZeroR3 ? 1u : 0u) << 32);
		}

		std::unique_ptr<poyo::GuestMemory> g_memory;
		std::unique_ptr<poyo::Engine> g_engine;
		bool g_isDragoon = false;

		std::mutex g_trampolineMtx;
		std::vector<TrampolineEntry> g_trampolines;

		std::mutex g_precompileMtx;
		std::vector<uint32_t> g_deferredPrecompilePcs;
		bool g_precompileReleased = false;

		// Packed little-endian 4-byte representations of CR fields (byte 0=LT, 1=GT, 2=EQ, 3=SO).
		constexpr uint32_t kCrNibbleToBytes[16] = {
			0x00000000u, 0x01000000u, 0x00010000u, 0x01010000u,
			0x00000100u, 0x01000100u, 0x00010100u, 0x01010100u,
			0x00000001u, 0x01000001u, 0x00010001u, 0x01010001u,
			0x00000101u, 0x01000101u, 0x00010101u, 0x01010101u,
		};

		FORCE_INLINE void SyncCrHcpuToPoyo(const PPCInterpreter_t* hCPU, poyo::State& s) noexcept
		{
			for (uint32_t i = 0; i < 8; ++i)
			{
				uint32_t w;
				std::memcpy(&w, &hCPU->cr[i * 4], 4);
				const uint32_t nibble =
					((w & 1u) << 3) | ((w >> 6) & 4u) | ((w >> 15) & 2u) | ((w >> 24) & 1u);
				s.cr[i] = poyo::MakeCrField(nibble);
			}
		}

		// Which bits above summary overflow tell it from the sign of a comparison. Poyo reads the bit alone, Dragoon also looks
		// at the one above.
		uint64_t g_crSummaryMask = 1;

		FORCE_INLINE uint32_t CrNibble(int64_t field) noexcept
		{
			const uint64_t summary = (static_cast<uint64_t>(field) >> 59) & g_crSummaryMask;
			return (poyo::GetCrField(field) & 0xEu) | (summary == 1 ? 1u : 0u);
		}

		FORCE_INLINE void SyncCrPoyoToHcpu(const poyo::State& s, PPCInterpreter_t* hCPU) noexcept
		{
			for (uint32_t i = 0; i < 8; ++i)
			{
				const uint32_t nibble = CrNibble(s.cr[i]);
				std::memcpy(&hCPU->cr[i * 4], &kCrNibbleToBytes[nibble], 4);
			}
		}

		FORCE_INLINE void SyncHcpuToPoyo(const PPCInterpreter_t* hCPU, poyo::State& s) noexcept
		{
			std::memcpy(s.gpr, hCPU->gpr, sizeof(s.gpr));
			SyncCrHcpuToPoyo(hCPU, s);
			s.lr = hCPU->spr.LR;
			s.ctr = hCPU->spr.CTR;
			s.pc = hCPU->instructionPointer;
			s.xerCa = hCPU->xer_ca & 1u;
			s.xerSoOv = (hCPU->xer_so ? poyo::kXerSo : 0u) | (hCPU->xer_ov ? poyo::kXerOv : 0u);
			s.xerByteCount = static_cast<uint8_t>(hCPU->spr.XER & 0x7Fu);
			s.xerCmpByte = static_cast<uint8_t>((hCPU->spr.XER >> 8) & 0xFFu);
			s.fpscr = hCPU->fpscr;
			s.msr = hCPU->sprExtended.msr;
			std::memcpy(s.gqr, hCPU->spr.UGQR, sizeof(s.gqr));
			s.reserveAddress = hCPU->reservedMemAddr;
			s.reserve = hCPU->reservedMemAddr != 0 ? 1u : 0u;
			s.reserveValue = hCPU->reservedMemValue;
			std::memcpy(s.fpr, hCPU->fpr, sizeof(s.fpr));
			s.srr0 = hCPU->sprExtended.srr0;
			s.srr1 = hCPU->sprExtended.srr1;
			s.remainingCycles = hCPU->remainingCycles;
			s.skippedCycles = hCPU->skippedCycles;
			s.spr[poyo::spr::kUpir] = hCPU->spr.UPIR;
			s.spr[poyo::spr::kPvr] = 0x70010101u;
		}

		FORCE_INLINE void SyncPoyoToHcpu(const poyo::State& s, PPCInterpreter_t* hCPU) noexcept
		{
			std::memcpy(hCPU->gpr, s.gpr, sizeof(hCPU->gpr));
			SyncCrPoyoToHcpu(s, hCPU);
			hCPU->spr.LR = s.lr;
			hCPU->spr.CTR = s.ctr;
			hCPU->instructionPointer = s.pc;
			hCPU->xer_ca = s.xerCa & 1u;
			hCPU->xer_so = (s.xerSoOv & poyo::kXerSo) != 0 ? 1u : 0u;
			hCPU->xer_ov = (s.xerSoOv & poyo::kXerOv) != 0 ? 1u : 0u;
			hCPU->spr.XER = poyo::GetXer(s);
			hCPU->fpscr = s.fpscr;
			hCPU->sprExtended.msr = s.msr;
			std::memcpy(hCPU->spr.UGQR, s.gqr, sizeof(hCPU->spr.UGQR));
			hCPU->reservedMemAddr = s.reserve ? s.reserveAddress : 0u;
			hCPU->reservedMemValue = s.reserve ? s.reserveValue : 0u;
			std::memcpy(hCPU->fpr, s.fpr, sizeof(hCPU->fpr));
			hCPU->sprExtended.srr0 = s.srr0;
			hCPU->sprExtended.srr1 = s.srr1;
			hCPU->remainingCycles = s.remainingCycles;
			hCPU->skippedCycles = s.skippedCycles;
		}

		bool DragoonFetch(uint32_t pc, uint32_t& word) noexcept
		{
			if (!memory_isAddressRangeAccessible(pc, 4))
				return false;
			word = memory_readU32(pc);
			return true;
		}

		void DragoonInterpret(poyo::State& state) noexcept
		{
			PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			SyncPoyoToHcpu(state, hCPU);
			PPCInterpreterSlim_executeInstruction(hCPU);
			hCPU->remainingCycles--;
			SyncHcpuToPoyo(hCPU, state);
		}

		void DragoonQuantization(uint32_t gqr[8]) noexcept
		{
			const PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			std::memset(gqr, 0, 8 * sizeof(uint32_t));
			if (hCPU)
				std::memcpy(gqr, hCPU->spr.UGQR, 8 * sizeof(uint32_t));
		}

		uint64_t CemuTimebase(void*) noexcept
		{
			return PPCInterpreter_GetMFTB();
		}

		bool CemuQuantumYieldInPlace(poyo::State& state, void*) noexcept
		{
			PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			if (!hCPU || !hCPU->poyoAllowQuantumYield)
				return false;
			SyncPoyoToHcpu(state, hCPU);
			if (hCPU->instructionPointer == 0)
				return false;
			// Match __OSFiberThreadEntry's exact quantum-expiry reschedule while keeping Poyo's host return stack intact.
			hCPU->reservedMemAddr = 0;
			hCPU->reservedMemValue = 0;
			__OSLockScheduler();
			coreinit::__OSThreadSwitchToNext();
			__OSUnlockScheduler();
			hCPU = PPCInterpreter_getCurrentInstance();
			if (!hCPU || hCPU->remainingCycles <= 0 || hCPU->instructionPointer == 0)
				return false;
			SyncHcpuToPoyo(hCPU, state);
			return true;
		}

		FORCE_INLINE void InvokeHle(PPCInterpreter_t* hCPU, int32_t hleFuncId) noexcept
		{
			if (hleFuncId == 0xFFD0) [[unlikely]]
			{
				hCPU->remainingCycles -= 500;
				hCPU->gpr[3] = 0;
				PPCInterpreter_nextInstruction(hCPU);
				return;
			}
			HLECALL fn = PPCInterpreter_getHLECall(hleFuncId);
			if (fn) [[likely]]
			{
				fn(hCPU);
			}
			else
			{
				cemuLog_log(LogType::Force, "[Poyo] Missing HLE function id 0x{:x} at PC 0x{:08x}", (uint32_t)hleFuncId, hCPU->instructionPointer);
				hCPU->gpr[3] = 0;
				hCPU->instructionPointer = hCPU->spr.LR;
			}
		}

		struct ResimSkipSlot
		{
			uint32_t pc = 0;
			bool zeroR3 = false;
			uint64_t normalHits = 0;
			uint64_t skipHits = 0;
		};
		ResimSkipSlot g_resimSkipSlots[64]{};
		uint32_t g_resimSkipCount = 0;

		poyo::HookResult ResimSkipGuestHook(poyo::State& state, void* user) noexcept
		{
			auto* slot = reinterpret_cast<ResimSkipSlot*>(user);
			if (!Rollback::IsResimulating())
			{
				slot->normalHits++;
				return poyo::HookResult::RunOriginal;
			}
			slot->skipHits++;
			if (slot->zeroR3)
				state.gpr[3] = 0;
			return poyo::HookResult::Return;
		}

		bool RegisterResimSkipPc(uint32_t pc, bool zeroR3)
		{
			if (!g_engine || pc == 0 || g_resimSkipCount >= 64)
				return false;
			for (uint32_t i = 0; i < g_resimSkipCount; ++i)
			{
				if (g_resimSkipSlots[i].pc == pc)
					return false;
			}
			ResimSkipSlot& slot = g_resimSkipSlots[g_resimSkipCount++];
			slot.pc = pc;
			slot.zeroR3 = zeroR3;
			slot.normalHits = 0;
			slot.skipHits = 0;
			g_engine->SetLeafHook(pc, &ResimSkipGuestHook, &slot);
			return true;
		}

		struct GenericGuestHookSlot
		{
			uint32_t pc = 0;
			GuestHookFn fn = nullptr;
			void* user = nullptr;
			bool leaf = true;
		};
		GenericGuestHookSlot g_guestHooks[128]{};
		uint32_t g_guestHookCount = 0;

		poyo::HookResult GenericGuestHookThunk(poyo::State& state, void* user) noexcept
		{
			auto* slot = reinterpret_cast<GenericGuestHookSlot*>(user);
			GuestHookContext ctx{};
			ctx.gpr = state.gpr;
			ctx.lr = &state.lr;
			ctx.pc = &state.pc;
			ctx.coreId = state.spr[poyo::spr::kUpir];
			ctx.opaqueState = &state;
			const GuestHookAction action = slot->fn(ctx, slot->user);
			switch (action)
			{
			case GuestHookAction::Return:
				return poyo::HookResult::Return;
			case GuestHookAction::ContinueAt:
				return poyo::HookResult::ContinueAt;
			case GuestHookAction::Exit:
				return poyo::HookResult::Exit;
			case GuestHookAction::RunOriginal:
			default:
				return poyo::HookResult::RunOriginal;
			}
		}

		void InstallGenericGuestHookOnEngine(GenericGuestHookSlot& slot) noexcept
		{
			if (!g_engine || slot.pc == 0 || !slot.fn)
				return;
			if (slot.leaf)
				g_engine->SetLeafHook(slot.pc, &GenericGuestHookThunk, &slot);
			else
				g_engine->SetHook(slot.pc, &GenericGuestHookThunk, &slot);
		}

		// General HLE hook forward declaration (defined below)
		poyo::HookResult HleHookThunk(poyo::State& state, void* user) noexcept;

		// Fast path for pure-C leaf HLE exports that never switch fibers, invoke guest callbacks,
		// invalidate code, or touch FPR/FPSCR/GQR/callee-saved GPRs.
		poyo::HookResult HleLeafHookThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			std::memcpy(hCPU->gpr, state.gpr, 14 * sizeof(uint32_t));
			hCPU->spr.LR = state.lr;
			hCPU->instructionPointer = state.pc;
			hCPU->remainingCycles = state.remainingCycles;

			InvokeHle(hCPU, hleFuncId);

			std::memcpy(state.gpr, hCPU->gpr, 14 * sizeof(uint32_t));
			state.lr = hCPU->spr.LR;
			state.remainingCycles = hCPU->remainingCycles;
			if (hCPU->instructionPointer == hCPU->spr.LR && hCPU->remainingCycles > 0 && hCPU->instructionPointer != 0) [[likely]]
				return poyo::HookResult::Return;
			if (hCPU->instructionPointer == 0 || hCPU->remainingCycles <= 0)
			{
				state.pc = hCPU->instructionPointer;
				return poyo::HookResult::Exit;
			}
			state.pc = hCPU->instructionPointer;
			return poyo::HookResult::ContinueAt;
		}

		// Direct leaf fast path for uncontended coreinit.OSLockMutex.
		// Bails cleanly via t_deferredHleFuncId on contended lock or pending thread cancel.
		poyo::HookResult HleLockMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* mutex = reinterpret_cast<coreinit::OSMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			__OSLockScheduler();
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			if (currentThread->requestFlags == OSThread_t::REQUEST_FLAG_CANCEL) [[unlikely]]
			{
				__OSUnlockScheduler();
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			if (mutex->owner == nullptr) [[likely]]
			{
				mutex->owner = currentThread;
				mutex->lockCount = 1;
				currentThread->mutexQueue.addMutex(mutex);
				__OSUnlockScheduler();
				return poyo::HookResult::Return;
			}
			if (mutex->owner == currentThread)
			{
				mutex->lockCount = mutex->lockCount + 1;
				__OSUnlockScheduler();
				return poyo::HookResult::Return;
			}
			__OSUnlockScheduler();
			SetDeferredHleFuncId(hleFuncId);
			return poyo::HookResult::Exit;
		}

		// Direct leaf fast path for uncontended coreinit.OSUnlockMutex.
		// Bails cleanly via t_deferredHleFuncId when waking waiting threads or on ownership error.
		poyo::HookResult HleUnlockMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* mutex = reinterpret_cast<coreinit::OSMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			__OSLockScheduler();
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			const sint32 lockCount = mutex->lockCount;
			if (lockCount <= 0 || mutex->owner != currentThread) [[unlikely]]
			{
				__OSUnlockScheduler();
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			if (lockCount == 1) [[likely]]
			{
				if (!mutex->threadQueue.isEmpty()) [[unlikely]]
				{
					__OSUnlockScheduler();
					SetDeferredHleFuncId(hleFuncId);
					return poyo::HookResult::Exit;
				}
				mutex->lockCount = 0;
				currentThread->mutexQueue.removeMutex(mutex);
				mutex->owner = nullptr;
				__OSUnlockScheduler();
				return poyo::HookResult::Return;
			}
			mutex->lockCount = lockCount - 1;
			__OSUnlockScheduler();
			return poyo::HookResult::Return;
		}

		// Direct leaf fast path for coreinit.OSTryLockMutex.
		poyo::HookResult HleTryLockMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* mutex = reinterpret_cast<coreinit::OSMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			__OSLockScheduler();
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			if (currentThread->requestFlags == OSThread_t::REQUEST_FLAG_CANCEL) [[unlikely]]
			{
				__OSUnlockScheduler();
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			uint32_t acquired = 1;
			if (mutex->owner == nullptr) [[likely]]
			{
				mutex->owner = currentThread;
				mutex->lockCount = 1;
				currentThread->mutexQueue.addMutex(mutex);
			}
			else if (mutex->owner == currentThread)
			{
				mutex->lockCount = mutex->lockCount + 1;
			}
			else
			{
				acquired = 0;
			}
			__OSUnlockScheduler();
			state.gpr[3] = acquired;
			return poyo::HookResult::Return;
		}

		// Direct leaf fast path for uncontended coreinit.OSFastMutex_Lock (single-core deterministic mode).
		poyo::HookResult HleLockFastMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0 || !coreinit::g_singleThreadSchedulerBypass || !coreinit::IsCurrentThreadSingleCoreSched()) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* fm = reinterpret_cast<coreinit::OSFastMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			if (fm->owner == nullptr) [[likely]]
			{
				fm->owner = currentThread;
				fm->lockCount = 1;
				return poyo::HookResult::Return;
			}
			if (fm->owner == currentThread)
			{
				fm->lockCount = fm->lockCount + 1;
				return poyo::HookResult::Return;
			}
			SetDeferredHleFuncId(hleFuncId);
			return poyo::HookResult::Exit;
		}

		// Direct leaf fast path for uncontended coreinit.OSFastMutex_Unlock (single-core deterministic mode).
		poyo::HookResult HleUnlockFastMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0 || !coreinit::g_singleThreadSchedulerBypass || !coreinit::IsCurrentThreadSingleCoreSched()) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* fm = reinterpret_cast<coreinit::OSFastMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			if (fm->owner != currentThread) [[unlikely]]
				return poyo::HookResult::Return;
			const sint32 nextCount = static_cast<sint32>(fm->lockCount) - 1;
			if (nextCount == 0) [[likely]]
			{
				if (!fm->threadQueueSmall.isEmpty()) [[unlikely]]
				{
					SetDeferredHleFuncId(hleFuncId);
					return poyo::HookResult::Exit;
				}
				fm->lockCount = 0;
				fm->owner = nullptr;
				return poyo::HookResult::Return;
			}
			fm->lockCount = nextCount;
			return poyo::HookResult::Return;
		}

		// Direct leaf fast path for coreinit.OSFastMutex_TryLock (single-core deterministic mode).
		poyo::HookResult HleTryLockFastMutexLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t mutexMptr = state.gpr[3];
			if (mutexMptr == 0 || !coreinit::g_singleThreadSchedulerBypass || !coreinit::IsCurrentThreadSingleCoreSched()) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* fm = reinterpret_cast<coreinit::OSFastMutex*>(memory_getPointerFromVirtualOffset(mutexMptr));
			OSThread_t* currentThread = coreinit::OSGetCurrentThread();
			if (fm->owner == nullptr) [[likely]]
			{
				fm->owner = currentThread;
				fm->lockCount = 1;
				state.gpr[3] = 1;
			}
			else if (fm->owner == currentThread)
			{
				fm->lockCount = fm->lockCount + 1;
				state.gpr[3] = 1;
			}
			else
			{
				state.gpr[3] = 0;
			}
			return poyo::HookResult::Return;
		}

		// Direct leaf fast path for uncontended coreinit.OSWaitSemaphore.
		poyo::HookResult HleWaitSemaphoreLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t semMptr = state.gpr[3];
			if (semMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* sem = reinterpret_cast<coreinit::OSSemaphore*>(memory_getPointerFromVirtualOffset(semMptr));
			__OSLockScheduler();
			const sint32 prevCount = sem->count;
			if (prevCount > 0) [[likely]]
			{
				sem->count = prevCount - 1;
				__OSUnlockScheduler();
				state.gpr[3] = static_cast<uint32_t>(prevCount);
				return poyo::HookResult::Return;
			}
			__OSUnlockScheduler();
			SetDeferredHleFuncId(hleFuncId);
			return poyo::HookResult::Exit;
		}

		// Direct leaf fast path for uncontended coreinit.OSSignalSemaphore.
		poyo::HookResult HleSignalSemaphoreLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t semMptr = state.gpr[3];
			if (semMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* sem = reinterpret_cast<coreinit::OSSemaphore*>(memory_getPointerFromVirtualOffset(semMptr));
			__OSLockScheduler();
			if (!sem->threadQueue.isEmpty()) [[unlikely]]
			{
				__OSUnlockScheduler();
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			const sint32 prevCount = sem->count;
			sem->count = prevCount + 1;
			__OSUnlockScheduler();
			state.gpr[3] = static_cast<uint32_t>(prevCount);
			return poyo::HookResult::Return;
		}

		// Direct leaf fast path for coreinit.OSTryWaitSemaphore.
		poyo::HookResult HleTryWaitSemaphoreLeafThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			const uint32_t semMptr = state.gpr[3];
			if (semMptr == 0) [[unlikely]]
			{
				SetDeferredHleFuncId(hleFuncId);
				return poyo::HookResult::Exit;
			}
			auto* sem = reinterpret_cast<coreinit::OSSemaphore*>(memory_getPointerFromVirtualOffset(semMptr));
			__OSLockScheduler();
			const sint32 prevCount = sem->count;
			if (prevCount > 0)
				sem->count = prevCount - 1;
			__OSUnlockScheduler();
			state.gpr[3] = static_cast<uint32_t>(prevCount);
			return poyo::HookResult::Return;
		}

		// Direct zero-copy leaf fast path for coreinit.OSGetCoreId.
		poyo::HookResult HleGetCoreIdLeafThunk(poyo::State& state, void*) noexcept
		{
			state.gpr[3] = state.spr[poyo::spr::kUpir];
			return poyo::HookResult::Return;
		}

		// Direct zero-copy leaf fast path for coreinit.DCZeroRange.
		poyo::HookResult HleDCZeroRangeLeafThunk(poyo::State& state, void*) noexcept
		{
			const uint32_t addr = state.gpr[3];
			const uint32_t size = state.gpr[4];
			const uint32_t alignedAddr = addr & ~31u;
			const uint32_t cachelineOffset = addr & 31u;
			const uint32_t blocks = (cachelineOffset + size + 31u) / 32u;
			if (blocks > 0)
			{
				const uint32_t byteCount = blocks * 32u;
				std::memset(memory_getPointerFromVirtualOffset(alignedAddr), 0, byteCount);
				LatteBufferCache_notifyDCFlush(alignedAddr, byteCount);
			}
			return poyo::HookResult::Return;
		}

		// Fast leaf hook for integer-arg GX2 commands with optional zero-copy resim PM4 skip.
		template <bool CopyFloatArgs>
		poyo::HookResult HleGx2LeafHookThunk(poyo::State& state, void* user) noexcept
		{
			const uintptr_t packed = reinterpret_cast<uintptr_t>(user);
			const int32_t hleFuncId = static_cast<int32_t>(packed & 0xFFFFu);
			const uint32_t skipReserve = static_cast<uint32_t>((packed >> 16) & 0xFFu);
			const uint32_t skipWritten = static_cast<uint32_t>((packed >> 24) & 0xFFu);
			const bool skipZeroR3 = ((packed >> 32) & 1u) != 0;

			if (skipWritten != 0 && Rollback::IsResimulating())
			{
				const uint32_t coreIndex = state.spr[poyo::spr::kUpir];
				auto& cb = GX2::s_perCoreCBState[coreIndex];
				if (!cb.isDisplayList) [[likely]]
				{
					if (cb.currentWritePtr != nullptr) [[likely]]
					{
						const uint32_t writeDistance = static_cast<uint32_t>(cb.currentWritePtr - cb.bufferPtr);
						if (writeDistance + skipReserve > cb.bufferSizeInU32s) [[unlikely]]
							GX2::GX2Command_Flush(skipReserve, true);
						cb.currentWritePtr += skipWritten;
					}
					if (skipZeroR3)
						state.gpr[3] = 0;
					return poyo::HookResult::Return;
				}
			}

			// In non-rollback mode, GX2ReserveCmdSpace may wait on an OSEvent (fiber switch)
			// if the command buffer is nearly full; bail cleanly to the full HLE path in that rare case.
			if (!Rollback::IsActive())
			{
				const uint32_t coreIndex = state.spr[poyo::spr::kUpir];
				if (!GX2::HasCmdBufferSpaceForLeaf(coreIndex, 256)) [[unlikely]]
				{
					SetDeferredHleFuncId(hleFuncId);
					return poyo::HookResult::Exit;
				}
			}

			PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			std::memcpy(hCPU->gpr, state.gpr, 14 * sizeof(uint32_t));
			if constexpr (CopyFloatArgs)
				std::memcpy(&hCPU->fpr[1], &state.fpr[1], 6 * sizeof(state.fpr[0]));
			hCPU->spr.LR = state.lr;
			hCPU->instructionPointer = state.pc;
			hCPU->remainingCycles = state.remainingCycles;

			InvokeHle(hCPU, hleFuncId);

			std::memcpy(state.gpr, hCPU->gpr, 14 * sizeof(uint32_t));
			state.lr = hCPU->spr.LR;
			state.remainingCycles = hCPU->remainingCycles;
			if (hCPU->instructionPointer == hCPU->spr.LR && hCPU->remainingCycles > 0 && hCPU->instructionPointer != 0) [[likely]]
				return poyo::HookResult::Return;
			if (hCPU->instructionPointer == 0 || hCPU->remainingCycles <= 0)
			{
				state.pc = hCPU->instructionPointer;
				return poyo::HookResult::Exit;
			}
			state.pc = hCPU->instructionPointer;
			return poyo::HookResult::ContinueAt;
		}

		// Direct zero-copy leaf fast path for gx2.GX2Invalidate during rollback resimulation.
		poyo::HookResult HleGX2InvalidateLeafThunk(poyo::State& state, void* user) noexcept
		{
			if (Rollback::IsResimulating())
			{
				const uint32_t coreIndex = state.spr[poyo::spr::kUpir];
				auto& cb = GX2::s_perCoreCBState[coreIndex];
				if (!cb.isDisplayList) [[likely]]
				{
					const uint32_t flags = state.gpr[3];
					if (flags & 0x40u) // GX2InvalidationFlag::CPU
						LatteBufferCache_notifyDCFlush(state.gpr[4], state.gpr[5]);
					if (flags & 0x1BFu) // Any GPU invalidation flag -> 5-word IT_SURFACE_SYNC
					{
						if (cb.currentWritePtr != nullptr) [[likely]]
						{
							const uint32_t writeDistance = static_cast<uint32_t>(cb.currentWritePtr - cb.bufferPtr);
							if (writeDistance + 5u > cb.bufferSizeInU32s) [[unlikely]]
								GX2::GX2Command_Flush(5u, true);
							cb.currentWritePtr += 5u;
						}
					}
					return poyo::HookResult::Return;
				}
			}
			return HleGx2LeafHookThunk<false>(state, user);
		}

		void InstallTrampolineOnEngine(const TrampolineEntry& t) noexcept
		{
			if (!g_engine)
				return;
			void* idPtr = reinterpret_cast<void*>(static_cast<intptr_t>(t.id));
			switch (t.kind)
			{
			case HleHookKind::Leaf:
				g_engine->SetLeafHook(t.addr, &HleLeafHookThunk, idPtr);
				break;
			case HleHookKind::LockMutex:
				g_engine->SetLeafHook(t.addr, &HleLockMutexLeafThunk, idPtr);
				break;
			case HleHookKind::UnlockMutex:
				g_engine->SetLeafHook(t.addr, &HleUnlockMutexLeafThunk, idPtr);
				break;
			case HleHookKind::TryLockMutex:
				g_engine->SetLeafHook(t.addr, &HleTryLockMutexLeafThunk, idPtr);
				break;
			case HleHookKind::LockFastMutex:
				g_engine->SetLeafHook(t.addr, &HleLockFastMutexLeafThunk, idPtr);
				break;
			case HleHookKind::UnlockFastMutex:
				g_engine->SetLeafHook(t.addr, &HleUnlockFastMutexLeafThunk, idPtr);
				break;
			case HleHookKind::TryLockFastMutex:
				g_engine->SetLeafHook(t.addr, &HleTryLockFastMutexLeafThunk, idPtr);
				break;
			case HleHookKind::WaitSemaphore:
				g_engine->SetLeafHook(t.addr, &HleWaitSemaphoreLeafThunk, idPtr);
				break;
			case HleHookKind::SignalSemaphore:
				g_engine->SetLeafHook(t.addr, &HleSignalSemaphoreLeafThunk, idPtr);
				break;
			case HleHookKind::TryWaitSemaphore:
				g_engine->SetLeafHook(t.addr, &HleTryWaitSemaphoreLeafThunk, idPtr);
				break;
			case HleHookKind::GetCoreId:
				g_engine->SetLeafHook(t.addr, &HleGetCoreIdLeafThunk, nullptr);
				break;
			case HleHookKind::DCZeroRange:
				g_engine->SetLeafHook(t.addr, &HleDCZeroRangeLeafThunk, nullptr);
				break;
			case HleHookKind::GX2Invalidate:
				g_engine->SetLeafHook(t.addr, &HleGX2InvalidateLeafThunk,
					reinterpret_cast<void*>(PackGx2User(t.id, 0, 0, false)));
				break;
			case HleHookKind::Gx2Leaf:
				g_engine->SetLeafHook(t.addr, &HleGx2LeafHookThunk<false>,
					reinterpret_cast<void*>(PackGx2User(t.id, t.skipReserve, t.skipWritten, t.skipZeroR3)));
				break;
			case HleHookKind::Gx2FloatLeaf:
				g_engine->SetLeafHook(t.addr, &HleGx2LeafHookThunk<true>,
					reinterpret_cast<void*>(PackGx2User(t.id, t.skipReserve, t.skipWritten, t.skipZeroR3)));
				break;
			case HleHookKind::Normal:
			default:
				g_engine->SetHook(t.addr, &HleHookThunk, idPtr);
				break;
			}
		}

		// General HLE hook for functions that may switch fibers, invoke guest callbacks, or touch FPR/CR/GQR.
		poyo::HookResult HleHookThunk(poyo::State& state, void* user) noexcept
		{
			const int32_t hleFuncId = static_cast<int32_t>(reinterpret_cast<intptr_t>(user));
			PPCInterpreter_t* origHcpu = PPCInterpreter_getCurrentInstance();
			SyncPoyoToHcpu(state, origHcpu);
			InvokeHle(origHcpu, hleFuncId);
			PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
			if (hCPU == origHcpu) [[likely]]
			{
				std::memcpy(state.gpr, hCPU->gpr, sizeof(state.gpr));
				SyncCrHcpuToPoyo(hCPU, state);
				state.lr = hCPU->spr.LR;
				state.ctr = hCPU->spr.CTR;
				state.pc = hCPU->instructionPointer;
				state.xerCa = hCPU->xer_ca & 1u;
				state.xerSoOv = (hCPU->xer_so ? poyo::kXerSo : 0u) | (hCPU->xer_ov ? poyo::kXerOv : 0u);
				state.fpscr = hCPU->fpscr;
				std::memcpy(state.fpr, hCPU->fpr, 14 * sizeof(state.fpr[0]));
				state.remainingCycles = hCPU->remainingCycles;
				state.skippedCycles = hCPU->skippedCycles;
			}
			else
			{
				SyncHcpuToPoyo(hCPU, state);
			}
			if (hCPU->instructionPointer == 0)
				return poyo::HookResult::Exit;
			if (hCPU->remainingCycles <= 0)
			{
				if (!hCPU->poyoAllowQuantumYield)
					return poyo::HookResult::Exit;
				hCPU->reservedMemAddr = 0;
				hCPU->reservedMemValue = 0;
				__OSLockScheduler();
				coreinit::__OSThreadSwitchToNext();
				__OSUnlockScheduler();
				hCPU = PPCInterpreter_getCurrentInstance();
				if (!hCPU || hCPU->remainingCycles <= 0 || hCPU->instructionPointer == 0)
					return poyo::HookResult::Exit;
				SyncHcpuToPoyo(hCPU, state);
			}
			if (hCPU->instructionPointer == hCPU->spr.LR)
				return poyo::HookResult::Return;
			state.pc = hCPU->instructionPointer;
			return poyo::HookResult::ContinueAt;
		}
	}

	bool IsEnabled()
	{
		static const bool enabled = [] {
			const char* v = std::getenv("CEMU_POYO");
			if (v && v[0] != '\0')
				return v[0] != '0';
			// Automatically engage Poyo JIT whenever BrawlOnline rollback/room netplay is launched via CLI/env.
			if (LaunchSettings::HasBrawlOnlineRollbackMode())
				return true;
			const char* gp = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
			if (gp && gp[0] && gp[0] != '0')
				return true;
			const char* gpt = std::getenv("CEMU_SMASH4_GP_TEST");
			if (gpt && gpt[0] && gpt[0] != '0')
				return true;
			const char* netPeer = std::getenv("CEMU_NET_PEER");
			return netPeer && netPeer[0] != '\0';
		}();
		return enabled;
	}

	uint8_t* ReserveGuestMemory()
	{
		if (!g_memory)
		{
			std::string err;
			poyo::GuestMemory::Options options;
#if BOOST_OS_WINDOWS
			options.reserveGuestWindowForEmbedder = true;
#endif
			g_memory = poyo::GuestMemory::Create(options, &err);
			if (!g_memory)
			{
				cemuLog_log(LogType::Force, "[Poyo] GuestMemory::Create failed: {}", err);
				return nullptr;
			}
			cemuLog_log(LogType::Force, "[Poyo] Reserved 4 GiB Wii U guest space + side tables at base {:p}", (void*)g_memory->base());
		}
		return g_memory->base();
	}

	void NotifyMemoryMapped(uint32_t address, uint32_t size, bool writable)
	{
		if (g_memory)
			g_memory->NotifyRegionMapped(address, size, writable);
	}

	void NotifyMemoryUnmapped(uint32_t address, uint32_t size)
	{
		if (g_memory)
			g_memory->NotifyRegionUnmapped(address, size);
	}

	void Init()
	{
		if (!IsEnabled())
			return;
		if (g_engine)
			return;
		if (!g_memory)
		{
			cemuLog_log(LogType::Force, "[Poyo] Init called before ReserveGuestMemory!");
			return;
		}
		const char* dirtyEnv = std::getenv("CEMU_POYO_DIRTY");
		const bool trackDirty = dirtyEnv && dirtyEnv[0] != '\0' && dirtyEnv[0] != '0';
		poyo::EngineOptions opt;
		opt.externalMemory = g_memory.get();
		opt.codeBytes = 512ull << 20;
		opt.dataBytes = 64ull << 20;
		opt.enableQuantum = true;
		opt.directStores = !trackDirty;
		opt.precompileTruncatedExits = true;
		{
			const uint32_t hw = std::thread::hardware_concurrency();
			uint32_t ct = std::clamp(hw / 2u, 4u, 8u);
			if (const char* envCt = std::getenv("CEMU_POYO_COMPILE_THREADS"); envCt && *envCt)
				ct = std::clamp(static_cast<uint32_t>(std::strtoul(envCt, nullptr, 10)), 1u, 16u);
			opt.compileThreads = ct;
		}
		std::string err;
		const char* dragoonEnv = std::getenv("CEMU_DRAGOON");
		if (!dragoonEnv || dragoonEnv[0] != '0')
		{
			g_isDragoon = true;
			g_crSummaryMask = 3;
			g_engine = DragoonEngine::Create(*g_memory, opt.codeBytes, opt.compileThreads,
				{&DragoonFetch, &DragoonInterpret, &DragoonQuantization});
			cemuLog_log(LogType::Force, "[Dragoon] Runs the guest's code. CEMU_DRAGOON=0 has Poyo do so");
		}
		else
		{
			g_engine = poyo::Engine::Create(opt, &err);
		}
		if (!g_engine)
		{
			cemuLog_log(LogType::Force, "[Poyo] Engine::Create failed: {}", err);
			return;
		}
		g_engine->SetTimebase(&CemuTimebase, nullptr);
		g_engine->SetQuantumHandler(&CemuQuantumYieldInPlace, nullptr);

		// Replay any HLE trampolines & generic guest hooks registered before Engine::Create.
		std::lock_guard lock(g_trampolineMtx);
		for (const auto& t : g_trampolines)
			InstallTrampolineOnEngine(t);
		for (uint32_t i = 0; i < g_guestHookCount; ++i)
			InstallGenericGuestHookOnEngine(g_guestHooks[i]);
		cemuLog_log(LogType::Force, "[Poyo] Espresso JIT engine initialized (directStores={}, {} early HLE hooks, {} guest hooks registered)",
			opt.directStores, g_trampolines.size(), g_guestHookCount);
	}

	void InstallResimSkipHooks()
	{
		if (!g_engine)
			return;
		static bool s_installed = false;
		if (s_installed)
			return;
		s_installed = true;
		if (g_isDragoon)
			DragoonEngine::OnFightStart(*g_engine);

		uint32_t profileCount = 0;
		for (const auto& desc : RollbackGameOpt::GetActiveResimSkipHooks())
		{
			if (RegisterResimSkipPc(desc.pc, desc.zeroR3))
				profileCount++;
		}

		// Optional env-gated extra resim-only guest function skip hooks (e.g. "0x030a9f90,0x030a95c8:0")
		uint32_t envCount = 0;
		if (const char* skipEnv = std::getenv("CEMU_RESIM_SKIP_PCS"); skipEnv && skipEnv[0])
		{
			std::string s(skipEnv);
			size_t pos = 0;
			while (pos < s.size())
			{
				size_t comma = s.find(',', pos);
				std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
				pos = (comma == std::string::npos) ? s.size() : comma + 1;
				if (tok.empty())
					continue;
				bool zeroR3 = false;
				size_t colon = tok.find(':');
				if (colon != std::string::npos)
				{
					zeroR3 = (tok.substr(colon + 1) == "0");
					tok = tok.substr(0, colon);
				}
				char* endp = nullptr;
				uint32_t pc = static_cast<uint32_t>(std::strtoul(tok.c_str(), &endp, 0));
				if (endp != tok.c_str() && RegisterResimSkipPc(pc, zeroR3))
					envCount++;
			}
		}
		if (profileCount > 0 || envCount > 0)
			cemuLog_log(LogType::Force, "[Poyo] Installed {} resim-only leaf skip hook(s) ({} game profile, {} env)",
				profileCount + envCount, profileCount, envCount);
	}

	bool VerifyGuestSig4(uint32_t va, const std::array<uint32_t, 4>& expectedBe)
	{
		if ((va & 3u) != 0 || !memory_isAddressRangeAccessible(va, 16))
			return false;
		const auto* words = reinterpret_cast<const uint32_t*>(memory_getPointerFromVirtualOffset(va));
		for (size_t i = 0; i < 4; ++i)
		{
			if (_swapEndianU32(words[i]) != expectedBe[i])
				return false;
		}
		return true;
	}

	bool RegisterGuestHook(uint32_t pc, GuestHookFn fn, void* user, bool leaf)
	{
		if (pc == 0 || !fn)
			return false;
		std::lock_guard lock(g_trampolineMtx);
		for (uint32_t i = 0; i < g_guestHookCount; ++i)
		{
			if (g_guestHooks[i].pc == pc)
			{
				g_guestHooks[i].fn = fn;
				g_guestHooks[i].user = user;
				g_guestHooks[i].leaf = leaf;
				if (g_engine)
					InstallGenericGuestHookOnEngine(g_guestHooks[i]);
				return true;
			}
		}
		if (g_guestHookCount >= std::size(g_guestHooks))
			return false;
		GenericGuestHookSlot& slot = g_guestHooks[g_guestHookCount++];
		slot.pc = pc;
		slot.fn = fn;
		slot.user = user;
		slot.leaf = leaf;
		if (g_engine)
			InstallGenericGuestHookOnEngine(slot);
		return true;
	}

	uint32_t CallGuest(GuestHookContext& ctx, uint32_t pc, uint32_t r3, uint32_t r4, uint32_t r5) noexcept
	{
		if (!g_engine || !ctx.opaqueState || pc == 0)
			return 0;
		auto& st = *reinterpret_cast<poyo::State*>(ctx.opaqueState);
		const uint32_t savedGpr0 = st.gpr[0];
		uint32_t savedVol[10];
		std::memcpy(savedVol, &st.gpr[3], sizeof(savedVol));
		const uint32_t savedLr = st.lr;
		const uint32_t savedCtr = st.ctr;
		const uint32_t savedPc = st.pc;
		const int32_t savedCycles = st.remainingCycles;
		int64_t savedCr[8];
		std::memcpy(savedCr, st.cr, sizeof(savedCr));
		const uint8_t savedXerCa = st.xerCa;
		const uint8_t savedXerSoOv = st.xerSoOv;

		st.gpr[3] = r3;
		st.gpr[4] = r4;
		st.gpr[5] = r5;
		if (st.remainingCycles < 50'000'000)
			st.remainingCycles = 50'000'000;

		poyo::RunResult res = g_engine->Call(st, pc);
		for (int guard = 0; res.kind != poyo::ExitKind::Returned && guard < 10000; ++guard)
		{
			if (res.kind == poyo::ExitKind::Quantum)
			{
				st.remainingCycles = 50'000'000;
				res = g_engine->Run(st, st.pc);
			}
			else if (res.kind == poyo::ExitKind::HookExit && GetDeferredHleFuncId() >= 0)
			{
				const int32_t deferredId = GetDeferredHleFuncId();
				SetDeferredHleFuncId(-1);
				PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
				SyncPoyoToHcpu(st, hCPU);
				InvokeHle(hCPU, deferredId);
				hCPU = PPCInterpreter_getCurrentInstance();
				SyncHcpuToPoyo(hCPU, st);
				if (st.remainingCycles < 50'000'000)
					st.remainingCycles = 50'000'000;
				res = g_engine->Run(st, st.pc);
			}
			else if (res.kind == poyo::ExitKind::Hle)
			{
				const uint32_t hlePc = st.pc;
				const uint32_t word = memory_readU32(hlePc);
				const int32_t hleFuncId = static_cast<int32_t>(word & 0xFFFFu);
				RegisterHleTrampoline(hlePc, hleFuncId, HleHookKind::Normal);
				PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
				SyncPoyoToHcpu(st, hCPU);
				InvokeHle(hCPU, hleFuncId);
				hCPU = PPCInterpreter_getCurrentInstance();
				SyncHcpuToPoyo(hCPU, st);
				if (st.remainingCycles < 50'000'000)
					st.remainingCycles = 50'000'000;
				res = g_engine->Run(st, st.pc);
			}
			else
			{
				cemuLog_log(LogType::Force, "[Poyo] CallGuest(0x{:08x}) exited unexpectedly with kind={} at pc=0x{:08x}",
					pc, (int)res.kind, st.pc);
				break;
			}
		}
		const uint32_t ret = st.gpr[3];

		st.gpr[0] = savedGpr0;
		std::memcpy(&st.gpr[3], savedVol, sizeof(savedVol));
		st.lr = savedLr;
		st.ctr = savedCtr;
		st.pc = savedPc;
		st.remainingCycles = savedCycles;
		std::memcpy(st.cr, savedCr, sizeof(savedCr));
		st.xerCa = savedXerCa;
		st.xerSoOv = savedXerSoOv;
		return ret;
	}

	void LogResimSkipStats()
	{
		if (g_isDragoon)
			DragoonEngine::LogStats(*g_engine);
		if (g_resimSkipCount == 0)
			return;
		std::string msg;
		for (uint32_t i = 0; i < g_resimSkipCount; ++i)
		{
			const auto& s = g_resimSkipSlots[i];
			char buf[96];
			std::snprintf(buf, sizeof(buf), "%s0x%08x(skip=%llu/norm=%llu)", i ? ", " : "", s.pc,
				static_cast<unsigned long long>(s.skipHits), static_cast<unsigned long long>(s.normalHits));
			msg += buf;
		}
		cemuLog_log(LogType::Force, "[Poyo] ResimSkipStats: {}", msg);
	}

	void Shutdown()
	{
		if (g_engine)
		{
			const auto st = g_engine->GetCompileStats();
			cemuLog_log(LogType::Force, "[Poyo] Shutdown stats: compiled={} precompiled={} skipped={}",
				st.compiled, st.precompiled, st.precompileSkipped);
			g_engine->RequestStop();
			g_isDragoon = false;
			g_engine.reset();
		}
		{
			std::lock_guard lock(g_trampolineMtx);
			g_trampolines.clear();
		}
		{
			std::lock_guard lock(g_precompileMtx);
			g_deferredPrecompilePcs.clear();
			g_precompileReleased = false;
		}
	}

	void RegisterHleTrampoline(uint32_t codeAddr, int32_t hleFuncId, HleHookKind kind,
	                           uint16_t skipReserve, uint16_t skipWritten, bool skipZeroR3)
	{
		if (!IsEnabled())
			return;
		TrampolineEntry entry{codeAddr, hleFuncId, kind, skipReserve, skipWritten, skipZeroR3};
		{
			std::lock_guard lock(g_trampolineMtx);
			g_trampolines.push_back(entry);
		}
		InstallTrampolineOnEngine(entry);
	}

	void InvalidateRange(uint32_t startAddress, uint32_t endAddress)
	{
		if (!g_engine || endAddress <= startAddress)
			return;
		g_engine->InvalidateIfChanged(startAddress, endAddress - startAddress);
	}

	void PrecompileFunctions(const uint32_t* pcs, size_t count)
	{
		if (!g_engine || !pcs || count == 0)
			return;
		{
			std::lock_guard lock(g_precompileMtx);
			if (!g_precompileReleased)
			{
				g_deferredPrecompilePcs.insert(g_deferredPrecompilePcs.end(), pcs, pcs + count);
				return;
			}
		}
		g_engine->Precompile(pcs, count, false);
	}

	void ReleaseDeferredPrecompile()
	{
		if (!g_engine)
			return;
		std::vector<uint32_t> batch;
		{
			std::lock_guard lock(g_precompileMtx);
			if (g_precompileReleased)
				return;
			g_precompileReleased = true;
			batch.swap(g_deferredPrecompilePcs);
		}
		if (!batch.empty())
		{
			cemuLog_log(LogType::Force, "[Poyo] Releasing {} deferred function entries for SDA/GQR-specialized precompile", batch.size());
			g_engine->Precompile(batch.data(), batch.size(), false);
		}
	}

	void* CreateThreadState()
	{
		return new poyo::State{};
	}

	void DestroyThreadState(void* state)
	{
		if (!state)
			return;
		auto* s = static_cast<poyo::State*>(state);
		if (g_engine)
			g_engine->AbandonState(*s);
		delete s;
	}

	size_t GetThreadStateByteSize()
	{
		return sizeof(poyo::State);
	}

	void CopyThreadState(void* dstBytes, const void* state)
	{
		if (dstBytes && state)
			std::memcpy(dstBytes, state, sizeof(poyo::State));
	}

	void RestoreThreadState(void* state, const void* srcBytes)
	{
		if (state && srcBytes)
			std::memcpy(state, srcBytes, sizeof(poyo::State));
	}

	void RebuildActivations(const void* const* states, size_t count)
	{
		if (!g_engine)
			return;
		g_engine->RebuildActivations(reinterpret_cast<const poyo::State* const*>(states), count);
	}

	void WaitForPrecompile()
	{
		ReleaseDeferredPrecompile();
		if (g_engine)
			g_engine->WaitForPrecompile();
	}

	uint64_t GetCompiledCount()
	{
		return g_engine ? g_engine->GetCompileStats().compiled : 0;
	}

	void ExecuteTimeslice(PPCInterpreter_t* hCPU, void* threadState)
	{
		if (!g_engine)
			return;
		poyo::State* s = static_cast<poyo::State*>(threadState ? threadState : hCPU->poyoState);
		poyo::State fallbackState{};
		if (!s) [[unlikely]]
			s = &fallbackState;

		struct QuantumYieldGuard
		{
			PPCInterpreter_t* cpu;
			bool prev;
			QuantumYieldGuard(PPCInterpreter_t* c, bool enable) : cpu(c), prev(c->poyoAllowQuantumYield)
			{
				cpu->poyoAllowQuantumYield = enable;
			}
			~QuantumYieldGuard()
			{
				if (cpu)
					cpu->poyoAllowQuantumYield = prev;
			}
		} qGuard(hCPU, threadState != nullptr);

		while (hCPU->remainingCycles > 0 && hCPU->instructionPointer != 0)
		{
			SyncHcpuToPoyo(hCPU, *s);
			const poyo::RunResult res = g_engine->Run(*s, hCPU->instructionPointer);
			SyncPoyoToHcpu(*s, hCPU);
			qGuard.cpu = hCPU;

			switch (res.kind)
			{
			case poyo::ExitKind::HookExit:
				if (const int32_t deferredId = GetDeferredHleFuncId(); deferredId >= 0) [[unlikely]]
				{
					SetDeferredHleFuncId(-1);
					InvokeHle(hCPU, deferredId);
					hCPU = PPCInterpreter_getCurrentInstance();
					break;
				}
				return;
			case poyo::ExitKind::Quantum:
			case poyo::ExitKind::Returned:
			case poyo::ExitKind::Stopped:
				return;
			case poyo::ExitKind::Hle:
			{
				const uint32_t pc = hCPU->instructionPointer;
				const uint32_t word = memory_readU32(pc);
				const int32_t hleFuncId = static_cast<int32_t>(word & 0xFFFFu);
				RegisterHleTrampoline(pc, hleFuncId, HleHookKind::Normal);
				InvokeHle(hCPU, hleFuncId);
				hCPU = PPCInterpreter_getCurrentInstance();
				break;
			}
			case poyo::ExitKind::Syscall:
			case poyo::ExitKind::Rfi:
			case poyo::ExitKind::Trap:
			case poyo::ExitKind::Invalid:
			{
				const uint32_t prevPc = hCPU->instructionPointer;
				cemuLog_log(LogType::Force, "[Poyo] ExitKind={} at PC 0x{:08x} word=0x{:08x} LR=0x{:08x}, stepping interpreter",
					(int)res.kind, prevPc, memory_isAddressRangeAccessible(prevPc, 4) ? memory_readU32(prevPc) : 0u, hCPU->spr.LR);
				PPCInterpreterSlim_executeInstruction(hCPU);
				hCPU->remainingCycles--;
				if (hCPU->instructionPointer == prevPc)
					return;
				break;
			}
			}
		}
	}
}
