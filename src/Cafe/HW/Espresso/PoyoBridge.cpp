#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/EspressoISA.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cemu/Logging/CemuLogging.h"

#include "poyo/engine.h"
#include "poyo/state.h"
#include "mem/guest_memory.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace PoyoBridge
{
	namespace
	{
		struct TrampolineEntry
		{
			uint32_t addr;
			int32_t id;
			bool isLeaf;
		};

		std::unique_ptr<poyo::GuestMemory> g_memory;
		std::unique_ptr<poyo::Engine> g_engine;

		std::mutex g_trampolineMtx;
		std::vector<TrampolineEntry> g_trampolines;

		// Packed little-endian 4-byte representations of CR fields (byte 0=LT, 1=GT, 2=EQ, 3=SO).
		constexpr uint32_t kCrNibbleToBytes[16] = {
			0x00000000u, 0x01000000u, 0x00010000u, 0x01010000u,
			0x00000100u, 0x01000100u, 0x00010100u, 0x01010100u,
			0x00000001u, 0x01000001u, 0x00010001u, 0x01010001u,
			0x00000101u, 0x01000101u, 0x00010101u, 0x01010101u,
		};

		__attribute__((always_inline)) inline void SyncCrHcpuToPoyo(const PPCInterpreter_t* hCPU, poyo::State& s) noexcept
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

		__attribute__((always_inline)) inline void SyncCrPoyoToHcpu(const poyo::State& s, PPCInterpreter_t* hCPU) noexcept
		{
			for (uint32_t i = 0; i < 8; ++i)
			{
				const uint32_t nibble = poyo::GetCrField(s.cr[i]) & 0xFu;
				std::memcpy(&hCPU->cr[i * 4], &kCrNibbleToBytes[nibble], 4);
			}
		}

		__attribute__((always_inline)) inline void SyncHcpuToPoyo(const PPCInterpreter_t* hCPU, poyo::State& s) noexcept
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
			std::memcpy(s.fpr, hCPU->fpr, sizeof(s.fpr));
			s.srr0 = hCPU->sprExtended.srr0;
			s.srr1 = hCPU->sprExtended.srr1;
			s.remainingCycles = hCPU->remainingCycles;
			s.skippedCycles = hCPU->skippedCycles;
			s.spr[poyo::spr::kUpir] = hCPU->spr.UPIR;
			s.spr[poyo::spr::kPvr] = 0x70010101u;
		}

		__attribute__((always_inline)) inline void SyncPoyoToHcpu(const poyo::State& s, PPCInterpreter_t* hCPU) noexcept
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
			std::memcpy(hCPU->fpr, s.fpr, sizeof(hCPU->fpr));
			hCPU->sprExtended.srr0 = s.srr0;
			hCPU->sprExtended.srr1 = s.srr1;
			hCPU->remainingCycles = s.remainingCycles;
			hCPU->skippedCycles = s.skippedCycles;
		}

		uint64_t CemuTimebase(void*) noexcept
		{
			return PPCInterpreter_GetMFTB();
		}

		__attribute__((always_inline)) inline void InvokeHle(PPCInterpreter_t* hCPU, int32_t hleFuncId) noexcept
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
			if (hCPU->instructionPointer == 0 || hCPU->remainingCycles <= 0)
				return poyo::HookResult::Exit;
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
			return v && v[0] != '\0' && v[0] != '0';
		}();
		return enabled;
	}

	uint8_t* ReserveGuestMemory()
	{
		if (!g_memory)
		{
			std::string err;
			g_memory = poyo::GuestMemory::Create(&err);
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
		std::string err;
		g_engine = poyo::Engine::Create(opt, &err);
		if (!g_engine)
		{
			cemuLog_log(LogType::Force, "[Poyo] Engine::Create failed: {}", err);
			return;
		}
		g_engine->SetTimebase(&CemuTimebase, nullptr);

		// Replay any HLE trampolines registered before Engine::Create.
		std::lock_guard lock(g_trampolineMtx);
		for (const auto& t : g_trampolines)
		{
			if (t.isLeaf)
				g_engine->SetLeafHook(t.addr, &HleLeafHookThunk, reinterpret_cast<void*>(static_cast<intptr_t>(t.id)));
			else
				g_engine->SetHook(t.addr, &HleHookThunk, reinterpret_cast<void*>(static_cast<intptr_t>(t.id)));
		}
		cemuLog_log(LogType::Force, "[Poyo] Espresso JIT engine initialized (directStores={}, {} early HLE hooks registered)",
			opt.directStores, g_trampolines.size());
	}

	void Shutdown()
	{
		if (g_engine)
		{
			const auto st = g_engine->GetCompileStats();
			cemuLog_log(LogType::Force, "[Poyo] Shutdown stats: compiled={} precompiled={} skipped={}",
				st.compiled, st.precompiled, st.precompileSkipped);
			g_engine->RequestStop();
			g_engine.reset();
		}
		{
			std::lock_guard lock(g_trampolineMtx);
			g_trampolines.clear();
		}
	}

	void RegisterHleTrampoline(uint32_t codeAddr, int32_t hleFuncId, bool isLeaf)
	{
		if (!IsEnabled())
			return;
		{
			std::lock_guard lock(g_trampolineMtx);
			g_trampolines.push_back({codeAddr, hleFuncId, isLeaf});
		}
		if (g_engine)
		{
			if (isLeaf)
				g_engine->SetLeafHook(codeAddr, &HleLeafHookThunk, reinterpret_cast<void*>(static_cast<intptr_t>(hleFuncId)));
			else
				g_engine->SetHook(codeAddr, &HleHookThunk, reinterpret_cast<void*>(static_cast<intptr_t>(hleFuncId)));
		}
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
		g_engine->Precompile(pcs, count, false);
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
		if (g_engine)
			g_engine->WaitForPrecompile();
	}

	void ExecuteTimeslice(PPCInterpreter_t* hCPU, void* threadState)
	{
		if (!g_engine)
			return;
		poyo::State* s = static_cast<poyo::State*>(threadState ? threadState : hCPU->poyoState);
		poyo::State fallbackState{};
		if (!s) [[unlikely]]
			s = &fallbackState;

		while (hCPU->remainingCycles > 0 && hCPU->instructionPointer != 0)
		{
			SyncHcpuToPoyo(hCPU, *s);
			const poyo::RunResult res = g_engine->Run(*s, hCPU->instructionPointer);
			SyncPoyoToHcpu(*s, hCPU);

			switch (res.kind)
			{
			case poyo::ExitKind::Quantum:
			case poyo::ExitKind::HookExit:
			case poyo::ExitKind::Returned:
			case poyo::ExitKind::Stopped:
				return;
			case poyo::ExitKind::Hle:
			{
				const uint32_t pc = hCPU->instructionPointer;
				const uint32_t word = memory_readU32(pc);
				const int32_t hleFuncId = static_cast<int32_t>(word & 0xFFFFu);
				RegisterHleTrampoline(pc, hleFuncId, false);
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
