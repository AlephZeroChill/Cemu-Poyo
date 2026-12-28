#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Espresso/DragoonEngine.h"
#include "Cafe/HW/Espresso/Interpreter/PPCInterpreterInternal.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "mem/guest_memory.h"

#include "dragoon.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#endif

namespace
{
	using poyo::ExitKind;
	using poyo::HookResult;
	using poyo::RunResult;
	using poyo::State;

	// What Dragoon keeps in the state besides the guest's registers. It lives in the part that belongs to the engine, so
	// rollback saves and restores it with the rest. Everything here is written anew before compiled code runs.
	struct Private
	{
		// Both count from 1, so that the deadline can be before the present.
		uint64_t cycles;
		uint64_t deadline;
		uint64_t pc;
		uint64_t next;
		uint64_t* table;
		uint8_t* memory;
		uint32_t carry;
		uint8_t stop;
		// A leaf hook wants the current run to end.
		uint8_t leave;
	};
	static_assert(sizeof(Private) <= sizeof(State::scratch));

	Private& Own(State& s) noexcept { return *reinterpret_cast<Private*>(s.scratch); }

	constexpr int32_t kOwn = offsetof(State, scratch);
	constexpr dragoon_layout kLayout = {
		.cycles = kOwn + static_cast<int32_t>(offsetof(Private, cycles)),
		.deadline = kOwn + static_cast<int32_t>(offsetof(Private, deadline)),
		.pc = kOwn + static_cast<int32_t>(offsetof(Private, pc)),
		.next = kOwn + static_cast<int32_t>(offsetof(Private, next)),
		.stop = kOwn + static_cast<int32_t>(offsetof(Private, stop)),
		.table = kOwn + static_cast<int32_t>(offsetof(Private, table)),
		.memory = kOwn + static_cast<int32_t>(offsetof(Private, memory)),
	};
	constexpr dragoon_ppc_registers kRegisters = {
		.gpr = offsetof(State, gpr),
		.fpr = offsetof(State, fpr),
		.cr = offsetof(State, cr),
		.lr = offsetof(State, lr),
		.ctr = offsetof(State, ctr),
		.ca = kOwn + offsetof(Private, carry),
		.gqr = offsetof(State, gqr),
		.reserve = offsetof(State, reserveAddress),
		.reserved = offsetof(State, reserveValue),
	};

	// Where a function called by the host returns to. Nothing is mapped there.
	constexpr uint32_t kReturned = 0xFFFFFFF0u;
	constexpr uint32_t kReturnedReason = 1;
	// Other reasons are a hook's number plus this.
	constexpr uint32_t kHooks = 2;

	uint64_t Reciprocal(void*, const void*, uint64_t x, uint64_t, uint64_t, uint64_t)
	{
		return std::bit_cast<uint64_t>(fres_espresso(std::bit_cast<double>(x)));
	}

	uint64_t ReciprocalRoot(void*, const void*, uint64_t x, uint64_t, uint64_t, uint64_t)
	{
		return std::bit_cast<uint64_t>(frsqrte_espresso(std::bit_cast<double>(x)));
	}

	struct Hook
	{
		poyo::HookFn fn;
		void* user;
	};

	class Engine final : public poyo::Engine
	{
	public:
		Engine(poyo::GuestMemory& memory, uint64_t codeBytes, uint32_t threads, const DragoonEngine::Callbacks& callbacks)
			: m_memory(memory), m_callbacks(callbacks), m_hooks(std::make_unique<Hook[]>(kMostHooks))
		{
			auto envFlag = [](const char* name, bool def) {
				const char* v = std::getenv(name);
				if (!v || !v[0])
					return def;
				return v[0] != '0';
			};
			dragoon_options options{};
			options.layout = kLayout;
			options.user = this;
			options.fetch = [](void* user, uint64_t pc, uint32_t* word) {
				return static_cast<Engine*>(user)->m_callbacks.fetch(static_cast<uint32_t>(pc), *word);
			};
			options.memory = codeBytes;
			options.threads = threads;
			// No game takes the way round from one end of the addresses to the other. Poyo relies on that, too.
			options.margin = true;
			options.liveness = DRAGOON_LIVE_CALLING;
			if (const char* lv = std::getenv("DRAGOON_LIVENESS"); lv && lv[0])
				options.liveness = static_cast<uint32_t>(std::strtoul(lv, nullptr, 10));
			m_precompileEnabled = envFlag("DRAGOON_PRECOMPILE", true);
			if (const char* rl = std::getenv("DRAGOON_PRECOMPILE_LIST"); rl && rl[0] && std::strcmp(rl, "0") != 0)
			{
				m_regionListDir = (std::strcmp(rl, "1") == 0)
					? ActiveSettings::GetUserDataPath("shaderCache/dragoon")
					: std::filesystem::path(rl);
			}
			const dragoon_compute estimates[2] = {&Reciprocal, &ReciprocalRoot};
			m_engine = dragoon_ppc_new(&options, &kRegisters, estimates);
			m_table = dragoon_table(m_engine);
			const bool clearOnStart = envFlag("DRAGOON_SEEN_CLEAR_ON_START", false);
			InitSeenMarks(clearOnStart);
			InitWeights(clearOnStart);
			dragoon_hook_stop(m_engine, kReturned, kReturnedReason);
		}

		~Engine() override
		{
			LogStats();
			dragoon_free(m_engine);
		}

		void LogStats() const
		{
			SaveRegionList();
			SaveSeenMarks();
			SaveWeights();
			const dragoon_stats s = dragoon_get_stats(m_engine);
			cemuLog_log(LogType::Force,
				"[Dragoon] {} regions from {} instructions, {} KiB of code and {} KiB of tables, {} ms of compiling (longest {} us), "
				"{} wasted, {} changed, {} for other formats, {} flushes; entered {} times, {} instructions interpreted, {} hooks, "
				"{} late ({} us)",
				s.regions, s.instructions, s.code >> 10, s.tables >> 10, s.nanoseconds / 1000000, s.longest / 1000,
				s.wasted, s.changed, s.context, s.flushes, s.entered, m_interpreted.load(), m_hookCount,
				s.late, s.late_nanoseconds / 1000);
		}

		void OnFightStart()
		{
			if (!m_seenClearOnStart || !m_engine)
				return;
			if (m_profileCounts)
			{
				const size_t bytes = kSeenCount * 3 * sizeof(uint32_t);
#ifdef __linux__
				madvise(m_profileCounts, bytes, MADV_DONTNEED);
#else
				std::memset(m_profileCounts, 0, bytes);
#endif
				cemuLog_log(LogType::Force, "[Dragoon] Cleared profile counters at fight start");
			}
			if (m_seen)
			{
				std::memset(m_seen, 0, kSeenCount);
				dragoon_flush(m_engine);
				cemuLog_log(LogType::Force, "[Dragoon] Cleared seen marks and flushed regions at fight start");
			}
		}

		poyo::GuestMemory& memory() noexcept override { return m_memory; }
		const poyo::GuestMemory& memory() const noexcept override { return m_memory; }

		RunResult Call(State& state, uint32_t pc) noexcept override
		{
			state.lr = kReturned;
			return Run(state, pc);
		}

		RunResult Run(State& s, uint32_t pc) noexcept override
		{
			s.pc = pc;
			bool original = false;
			// After an instruction that is not compiled, the next poll looks at the cycles, and not this loop. Otherwise the
			// guest would depend on what is compiled.
			bool look = true;
			while (true)
			{
				if (look && s.remainingCycles <= 0)
				{
					// This may switch to another guest thread and come back much later, on this stack.
					if (!m_quantum || !m_quantum(s, m_quantumUser))
						return {ExitKind::Quantum};
				}
				look = true;
				Enter(s);
				const dragoon_event event = original ? dragoon_run_original(m_engine, &s) : dragoon_run(m_engine, &s);
				original = false;
				Leave(s);
				if (Own(s).leave)
					return {ExitKind::HookExit};
				switch (event.kind)
				{
				case DRAGOON_DEADLINE:
				case DRAGOON_STOPPED:
					if (m_stop.load(std::memory_order_relaxed)) [[unlikely]]
						return {ExitKind::Stopped};
					break;
				case DRAGOON_INTERPRET:
				{
					uint32_t word;
					if (!m_callbacks.fetch(s.pc, word)) [[unlikely]]
						return {ExitKind::Invalid};
					ExitKind exit;
					if (!Interpret(s, word, exit))
						return {exit};
					look = false;
					break;
				}
				case DRAGOON_HOOK:
				{
					if (event.reason == kReturnedReason)
						return {ExitKind::Returned};
					const Hook& hook = m_hooks[event.reason - kHooks];
					switch (hook.fn(s, hook.user))
					{
					case HookResult::Return: s.pc = s.lr; break;
					case HookResult::ContinueAt: break;
					case HookResult::RunOriginal: original = true; break;
					case HookResult::Exit: return {ExitKind::HookExit};
					}
					break;
				}
				}
			}
		}

		// Nothing of a run stays anywhere but in its State and on its stack.
		void AbandonState(const State&) noexcept override {}
		void RebuildActivations(const State* const*, size_t) noexcept override {}

		void SetHook(uint32_t pc, poyo::HookFn fn, void* user) noexcept override
		{
			if (!fn)
				return ClearHook(pc);
			const size_t i = Add(fn, user);
			dragoon_hook_stop(m_engine, pc, kHooks + static_cast<uint32_t>(i));
		}

		void SetLeafHook(uint32_t pc, poyo::HookFn fn, void* user) noexcept override
		{
			if (!fn)
				return ClearHook(pc);
			dragoon_hook_call(m_engine, pc, &Leaf, &m_hooks[Add(fn, user)]);
		}

		void ClearHook(uint32_t pc) noexcept override { dragoon_unhook(m_engine, pc); }

		// The Wii U has neither.
		void SetStoreHandler(poyo::StoreHandler, void*) noexcept override {}
		void SetDmaWriteHandler(poyo::DmaWriteHandler, void*) noexcept override {}

		void InvalidateRange(uint32_t address, uint32_t size) noexcept override { dragoon_invalidate(m_engine, address, size); }
		void InvalidateIfChanged(uint32_t address, uint32_t size) noexcept override { dragoon_check(m_engine, address, size); }
		void Write(uint32_t address, const void* data, uint32_t size) noexcept override
		{
			WriteDeferred(address, data, size);
			InvalidateRange(address, size);
		}
		void WriteDeferred(uint32_t address, const void* data, uint32_t size) noexcept override
		{
			std::memcpy(m_memory.base() + address, data, size);
		}

		void SetTimebase(poyo::TimebaseFn timebase, void* user) noexcept override
		{
			m_timebase = timebase;
			m_timebaseUser = user;
		}
		void SetQuantumHandler(poyo::QuantumFn fn, void* user) noexcept override
		{
			m_quantum = fn;
			m_quantumUser = user;
		}
		void RequestStop() noexcept override { m_stop = true; }
		void Flush() noexcept override { dragoon_flush(m_engine); }

		void Precompile(const uint32_t* pcs, size_t count, bool) noexcept override
		{
			if (!m_precompileEnabled)
				return;
			uint32_t gqr[8];
			m_callbacks.quantization(gqr);
			if (!m_regionListDir.empty())
			{
				const auto path = RegionListPath();
				std::vector<uint64_t> saved;
				if (std::ifstream in(path, std::ios::binary | std::ios::ate); in)
				{
					const auto bytes = in.tellg();
					if (bytes > 0 && static_cast<size_t>(bytes) % sizeof(uint64_t) == 0)
					{
						saved.resize(static_cast<size_t>(bytes) / sizeof(uint64_t));
						in.seekg(0);
						in.read(reinterpret_cast<char*>(saved.data()), bytes);
					}
				}
				if (!saved.empty())
				{
					cemuLog_log(LogType::Force, "[Dragoon] Precompiling {} saved regions from {}", saved.size(), path.string());
					dragoon_precompile(m_engine, saved.data(), saved.size(), gqr);
				}
				else
				{
					cemuLog_log(LogType::Force, "[Dragoon] Recording executed regions to {} (skipping full precompile)", path.string());
				}
				return;
			}
			const std::vector<uint64_t> all(pcs, pcs + count);
			dragoon_precompile(m_engine, all.data(), all.size(), gqr);
		}
		size_t DrainExecutedPcs(std::vector<uint32_t>&) noexcept override { return 0; }
		void WaitForPrecompile() noexcept override { dragoon_wait(m_engine); }
		bool IsPrecompiling() const noexcept override { return dragoon_get_stats(m_engine).waiting != 0; }
		poyo::CompileStats GetCompileStats() const noexcept override
		{
			const dragoon_stats s = dragoon_get_stats(m_engine);
			return {.compiled = s.regions, .precompiled = 0, .precompileSkipped = s.wasted};
		}

		bool DescribeHostCode(uintptr_t hostPc, poyo::CodeLocation& out) const noexcept override
		{
			const uint64_t pc = dragoon_whose(m_engine, reinterpret_cast<const void*>(hostPc));
			if (pc == UINT64_MAX)
				return false;
			out.kind = poyo::CodeKind::Region;
			out.entryPc = static_cast<uint32_t>(pc);
			return true;
		}
		bool DescribeHostMemory(uintptr_t, poyo::GuestMemLocation&) const noexcept override { return false; }
		size_t WalkGuestFrames(const State&, uintptr_t, poyo::GuestFrame*, size_t) const noexcept override { return 0; }

	private:
		static constexpr size_t kMostHooks = 1 << 16;

		// From the state as the emulator sees it to what compiled code works on, and back.
		void Enter(State& s) noexcept
		{
			Private& own = Own(s);
			own.cycles = 1;
			own.deadline = static_cast<uint64_t>(std::max(s.remainingCycles, 0));
			own.pc = s.pc;
			own.next = DRAGOON_NO_NEXT;
			own.table = m_table;
			own.memory = m_memory.base();
			own.carry = s.xerCa & 1u;
			own.stop = 0;
			own.leave = 0;
			if (!s.reserve)
				s.reserveAddress = DRAGOON_PPC_NONE;
		}

		static void Leave(State& s) noexcept
		{
			const Private& own = Own(s);
			s.remainingCycles = Remaining(own);
			s.pc = static_cast<uint32_t>(own.pc);
			s.xerCa = static_cast<uint8_t>(own.carry);
			s.reserve = (s.reserveAddress & DRAGOON_PPC_NONE) == 0;
		}

		static int32_t Remaining(const Private& own) noexcept
		{
			return static_cast<int32_t>(static_cast<int64_t>(own.deadline - own.cycles) + 1);
		}

		// Compiled code calls this for a leaf hook. These only look at the registers that Dragoon has in place, and at the pc
		// and the cycles.
		static uint64_t Leaf(void* user, void* state, uint64_t pc)
		{
			const Hook& hook = *static_cast<const Hook*>(user);
			State& s = *static_cast<State*>(state);
			Private& own = Own(s);
			const int32_t before = Remaining(own);
			s.pc = static_cast<uint32_t>(pc);
			s.remainingCycles = before;
			const HookResult result = hook.fn(s, hook.user);
			if (s.remainingCycles != before)
				own.deadline = own.cycles + static_cast<uint64_t>(std::max(s.remainingCycles, 0)) - 1;
			switch (result)
			{
			case HookResult::Return: return s.lr;
			case HookResult::ContinueAt: return s.pc;
			case HookResult::RunOriginal: return DRAGOON_ORIGINAL;
			case HookResult::Exit: break;
			}
			// There is a poll right after this.
			own.leave = 1;
			own.stop = 1;
			return s.pc;
		}

		// Runs an instruction that Dragoon does not compile. False if the run has to end instead.
		bool Interpret(State& s, uint32_t word, ExitKind& exit) noexcept
		{
			const uint32_t opcode = word >> 26;
			const uint32_t extended = word >> 1 & 0x3FFu;
			if (opcode == 1)
			{
				exit = ExitKind::Hle;
				return false;
			}
			m_interpreted.fetch_add(1, std::memory_order_relaxed);
			if (opcode == 31 && extended == 371 && m_timebase)
			{
				// mftb
				const uint64_t now = m_timebase(m_timebaseUser);
				const bool upper = (word >> 16 & 0x1Fu) == 13;
				s.gpr[word >> 21 & 0x1Fu] = static_cast<uint32_t>(upper ? now >> 32 : now);
				s.pc += 4;
				s.remainingCycles--;
				return true;
			}
			if (opcode == 3 || (opcode == 31 && extended == 4))
			{
				// twi and tw
				const uint32_t a = s.gpr[word >> 16 & 0x1Fu];
				const uint32_t b = opcode == 3 ? static_cast<uint32_t>(static_cast<int16_t>(word)) : s.gpr[word >> 11 & 0x1Fu];
				const uint32_t when = word >> 21 & 0x1Fu;
				const int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
				if ((sa < sb && (when & 16)) || (sa > sb && (when & 8)) || (a == b && (when & 4)) || (a < b && (when & 2)) || (a > b && (when & 1)))
				{
					exit = ExitKind::Trap;
					return false;
				}
				s.pc += 4;
				s.remainingCycles--;
				return true;
			}
			m_callbacks.interpret(s);
			return true;
		}

		size_t Add(poyo::HookFn fn, void* user) noexcept
		{
			std::lock_guard lock(m_hookMutex);
			// The same function with the same argument needs one entry only, however often it is registered.
			for (size_t i = m_hookCount; i-- > 0;)
			{
				if (m_hooks[i].fn == fn && m_hooks[i].user == user)
					return i;
			}
			cemu_assert(m_hookCount < kMostHooks);
			m_hooks[m_hookCount] = {fn, user};
			return m_hookCount++;
		}

		poyo::GuestMemory& m_memory;
		const DragoonEngine::Callbacks m_callbacks;
		dragoon_engine* m_engine = nullptr;
		uint64_t* m_table = nullptr;
		// They stay where they are, because compiled code and running threads refer to them.
		std::unique_ptr<Hook[]> m_hooks;
		size_t m_hookCount = 0;
		std::mutex m_hookMutex;
		poyo::QuantumFn m_quantum = nullptr;
		void* m_quantumUser = nullptr;
		poyo::TimebaseFn m_timebase = nullptr;
		void* m_timebaseUser = nullptr;
		std::filesystem::path RegionListPath() const
		{
			const uint64 titleId = CafeSystem::GetForegroundTitleId();
			const uint16 version = CafeSystem::GetForegroundTitleVersion();
			return m_regionListDir / fmt::format("{:016x}_v{}.regions", titleId, version);
		}

		void SaveRegionList() const
		{
			if (m_regionListDir.empty() || !m_engine)
				return;
			const size_t need = dragoon_regions(m_engine, nullptr, 0);
			if (need == 0)
				return;
			std::vector<uint64_t> pcs(need);
			const size_t got = dragoon_regions(m_engine, pcs.data(), pcs.size());
			pcs.resize(std::min(got, pcs.size()));
			std::sort(pcs.begin(), pcs.end());
			pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
			std::error_code ec;
			std::filesystem::create_directories(m_regionListDir, ec);
			const auto path = RegionListPath();
			const auto tmp = path.string() + ".tmp";
			if (std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out)
			{
				out.write(reinterpret_cast<const char*>(pcs.data()), static_cast<std::streamsize>(pcs.size() * sizeof(uint64_t)));
				out.close();
				std::filesystem::rename(tmp, path, ec);
				cemuLog_log(LogType::Force, "[Dragoon] Saved {} regions to {}", pcs.size(), path.string());
			}
		}

		void InitSeenMarks(bool clearOnStart)
		{
			const char* loadEnv = std::getenv("DRAGOON_SEEN_LOAD");
			const char* saveEnv = std::getenv("DRAGOON_SEEN_SAVE");
			if ((!loadEnv || !loadEnv[0]) && (!saveEnv || !saveEnv[0]))
				return;
			if (saveEnv && saveEnv[0])
				m_seenSavePath = std::filesystem::path(saveEnv);
			m_seenClearOnStart = clearOnStart;
			m_seen = dragoon_seen(m_engine, kSeenStart, kSeenCount);
			if (!m_seen)
				return;
			if (loadEnv && loadEnv[0])
			{
				if (std::ifstream in(loadEnv, std::ios::binary | std::ios::ate); in)
				{
					const auto bytes = in.tellg();
					if (bytes > 0)
					{
						const size_t n = std::min<size_t>(static_cast<size_t>(bytes), kSeenCount);
						in.seekg(0);
						in.read(reinterpret_cast<char*>(m_seen), static_cast<std::streamsize>(n));
						size_t nonzero = 0;
						for (size_t i = 0; i < n; ++i)
							nonzero += (m_seen[i] != 0);
						cemuLog_log(LogType::Force, "[Dragoon] Loaded {} non-zero seen marks ({} KiB) from {}", nonzero, n >> 10, loadEnv);
					}
				}
			}
		}

		void SaveSeenMarks() const
		{
			if (!m_seen || m_seenSavePath.empty())
				return;
			size_t last = 0;
			size_t nonzero = 0;
			for (size_t i = 0; i < kSeenCount; ++i)
			{
				if (m_seen[i] != 0)
				{
					++nonzero;
					last = i + 1;
				}
			}
			std::error_code ec;
			if (m_seenSavePath.has_parent_path())
				std::filesystem::create_directories(m_seenSavePath.parent_path(), ec);
			const auto tmp = m_seenSavePath.string() + ".tmp";
			if (std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out)
			{
				if (last > 0)
					out.write(reinterpret_cast<const char*>(m_seen), static_cast<std::streamsize>(last));
				out.close();
				std::filesystem::rename(tmp, m_seenSavePath, ec);
				cemuLog_log(LogType::Force, "[Dragoon] Saved {} non-zero seen marks ({} KiB) to {}", nonzero, last >> 10, m_seenSavePath.string());
			}
		}

		void InitWeights(bool clearOnStart)
		{
			const char* loadEnv = std::getenv("DRAGOON_WEIGHTS_LOAD");
			const char* saveEnv = std::getenv("DRAGOON_WEIGHTS_SAVE");
			if ((!loadEnv || !loadEnv[0]) && (!saveEnv || !saveEnv[0]))
				return;
			m_seenClearOnStart = m_seenClearOnStart || clearOnStart;
			if (loadEnv && loadEnv[0])
			{
				m_weights = dragoon_weights(m_engine, kSeenStart, kSeenCount);
				if (m_weights)
				{
					if (std::ifstream in(loadEnv, std::ios::binary | std::ios::ate); in)
					{
						const auto bytes = in.tellg();
						if (bytes > 0)
						{
							const size_t n = std::min<size_t>(static_cast<size_t>(bytes), kSeenCount);
							in.seekg(0);
							in.read(reinterpret_cast<char*>(m_weights), static_cast<std::streamsize>(n));
							size_t nonzero = 0;
							size_t biased = 0;
							for (size_t i = 0; i < n; ++i)
							{
								const uint8_t b = m_weights[i];
								if (b != 0)
								{
									++nonzero;
									const uint8_t bias = b >> 4;
									if (bias != 0 && bias != 8)
										++biased;
								}
							}
							cemuLog_log(LogType::Force, "[Dragoon] Loaded {} non-zero weight bytes ({} biased branches, {} KiB) from {}",
								nonzero, biased, n >> 10, loadEnv);
						}
					}
				}
			}
			if (saveEnv && saveEnv[0])
			{
				m_weightsSavePath = std::filesystem::path(saveEnv);
				m_profileCounts = dragoon_profile_counts(m_engine, kSeenStart, kSeenCount);
			}
		}

		void SaveWeights() const
		{
			if (!m_profileCounts || m_weightsSavePath.empty())
				return;
			std::error_code ec;
			if (m_weightsSavePath.has_parent_path())
				std::filesystem::create_directories(m_weightsSavePath.parent_path(), ec);
			const auto tmp = m_weightsSavePath.string() + ".tmp";
			const bool raw = m_weightsSavePath.extension() == ".raw";
			if (raw)
			{
				struct Rec { uint32_t idx, c0, c1, c2; };
				std::vector<Rec> recs;
				recs.reserve(65536);
				for (size_t i = 0; i < kSeenCount; ++i)
				{
					const uint32_t c0 = m_profileCounts[i * 3 + 0];
					const uint32_t c1 = m_profileCounts[i * 3 + 1];
					const uint32_t c2 = m_profileCounts[i * 3 + 2];
					if (c0 || c1 || c2)
						recs.push_back({static_cast<uint32_t>(i), c0, c1, c2});
				}
				if (std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out)
				{
					if (!recs.empty())
						out.write(reinterpret_cast<const char*>(recs.data()), static_cast<std::streamsize>(recs.size() * sizeof(Rec)));
					out.close();
					std::filesystem::rename(tmp, m_weightsSavePath, ec);
					cemuLog_log(LogType::Force, "[Dragoon] Saved {} raw profile count records to {}", recs.size(), m_weightsSavePath.string());
				}
				return;
			}
			std::vector<uint8_t> outBytes;
			size_t last = 0;
			size_t nonzero = 0;
			size_t biased = 0;
			for (size_t i = 0; i < kSeenCount; ++i)
			{
				const uint32_t c0 = m_profileCounts[i * 3 + 0];
				const uint32_t c1 = m_profileCounts[i * 3 + 1];
				const uint32_t c2 = m_profileCounts[i * 3 + 2];
				const uint32_t total = (c1 > 0 || c2 > 0) ? (c1 + std::min(c2, UINT32_MAX - c1)) : c0;
				if (total == 0)
					continue;
				const uint8_t hot = static_cast<uint8_t>(std::min<uint32_t>(15u, 1u + (31u - static_cast<uint32_t>(std::countl_zero(total))) / 2u));
				uint8_t bias = 0;
				if (c1 > 0 || c2 > 0)
				{
					const uint64_t t = static_cast<uint64_t>(c1) + static_cast<uint64_t>(c2);
					bias = static_cast<uint8_t>(std::clamp<uint64_t>((static_cast<uint64_t>(c1) * 16 + t / 2) / t, 1, 15));
					if (bias != 8)
						++biased;
				}
				if (i >= outBytes.size())
					outBytes.resize(i + 1, 0);
				outBytes[i] = static_cast<uint8_t>((bias << 4) | hot);
				++nonzero;
				last = i + 1;
			}
			if (std::ofstream out(tmp, std::ios::binary | std::ios::trunc); out)
			{
				if (last > 0)
					out.write(reinterpret_cast<const char*>(outBytes.data()), static_cast<std::streamsize>(last));
				out.close();
				std::filesystem::rename(tmp, m_weightsSavePath, ec);
				cemuLog_log(LogType::Force, "[Dragoon] Saved {} non-zero weights ({} biased branches, {} KiB) to {}",
					nonzero, biased, last >> 10, m_weightsSavePath.string());
			}
		}

		static constexpr uint64_t kSeenStart = 0x00000000ull;
		static constexpr size_t kSeenCount = 0x04000000ull; // 64 MiB covering 0x00000000..0x10000000 (4B PPC insns)

		std::atomic<bool> m_stop{false};
		std::atomic<uint64_t> m_interpreted{0};
		bool m_precompileEnabled = true;
		std::filesystem::path m_regionListDir;
		uint8_t* m_seen = nullptr;
		std::filesystem::path m_seenSavePath;
		bool m_seenClearOnStart = false;
		uint8_t* m_weights = nullptr;
		uint32_t* m_profileCounts = nullptr;
		std::filesystem::path m_weightsSavePath;
	};
}

namespace DragoonEngine
{
	std::unique_ptr<poyo::Engine> Create(poyo::GuestMemory& memory, uint64_t codeBytes, uint32_t threads, const Callbacks& callbacks)
	{
		return std::make_unique<Engine>(memory, codeBytes, threads, callbacks);
	}

	void LogStats(const poyo::Engine& engine) { static_cast<const Engine&>(engine).LogStats(); }

	void OnFightStart(poyo::Engine& engine) { static_cast<Engine&>(engine).OnFightStart(); }
}
