#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/RollbackCow.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/GraphicPack/GraphicPack2Patches.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/IOSU/fsa/iosu_fsa.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/gx2/GX2_Command.h"
#include "Cafe/OS/libs/nn_hpad/nn_hpad.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "audio/IAudioAPI.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/CemuConfig.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WPADController.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

extern uint64 ppcMainThreadDECCycleValue;
extern uint64 ppcMainThreadDECCycleStart;
extern uint64 ppcCyclesSince2000TimerClock;
void LatteTiming_signalVsync();

namespace Rollback
{
	namespace
	{
		constexpr uint64_t kCoreClock = 1'243'125'000ULL;
		constexpr uint64_t kTimerDiv = 20ULL;
		constexpr uint64_t kVsyncPeriodCycles = kCoreClock / 60ULL;           // 20,718,750
		constexpr uint64_t kAxPeriodCycles = (kCoreClock * 3ULL) / 1000ULL;   // 3,729,375
		// Max virtual cycles to suppress AX/DSP ticks within a single resimulated frame.
		// Normal 60 Hz frames reach HandleBoundary() right at the 1st VSync (~16.67 ms);
		// exceeding 1 VSync + 1 AX tick (~19.7 ms) means the guest is blocked waiting on an
		// audio/AX event (e.g. Smash 4's CRIWARE/NUS3 sound stop/fence loop at 0x033EBCC8).
		constexpr uint64_t kResimSkipAxMaxCycles = kVsyncPeriodCycles + kAxPeriodCycles;
		constexpr size_t kPageSize = 4096;
		constexpr size_t kMaxHistoryFrames = 24;

		inline uint64_t NowNs()
		{
			return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		inline uint32_t FoldHash64(uint64_t h) noexcept
		{
			return static_cast<uint32_t>(h ^ (h >> 32));
		}

		struct FrameSnapshot
		{
			uint64_t simFrame = 0;
			uint64_t cowSnapId = 0;
			uint64_t threadEpoch = 0;
			uint64_t alarmEpoch = 0;
			int32_t coreIndex = 0;
			uint64_t virtualCycles = 0;
			uint64_t nextVsyncCycle = 0;
			uint64_t nextAxCycle = 0;
			uint64_t decStart = 0;
			uint64_t decValue = 0;
			uint64_t cyclesSince2000Timer = 0;

			std::shared_ptr<coreinit::RollbackThreadsSnapshot> threadsSnap;
			std::vector<uint8_t> alarmsBlob;
			std::vector<uint8_t> gx2Blob;
			std::vector<uint8_t> tclBlob;
			std::vector<uint8_t> audioBlob;
			std::vector<uint8_t> vpadBlob;
			std::vector<uint8_t> padscoreBlob;
			std::vector<uint8_t> hidBlob;
			std::vector<uint8_t> hpadBlob;
			std::vector<uint8_t> latteTimingBlob;
			std::shared_ptr<H264::RollbackSnapshot> h264Snap;
			std::shared_ptr<iosu::fsa::RollbackSnapshot> fsaSnap;
		};

		std::vector<WritableSpan> CollectWritableSpans()
		{
			std::vector<std::pair<uint32_t, uint32_t>> exclusions;
			uint32_t poolBase = 0;
			uint32_t poolSize = 0;
			if (GX2::GetCommandBufferPoolRange(poolBase, poolSize))
			{
				// Only exclude full interior 4 KiB pages so adjacent heap metadata stays tracked.
				const uint32_t alignedBegin = (poolBase + 4095u) & ~4095u;
				const uint32_t alignedEnd = (poolBase + poolSize) & ~4095u;
				if (alignedEnd > alignedBegin)
				{
					exclusions.emplace_back(alignedBegin, alignedEnd);
					cemuLog_log(LogType::Force, "[RollbackCow] Excluding GX2 command pool [0x{:08x}, 0x{:08x}) ({} KiB) from RAM tracking",
						alignedBegin, alignedEnd, (alignedEnd - alignedBegin) / 1024u);
				}
			}

			// Optional extra excluded ranges: CEMU_ROLLBACK_EXCLUDE_RANGES=0xSTART-0xEND,0xSTART2-0xEND2
			if (const char* exEnv = std::getenv("CEMU_ROLLBACK_EXCLUDE_RANGES"); exEnv && exEnv[0])
			{
				const char* p = exEnv;
				while (*p)
				{
					while (*p == ' ' || *p == ',')
						++p;
					if (!*p)
						break;
					char* end1 = nullptr;
					const unsigned long long rStart = std::strtoull(p, &end1, 0);
					if (!end1 || *end1 != '-')
						break;
					char* end2 = nullptr;
					const unsigned long long rEnd = std::strtoull(end1 + 1, &end2, 0);
					p = end2 ? end2 : (end1 + 1);
					const uint32_t a = (static_cast<uint32_t>(rStart) + 4095u) & ~4095u;
					const uint32_t b = static_cast<uint32_t>(rEnd) & ~4095u;
					if (b > a)
					{
						exclusions.emplace_back(a, b);
						cemuLog_log(LogType::Force, "[RollbackCow] Excluding custom range [0x{:08x}, 0x{:08x}) ({} KiB)",
							a, b, (b - a) / 1024u);
					}
				}
			}

			// Sort & merge overlapping exclusions
			std::sort(exclusions.begin(), exclusions.end());
			std::vector<std::pair<uint32_t, uint32_t>> mergedExcl;
			for (const auto& ex : exclusions)
			{
				if (!mergedExcl.empty() && ex.first <= mergedExcl.back().second)
					mergedExcl.back().second = std::max(mergedExcl.back().second, ex.second);
				else
					mergedExcl.push_back(ex);
			}

			const bool logMmu = (std::getenv("CEMU_COW_HEATMAP_OUT") && std::getenv("CEMU_COW_HEATMAP_OUT")[0]);
			std::vector<WritableSpan> spans;
			for (MMURange* r : memory_getMMURanges())
			{
				if (!r || !r->isMapped())
					continue;
				const auto id = r->areaId;
				if (id == MMU_MEM_AREA_ID::CODE_CAVE)
				{
					// Track only allocated graphic-pack PatchGroup code caves (e.g. .asm mods
					// storing mutable runtime state in a code cave) while keeping host/online
					// scratch caves excluded.
					const uint64_t caveBase = r->getBase();
					const uint64_t caveEnd = caveBase + static_cast<uint64_t>(r->getSize());
					std::vector<CodeCaveRegion> regions;
					for (const auto& gp : GraphicPack2::GetActiveGraphicPacks())
					{
						if (!gp)
							continue;
						for (PatchGroup* pg : gp->GetPatchGroups())
						{
							if (!pg || !pg->isApplied())
								continue;
							const uint64_t pgBase = pg->getCodeCaveBase();
							const uint64_t pgSize = pg->getCodeCaveSize();
							if (pgBase != 0 && pgSize != 0)
								regions.push_back({pgBase, pgSize});
							// Also cover explicit CODE_CAVE PatchEntryInstruction pages (e.g. mods writing
							// directly to 0x018xxxxx without `.origin = codecave`).
							for (PatchEntry* pe : pg->getPatches())
							{
								auto* instr = dynamic_cast<PatchEntryInstruction*>(pe);
								if (!instr)
									continue;
								const uint64_t va = instr->getRelocatedAddr();
								const uint64_t sz = instr->getSize();
								if (sz != 0 && va >= caveBase && va < caveEnd)
									regions.push_back({va, sz});
							}
						}
					}
					uint64_t totalCaveBytes = 0;
					const size_t mergedCount = CollectCodeCaveSpans(caveBase, caveEnd, regions, mergedExcl, spans, &totalCaveBytes);
					if (mergedCount > 0)
					{
						cemuLog_log(LogType::Force, "[RollbackCow] Tracking {} graphic-pack PatchGroup CODE_CAVE span(s) ({} KiB)",
							mergedCount, totalCaveBytes / 1024u);
					}
					continue;
				}
				if (id == MMU_MEM_AREA_ID::CODE_MAIN ||
					id == MMU_MEM_AREA_ID::CODE_TRAMPOLINE ||
					id == MMU_MEM_AREA_ID::CODE_LOW0 ||
					id == MMU_MEM_AREA_ID::IOSU_PRIVATE)
					continue;
				uint64_t cur = r->getBase();
				const uint64_t end = cur + static_cast<uint64_t>(r->getSize());
				if (logMmu)
				{
					cemuLog_log(LogType::Force, "[RollbackMMU] area={} [0x{:08x}, 0x{:09x}) ({} KiB)",
						static_cast<int>(id), static_cast<uint32_t>(cur), end, r->getSize() / 1024u);
				}
				for (const auto& ex : mergedExcl)
				{
					if (static_cast<uint64_t>(ex.second) <= cur)
						continue;
					if (static_cast<uint64_t>(ex.first) >= end)
						break;
					if (static_cast<uint64_t>(ex.first) > cur)
						spans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(static_cast<uint64_t>(ex.first) - cur)});
					cur = std::max<uint64_t>(cur, ex.second);
				}
				if (cur < end)
					spans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(end - cur)});
			}
			return spans;
		}

		// Global rollback state (only mutated on OSSched[core=0] thread)
		std::atomic<bool> g_active{false};
		std::atomic<bool> g_sessionRunning{false};
		std::atomic<bool> g_resimulating{false};
		std::atomic<bool> g_pendingBoundary{false};
		std::atomic<uint64_t> g_virtualCycles{0};
		uint64_t g_nextVsyncCycle = 0;
		uint64_t g_nextAxCycle = 0;
		uint64_t g_resimFrameStartCycle = 0;
		bool g_resimAxFallbackLoggedThisFrame = false;
		uint64_t g_resimAxFallbackCount = 0;
		uint64_t g_simFrame = 0;
		uint64_t g_bootSwapCount = 0;
		std::atomic<uint64_t> g_simFrameAtomic{0};
		std::atomic<uint64_t> g_lastMatchRamHashAtomic{0};
		std::atomic<uint64_t> g_bootSwapCountAtomic{0};
		std::mutex g_boundaryCvMtx;
		std::condition_variable g_boundaryCv;
		bool g_harnessPaused = false;
		uint64_t g_harnessStepFrames = 0;
		uint64_t g_prevRenderedHostMarker = 0;

		CowTracker g_cow;
		BaseRamSnapshot g_baseRam;
		FrameSnapshot g_baseHle;
		bool g_gameplayLocalMatch = false;
		std::deque<FrameSnapshot> g_history;
		std::vector<FrameSnapshot> g_freeSnapshots;
		std::vector<FrameSnapshot> g_deferredRecycle;

		FrameSnapshot TakeSnapshotSlot()
		{
			if (!g_freeSnapshots.empty())
			{
				FrameSnapshot s = std::move(g_freeSnapshots.back());
				g_freeSnapshots.pop_back();
				return s;
			}
			return FrameSnapshot{};
		}

		void RecycleSnapshotSlot(FrameSnapshot&& s)
		{
			s.threadsSnap.reset();
			s.h264Snap.reset();
			s.fsaSnap.reset();
			g_freeSnapshots.push_back(std::move(s));
		}

		void DrainDeferredRecycle()
		{
			while (!g_deferredRecycle.empty())
			{
				RecycleSnapshotSlot(std::move(g_deferredRecycle.back()));
				g_deferredRecycle.pop_back();
			}
		}

		void ClearHistory()
		{
			DrainDeferredRecycle();
			while (!g_history.empty())
			{
				RecycleSnapshotSlot(std::move(g_history.back()));
				g_history.pop_back();
			}
		}

		void TrimHistory()
		{
			DrainDeferredRecycle();
			bool dropped = false;
			while (g_history.size() > kMaxHistoryFrames)
			{
				RecycleSnapshotSlot(std::move(g_history.front()));
				g_history.pop_front();
				g_cow.DropOldest();
				dropped = true;
			}
			if (dropped && !g_history.empty())
			{
				const uint64_t pruneThreadEpoch = g_history.front().threadEpoch;
				const uint64_t pruneAlarmEpoch = g_history.front().alarmEpoch;
				const uint64_t pinnedBaseThreadEpoch = g_baseRam.IsValid() ? g_baseHle.threadEpoch : 0;
				const uint64_t pinnedBaseAlarmEpoch = g_baseRam.IsValid() ? g_baseHle.alarmEpoch : 0;
				coreinit::Rollback_PruneThreads(pruneThreadEpoch, pinnedBaseThreadEpoch);
				coreinit::Rollback_PruneAlarms(pruneAlarmEpoch, pinnedBaseAlarmEpoch);
			}
		}

		// BrawlOnline / GekkoNet networked rollback state
		RollbackNet g_net;
		std::vector<GekkoAdvanceOp> g_netOps;
		size_t g_netOpCursor = 0;
		GekkoAdvanceOp g_activeNetOp{};
		bool g_hasActiveNetOp = false;
		bool g_netFinishedLogged = false;

		struct ReplayRingEntry
		{
			bool valid = false;
			uint32_t frame = 0;
			uint8_t activeSlotMask = 0;
			uint8_t gcSlotMask = 0;
			PadInput inputs[4]{};
			GameCube::PadStatus gcInputs[4]{};
			uint32_t checksum = 0;
		};
		std::array<ReplayRingEntry, 128> g_replayRing{};
		uint64_t g_replayCommittedNext = 0;
		uint64_t g_replayMaxSavedFrame = 0;
		bool g_replayHaveSaved = false;

		std::mutex g_replayPlayMtx;
		bool g_replayPlaybackActive = false;
		std::atomic<bool> g_replayPlaybackActiveAtomic{ false };
		bool g_gameplayLocalJustEngaged = false;
		uint8_t g_replayPlaybackPortsMask = 0;
		uint8_t g_replayPlaybackGcMask = 0;
		std::vector<ReplayPlaybackFrame> g_replayPlaybackFrames;
		uint32_t g_replayPlaybackMismatches = 0;

		// Self-test / fuzzer state machine (CEMU_ROLLBACK_TEST=1 or CEMU_ROLLBACK_FUZZ=1)
		enum class TestPhase : uint8_t
		{
			Off,
			WaitingStart,
			RunA,          // 8 frames baseline -> capture hashes + ref pages
			RunBVerify,    // Restore S0, re-run 8 frames identical inputs -> assert bit-exact
			RunCDiverge,   // Restore S0, re-run 8 frames divergent inputs -> assert different & stable
			StressLoop,    // Continuous 4-frame rollback every 12 frames for 30 rollbacks
			FuzzLoop,      // Randomized multi-depth + chained rollback soak & bit-exactness fuzzer
			Done,
		};

		struct FuzzState
		{
			bool enabled = false;
			bool noRollback = false;
			bool verify = true;
			uint64_t targetFrames = 1200;
			uint64_t rngState = 0x534D41534834ULL;
			uint32_t maxDepth = 8;
			uint32_t chainPct = 25;
			uint64_t nextRollbackFrame = 24;

			// Active rollback tracking
			bool inRollback = false;
			uint64_t rbOriginFrame = 0;
			uint64_t rbStartNs = 0;
			uint32_t rbDepth = 0;
			bool rbWillChain = false;
			uint64_t rbChainTriggerFrame = 0;
			uint32_t rbChainTargetDepth = 0;
			uint64_t refRamHash = 0;
			uint64_t refIncHash = 0;
			uint64_t refThrHash = 0;
			uint64_t refVcyc = 0;
			uint32_t refGpChk = 0;
			uint64_t gpVerifyPassed = 0;
			uint64_t gpVerifyFailed = 0;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPages;

			// Stats
			uint64_t totalRollbacks = 0;
			uint64_t chainedRollbacks = 0;
			uint64_t verifyPassed = 0;
			uint64_t verifyFailed = 0;
			uint64_t incHashMismatches = 0;
			uint64_t depthCounts[16]{};
			std::vector<double> depthResimMs[16];
			std::vector<uint64_t> checkpoints;

			uint64_t NextRng() noexcept
			{
				uint64_t x = rngState;
				x ^= x >> 12;
				x ^= x << 25;
				x ^= x >> 27;
				rngState = x;
				return x * 2685821657736338717ULL;
			}
		};

		struct TestState
		{
			TestPhase phase = TestPhase::Off;
			uint64_t startBootFrame = 3450;
			uint64_t baseSimFrame = 0;
			uint64_t hashRamA = 0;
			uint64_t hashThrA = 0;
			uint64_t hashRamA1 = 0;
			uint64_t hashThrA1 = 0;
			uint64_t vcycA1 = 0;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPagesA;
			std::unordered_map<uint32_t, std::vector<uint8_t>> refPagesA1;
			uint64_t resimTargetFrame = 0;
			uint64_t stressFramesDone = 0;
			uint64_t stressRollbacksDone = 0;
			bool divergeInput = false;

			std::vector<double> saveMs;
			std::vector<double> saveCowMs;
			std::vector<double> saveHleMs;
			std::vector<double> restoreMs;
			std::vector<double> restoreCowMs;
			std::vector<double> restoreHleMs;
			std::vector<double> resim4Ms;
			std::vector<double> resimFrameMs[4];
			std::vector<double> render1GpuWaitMs;
			std::vector<double> preRestoreGpuWaitMs;
			uint64_t compiledAtStressStart = 0;
			std::vector<size_t> dirtyPages;
			std::vector<size_t> bytesLogged;
			std::vector<uint32_t> faults;
			uint64_t resimStartNs = 0;
			uint64_t resimPrevFrameNs = 0;
			uint32_t resimFrameIdx = 0;
			double lastGpuWaitMs = 0.0;
		};

		TestState g_test;
		FuzzState g_fuzz;

		void InitConfigOnce()
		{
			static bool inited = false;
			if (inited)
				return;
			inited = true;
			if (g_net.InitFromEnv())
				return;
			const char* fuzzEnv = std::getenv("CEMU_ROLLBACK_FUZZ");
			if (fuzzEnv && fuzzEnv[0] != '\0' && fuzzEnv[0] != '0')
			{
				g_fuzz.enabled = true;
				g_test.phase = TestPhase::WaitingStart;
				if (const char* sf = std::getenv("CEMU_ROLLBACK_START_FRAME"); sf && *sf)
					g_test.startBootFrame = std::strtoull(sf, nullptr, 10);
				if (const char* ff = std::getenv("CEMU_ROLLBACK_FUZZ_FRAMES"); ff && *ff)
					g_fuzz.targetFrames = std::strtoull(ff, nullptr, 10);
				if (const char* sd = std::getenv("CEMU_ROLLBACK_FUZZ_SEED"); sd && *sd)
				{
					const uint64_t s = std::strtoull(sd, nullptr, 0);
					if (s != 0)
						g_fuzz.rngState = s;
				}
				if (const char* md = std::getenv("CEMU_ROLLBACK_FUZZ_MAX_DEPTH"); md && *md)
					g_fuzz.maxDepth = static_cast<uint32_t>(std::clamp(std::atoi(md), 1, 15));
				if (const char* cp = std::getenv("CEMU_ROLLBACK_FUZZ_CHAIN_PCT"); cp && *cp)
					g_fuzz.chainPct = static_cast<uint32_t>(std::clamp(std::atoi(cp), 0, 100));
				if (const char* vf = std::getenv("CEMU_ROLLBACK_FUZZ_VERIFY"); vf && vf[0] == '0')
					g_fuzz.verify = false;
				if (const char* nr = std::getenv("CEMU_ROLLBACK_FUZZ_NO_ROLLBACK"); nr && nr[0] && nr[0] != '0')
					g_fuzz.noRollback = true;
				if (const char* ck = std::getenv("CEMU_ROLLBACK_CHECKPOINT_FRAMES"); ck && *ck)
				{
					const char* p = ck;
					while (*p)
					{
						char* end = nullptr;
						const unsigned long long f = std::strtoull(p, &end, 10);
						if (end != p)
							g_fuzz.checkpoints.push_back(static_cast<uint64_t>(f));
						if (!end || *end == '\0')
							break;
						p = end + 1;
					}
				}
				return;
			}
			const char* testEnv = std::getenv("CEMU_ROLLBACK_TEST");
			if (testEnv && testEnv[0] != '\0' && testEnv[0] != '0')
			{
				g_test.phase = TestPhase::WaitingStart;
				if (const char* sf = std::getenv("CEMU_ROLLBACK_START_FRAME"); sf && *sf)
					g_test.startBootFrame = std::strtoull(sf, nullptr, 10);
			}
		}

		uint32_t ConvertProButtonsToVpad(uint32_t p) noexcept
		{
			uint32_t v = 0;
			if (p & 0x0010u) v |= 0x8000u; // A
			if (p & 0x0040u) v |= 0x4000u; // B
			if (p & 0x0008u) v |= 0x2000u; // X
			if (p & 0x0020u) v |= 0x1000u; // Y
			if (p & 0x2000u) v |= 0x0020u; // L
			if (p & 0x0200u) v |= 0x0010u; // R
			if (p & 0x0080u) v |= 0x0080u; // ZL
			if (p & 0x0004u) v |= 0x0040u; // ZR
			if (p & 0x0400u) v |= 0x0008u; // PLUS
			if (p & 0x1000u) v |= 0x0004u; // MINUS
			if (p & 0x0001u) v |= 0x0200u; // UP
			if (p & 0x4000u) v |= 0x0100u; // DOWN
			if (p & 0x0002u) v |= 0x0800u; // LEFT
			if (p & 0x8000u) v |= 0x0400u; // RIGHT
			return v;
		}

		std::atomic<int> g_liveDelayOverride{ -1 };

		PadInput SampleLocalNetInput(uint64_t frameIdx, double subframePhase)
		{
			PadInput out{};
			if (RollbackHarness::TryGetInjectedPad(g_net.LocalPlayer(), frameIdx, out))
				return out;
			if (g_net.TryReadLocalScriptInput(frameIdx, subframePhase, out))
				return out;
			if (g_net.IsSlotGC(g_net.LocalPlayer()))
			{
				GameCube::PadStatus gc{};
				if (RollbackHarness::TryGetInjectedGCPad(g_net.LocalPlayer(), frameIdx, gc))
				{
					out.hasRawGC = true;
					out.rawGC = gc;
					return out;
				}
				if (nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(g_net.GcLocalPort(), gc, true))
				{
					out.hasRawGC = true;
					out.rawGC = gc;
					return out;
				}
				out.hasRawGC = true;
				out.rawGC = GameCube::PadStatus::Neutral();
				return out;
			}
			const auto activeSrc = OnlinePlugin::GetActiveLocalPadSource();
			auto sampleVpad0 = [&]() -> bool {
				if (const auto controller = InputManager::instance().get_vpad_controller(0))
				{
					VPADStatus_t st{};
					BtnRepeat dummyRepeat{};
					controller->VPADRead(st, dummyRepeat);
					out.buttons = static_cast<uint32_t>(st.hold) & 0xFFFFu;
					out.lx = static_cast<float>(st.leftStick.x);
					out.ly = static_cast<float>(st.leftStick.y);
					out.rx = static_cast<float>(st.rightStick.x);
					out.ry = static_cast<float>(st.rightStick.y);
					return true;
				}
				return false;
			};
			auto sampleWpad0 = [&]() -> bool {
				if (const auto controller = InputManager::instance().get_wpad_controller(0))
				{
					KPADStatus_t ks{};
					BtnRepeat dummyRepeat{};
					controller->KPADRead(ks, dummyRepeat);
					if (ks.devType == kWAPDevClassic)
					{
						out.buttons = ConvertProButtonsToVpad(ks.ex_status.cl.hold);
						out.lx = static_cast<float>(ks.ex_status.cl.lstick.x);
						out.ly = static_cast<float>(ks.ex_status.cl.lstick.y);
						out.rx = static_cast<float>(ks.ex_status.cl.rstick.x);
						out.ry = static_cast<float>(ks.ex_status.cl.rstick.y);
					}
					else
					{
						out.buttons = ConvertProButtonsToVpad(ks.ex_status.uc.hold);
						out.lx = static_cast<float>(ks.ex_status.uc.lstick.x);
						out.ly = static_cast<float>(ks.ex_status.uc.lstick.y);
						out.rx = static_cast<float>(ks.ex_status.uc.rstick.x);
						out.ry = static_cast<float>(ks.ex_status.uc.rstick.y);
					}
					return true;
				}
				return false;
			};
			if (activeSrc == OnlinePlugin::LocalPadSource::Kpad)
			{
				if (!sampleWpad0())
					sampleVpad0();
			}
			else
			{
				if (!sampleVpad0())
					sampleWpad0();
			}
			return out;
		}

		void CaptureHleBlobs(FrameSnapshot& snap)
		{
			snap.threadEpoch = coreinit::Rollback_CaptureThreads(snap.threadsSnap);
			snap.alarmEpoch = coreinit::Rollback_CaptureAlarms(snap.alarmsBlob);
			GX2::Rollback_CaptureState(snap.gx2Blob);
			TCL::Rollback_CaptureState(snap.tclBlob);
			snd_core::Rollback_CaptureState(snap.audioBlob);
			vpad::Rollback_CaptureState(snap.vpadBlob);
			padscore::Rollback_CaptureState(snap.padscoreBlob);
			nsyshid::Rollback_CaptureState(snap.hidBlob);
			nn::hpad::Rollback_CaptureState(snap.hpadBlob);
			LatteTiming_CaptureRollbackState(snap.latteTimingBlob);
			snap.h264Snap = H264::Rollback_CaptureState();
			snap.fsaSnap = iosu::fsa::Rollback_CaptureState();
		}

		void RestoreHleBlobsHostState(const FrameSnapshot& snap)
		{
			coreinit::Rollback_RestoreThreadsHostState(snap.threadsSnap);
			coreinit::Rollback_RestoreAlarms(snap.alarmsBlob);
			GX2::Rollback_RestoreState(snap.gx2Blob);
			TCL::Rollback_RestoreState(snap.tclBlob);
			snd_core::Rollback_RestoreState(snap.audioBlob);
			vpad::Rollback_RestoreState(snap.vpadBlob);
			padscore::Rollback_RestoreState(snap.padscoreBlob);
			nsyshid::Rollback_RestoreState(snap.hidBlob);
			nn::hpad::Rollback_RestoreState(snap.hpadBlob);
			LatteTiming_RestoreRollbackState(snap.latteTimingBlob);
			H264::Rollback_RestoreState(snap.h264Snap);
			iosu::fsa::Rollback_RestoreState(snap.fsaSnap);
		}

		void RestoreHleBlobs(const FrameSnapshot& snap)
		{
			RestoreHleBlobsHostState(snap);
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		}

		bool OverlapHleEnabled()
		{
			static const bool enabled = [] {
				const char* v = std::getenv("CEMU_COW_OVERLAP_HLE");
				return !(v && v[0] == '0');
			}();
			return enabled;
		}

		void CaptureSnapshot(FrameSnapshot& snap, int32_t coreIndex, bool captureMemoryDelta)
		{
			const uint64_t t0 = NowNs();
			snap.simFrame = g_simFrame;
			snap.coreIndex = coreIndex;
			snap.virtualCycles = g_virtualCycles.load(std::memory_order_relaxed);
			snap.nextVsyncCycle = g_nextVsyncCycle;
			snap.nextAxCycle = g_nextAxCycle;
			snap.decStart = ppcMainThreadDECCycleStart;
			snap.decValue = ppcMainThreadDECCycleValue;
			snap.cyclesSince2000Timer = ppcCyclesSince2000TimerClock;

			const bool logProf = (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify) && g_simFrame <= 3;
			CowSnapshotProfile cowProf{};
			double hleMs = 0.0;

			if (captureMemoryDelta)
			{
				const bool isResim = g_resimulating.load(std::memory_order_relaxed);
				// Compute incremental full-RAM XOR hash only when a consumer needs it (determinism verify /
				// fuzz verify / non-plugin generic netplay). StressLoop and gameplay-checksum plugins skip it.
				const bool needRamHash =
					g_test.phase == TestPhase::RunA ||
					g_test.phase == TestPhase::RunBVerify ||
					g_test.phase == TestPhase::RunCDiverge ||
					(g_test.phase == TestPhase::FuzzLoop && g_fuzz.verify) ||
					(g_net.IsConnected() && !OnlinePlugin::IsGameplayRollbackEnabled());
				if (OverlapHleEnabled())
				{
					snap.cowSnapId = g_cow.Snapshot(&cowProf, [&]() {
						const uint64_t th0 = NowNs();
						CaptureHleBlobs(snap);
						hleMs = static_cast<double>(NowNs() - th0) / 1e6;
					}, isResim, needRamHash);
				}
				else
				{
					snap.cowSnapId = g_cow.Snapshot(&cowProf, {}, isResim, needRamHash);
					const uint64_t th0 = NowNs();
					CaptureHleBlobs(snap);
					hleMs = static_cast<double>(NowNs() - th0) / 1e6;
				}
				if (logProf)
				{
					cemuLog_log(LogType::Force,
						"[RollbackProf] hot={} unsh={} faults={} dirtyPg={} gran={} ({:.1f} KiB) cow={:.3f}ms (fin={:.3f} unshH={:.3f} set={:.3f} prom={:.3f}) hle={:.3f}ms",
						cowProf.hotPages, cowProf.openUnshadowed, cowProf.faultsSincePrev,
						cowProf.dirtyPages, cowProf.dirtyGranules, static_cast<double>(cowProf.bytesLogged) / 1024.0,
						cowProf.totalMs, cowProf.finalizeMs, cowProf.unshadowedHashMs, cowProf.settleMs, cowProf.promoteMs, hleMs);
				}
			}
			else
			{
				snap.cowSnapId = g_cow.CurrentSnapId();
				const uint64_t th0 = NowNs();
				CaptureHleBlobs(snap);
				hleMs = static_cast<double>(NowNs() - th0) / 1e6;
			}

			const bool recordLiveNet = g_net.IsConnected() && g_test.saveMs.size() < 4096;
			if (captureMemoryDelta && (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop || recordLiveNet) && !g_resimulating.load(std::memory_order_relaxed))
			{
				g_test.saveMs.push_back(static_cast<double>(NowNs() - t0) / 1e6);
				g_test.saveCowMs.push_back(cowProf.totalMs);
				g_test.saveHleMs.push_back(hleMs);
				g_test.dirtyPages.push_back(cowProf.dirtyPages);
				g_test.bytesLogged.push_back(cowProf.bytesLogged);
				g_test.faults.push_back(cowProf.faultsSincePrev);
			}
		}

		bool RestoreToFrame(uint64_t targetSimFrame, int32_t& coreIndexOut, bool liveCleanHint = true)
		{
			if (g_history.empty())
				return false;
			size_t targetIdx = g_history.size();
			for (size_t i = 0; i < g_history.size(); ++i)
			{
				if (g_history[i].simFrame == targetSimFrame)
				{
					targetIdx = i;
					break;
				}
			}
			if (targetIdx >= g_history.size())
				return false;

			// Ensure async GPU execution is fully idle before rewinding guest RAM.
			// Abort remaining unexecuted draws/present of the abandoned frame so LatteThread drains immediately.
			// If a GPU->guest-RAM write occurred before or during the drain (e.g. occlusion query / readback),
			// it may have mutated an already-hot page after the latest snapshot without triggering a CoW fault,
			// so force a full hot-page restore instead of the liveClean fast path.
			const bool gpuWroteBeforeDrain = TCL::Rollback_ConsumeFrameHasGpuGuestWrite();
			const uint64_t tgpu0 = NowNs();
			TCL::Rollback_WaitGpuIdle(true);
			const double preRestoreGpuMs = static_cast<double>(NowNs() - tgpu0) / 1e6;
			const bool gpuWroteDuringDrain = TCL::Rollback_ConsumeFrameHasGpuGuestWrite();
			g_prevRenderedHostMarker = 0;

			const uint64_t t0 = NowNs();
			const FrameSnapshot& snap = g_history[targetIdx];
			CowRestoreProfile cowProf{};
			double hleMs = 0.0;

			// Overlap pure-host HLE restore (fibers, Poyo state, alarms, GX2, TCL, audio, input, H264, FSA)
			// on part 0 concurrently with helper threads rewinding guest RAM! Then rebuild guest-RAM-dependent
			// g_coreRunQueueThreadCount[0..2] (~0.5us) once guest RAM is restored.
			const bool effectiveLiveClean = liveCleanHint && !gpuWroteBeforeDrain && !gpuWroteDuringDrain;
			auto restoreHostAlongside = [&]() {
				const uint64_t th0 = NowNs();
				g_simFrame = snap.simFrame;
				coreIndexOut = snap.coreIndex;
				g_virtualCycles.store(snap.virtualCycles, std::memory_order_relaxed);
				g_nextVsyncCycle = snap.nextVsyncCycle;
				g_nextAxCycle = snap.nextAxCycle;
				ppcMainThreadDECCycleStart = snap.decStart;
				ppcMainThreadDECCycleValue = snap.decValue;
				ppcCyclesSince2000TimerClock = snap.cyclesSince2000Timer;
				RestoreHleBlobsHostState(snap);
				hleMs = static_cast<double>(NowNs() - th0) / 1e6;
			};
			if (OverlapHleEnabled())
			{
				if (!g_cow.Restore(snap.cowSnapId, effectiveLiveClean, &cowProf, restoreHostAlongside))
					return false;
				coreinit::Rollback_RebuildCoreRunQueueCounts();
			}
			else
			{
				if (!g_cow.Restore(snap.cowSnapId, effectiveLiveClean, &cowProf))
					return false;
				restoreHostAlongside();
				coreinit::Rollback_RebuildCoreRunQueueCounts();
			}

			// Defer snapshot slot teardown off the restore critical path (drained on next TrimHistory).
			while (g_history.size() > targetIdx + 1)
			{
				g_deferredRecycle.push_back(std::move(g_history.back()));
				g_history.pop_back();
			}

			const double ms = static_cast<double>(NowNs() - t0) / 1e6;
			const bool recordLiveRestore = g_net.IsConnected() && g_test.restoreMs.size() < 4096;
			if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop || recordLiveRestore)
			{
				g_test.restoreMs.push_back(ms);
				g_test.restoreCowMs.push_back(cowProf.totalMs);
				g_test.restoreHleMs.push_back(hleMs);
				g_test.preRestoreGpuWaitMs.push_back(preRestoreGpuMs);
			}
			return true;
		}

		double Pct(std::vector<double> v, double q)
		{
			if (v.empty()) return 0.0;
			std::sort(v.begin(), v.end());
			return v[static_cast<size_t>(std::min<double>(v.size() - 1, q * (v.size() - 1) + 0.5))];
		}
		double Mean(const std::vector<double>& v)
		{
			if (v.empty()) return 0.0;
			double s = 0;
			for (double x : v) s += x;
			return s / v.size();
		}
	}

	bool IsEnabled()
	{
		static const bool enabled = [] {
			const char* a = std::getenv("CEMU_ROLLBACK");
			const char* b = std::getenv("CEMU_ROLLBACK_TEST");
			const char* c = std::getenv("CEMU_NET_PEER");
			const char* d = std::getenv("CEMU_ROLLBACK_FUZZ");
			const char* e = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
			const char* f = std::getenv("CEMU_SMASH4_GP_TEST");
			return LaunchSettings::HasBrawlOnlineRollbackMode() ||
			       LaunchSettings::GetHarnessPort().has_value() ||
			       (a && a[0] && a[0] != '0') || (b && b[0] && b[0] != '0') || (c && c[0]) ||
			       (d && d[0] && d[0] != '0') || (e && e[0] && e[0] != '0') || (f && f[0] && f[0] != '0');
		}();
		return enabled;
	}

	bool IsNetEnabled()
	{
		static const bool netEnabled = [] {
			const char* c = std::getenv("CEMU_NET_PEER");
			return LaunchSettings::HasBrawlOnlineRollbackMode() || (c && c[0] != '\0');
		}();
		return netEnabled;
	}

	bool IsNetConnected()
	{
		return g_net.IsConnected();
	}

	bool IsSessionRunning()
	{
		return g_sessionRunning.load(std::memory_order_relaxed);
	}

	int GetLocalPlayerSlot()
	{
		return g_net.LocalPlayer();
	}

	int GetNetNumPlayers()
	{
		return g_net.NumPlayers();
	}

	uint8_t GetNetActiveSlotMask()
	{
		return g_net.ActiveSlotMask();
	}

	bool IsGCMode()
	{
		return g_net.IsGCMode();
	}

	uint8_t GetGCModeSlotMask()
	{
		return g_net.GcSlotMask();
	}

	uint32_t GetLocalGCPhysicalPort()
	{
		return g_net.GcLocalPort();
	}

	int GetEffectiveInputDelay()
	{
		const int live = g_liveDelayOverride.load(std::memory_order_acquire);
		if (live >= 0)
			return std::clamp(live, 0, 9);
		if (const char* envDelay = std::getenv("CEMU_NET_DELAY"); envDelay && envDelay[0])
			return std::clamp(std::atoi(envDelay), 0, 9);
		if (const auto cliDelay = LaunchSettings::GetInputDelay(); cliDelay.has_value())
			return std::clamp(*cliDelay, 0, 9);
		return std::clamp<int>(GetConfig().rollback_input_delay.GetValue(), 0, 9);
	}

	void SetUserInputDelay(int delay)
	{
		const int clamped = std::clamp(delay, 0, 9);
		GetConfig().rollback_input_delay = clamped;
		g_liveDelayOverride.store(clamped, std::memory_order_release);
		g_net.SetInputDelay(clamped);
	}

	bool ShouldDeliverHostRumbleForSlot(int guestRollbackSlot)
	{
		if (IsResimulating())
			return false;
		if (g_net.IsConnected())
			return guestRollbackSlot == g_net.LocalPlayer();
		return true;
	}

	uint64_t GetDeterministicRtcSecondsSince2000()
	{
		InitConfigOnce();
		const uint64_t unixSec = g_net.SessionRtc();
		constexpr uint64_t kEpoch2000Unix = 946684800ULL;
		return (unixSec > kEpoch2000Unix) ? (unixSec - kEpoch2000Unix) : 820454400ULL;
	}

	void InitDeterministicBootClock()
	{
		const char* db = std::getenv("CEMU_ROLLBACK_DETERMINISTIC_BOOT");
		const bool detBoot = (db && db[0] && db[0] != '0');
		if (!IsNetEnabled() && !detBoot && !LaunchSettings::GetHarnessPort().has_value())
			return;
		InitConfigOnce();
		constexpr uint64_t kBootStartCycles = 1'000'000'000ULL;
		g_virtualCycles.store(kBootStartCycles, std::memory_order_relaxed);
		g_nextVsyncCycle = kBootStartCycles + kVsyncPeriodCycles;
		g_nextAxCycle = kBootStartCycles + kAxPeriodCycles;
		g_resimFrameStartCycle = kBootStartCycles;
		g_resimAxFallbackLoggedThisFrame = false;
		g_active.store(true, std::memory_order_seq_cst);
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
		cemuLog_log(LogType::Force, "[RollbackNet] Deterministic boot clock armed from frame 0 (startBootFrame={})",
			g_net.StartBootFrame());
	}

	bool IsActive()
	{
		return g_active.load(std::memory_order_relaxed);
	}

	bool IsResimulating()
	{
		return g_resimulating.load(std::memory_order_relaxed);
	}

	bool IsSkipDspOnResimEnabled()
	{
		static const int s_envOverride = []() -> int {
			const char* v = std::getenv("CEMU_ROLLBACK_SKIP_DSP");
			if (!v || !v[0])
				return -1; // not explicitly set; defer to active game profile
			return (v[0] != '0') ? 1 : 0;
		}();
		if (s_envOverride >= 0)
			return s_envOverride != 0;
		return RollbackGameOpt::ShouldSkipDspOnResim();
	}

	void EnsureWritable(void* ptr, size_t size)
	{
		g_cow.EnsureWritableRange(ptr, size);
	}

	uint64_t GetVirtualCycles()
	{
		return g_virtualCycles.load(std::memory_order_relaxed);
	}

	void AdvanceExecutedCycles(uint64_t coreCycles)
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		g_virtualCycles.fetch_add(coreCycles, std::memory_order_relaxed);
	}

	namespace
	{
		inline bool ShouldSkipAxNow(uint64_t cur)
		{
			if (!IsSkipDspOnResimEnabled() || !g_resimulating.load(std::memory_order_relaxed))
				return false;
			if (cur > g_resimFrameStartCycle && (cur - g_resimFrameStartCycle) >= kResimSkipAxMaxCycles)
				return false;
			return true;
		}
	}

	void AdvanceIdleToNextEvent(uint64_t soonestAlarmTimerTick)
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		const uint64_t cur = g_virtualCycles.load(std::memory_order_relaxed);
		const bool skipAx = ShouldSkipAxNow(cur);
		uint64_t target = skipAx ? g_nextVsyncCycle : std::min(g_nextVsyncCycle, g_nextAxCycle);
		if (skipAx)
		{
			const uint64_t axFallbackCycle = g_resimFrameStartCycle + kResimSkipAxMaxCycles;
			if (axFallbackCycle > cur && axFallbackCycle < target)
				target = axFallbackCycle;
		}
		const uint64_t hidCycle = nsyshid::Rollback_GetSoonestEventCycle();
		if (hidCycle < target)
			target = hidCycle;
		if (soonestAlarmTimerTick != std::numeric_limits<uint64_t>::max() &&
			soonestAlarmTimerTick >= ppcCyclesSince2000TimerClock)
		{
			const uint64_t alarmSystemTicks = soonestAlarmTimerTick - ppcCyclesSince2000TimerClock;
			if (alarmSystemTicks < (std::numeric_limits<uint64_t>::max() / kTimerDiv))
			{
				const uint64_t alarmCycle = alarmSystemTicks * kTimerDiv;
				if (alarmCycle < target)
					target = alarmCycle;
			}
		}
		if (target <= cur)
			target = cur + 2000ULL;
		g_virtualCycles.store(target, std::memory_order_relaxed);
	}

	void TickDeterministicEvents()
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		const uint64_t cur = g_virtualCycles.load(std::memory_order_relaxed);
		const bool wantSkipAx = IsSkipDspOnResimEnabled() && g_resimulating.load(std::memory_order_relaxed);
		const bool skipAx = ShouldSkipAxNow(cur);
		if (skipAx)
		{
			// Keep AX schedule aligned with virtual time without queueing AX/DSP work during silent resim.
			while (cur >= g_nextAxCycle)
				g_nextAxCycle += kAxPeriodCycles;
		}
		else if (cur >= g_nextAxCycle)
		{
			if (wantSkipAx)
			{
				// Stall-breaker tripped: avoid firing a multi-tick catch-up burst on the first fallback tick.
				while (g_nextAxCycle + kAxPeriodCycles <= cur)
					g_nextAxCycle += kAxPeriodCycles;
				if (!g_resimAxFallbackLoggedThisFrame)
				{
					g_resimAxFallbackLoggedThisFrame = true;
					g_resimAxFallbackCount++;
					if (g_resimAxFallbackCount <= 8 || (g_resimAxFallbackCount & (g_resimAxFallbackCount - 1)) == 0)
					{
						cemuLog_log(LogType::Force,
							"[Rollback] SKIP_DSP stall breaker triggered on simFrame={} (elapsed={:.1f}ms, count={}); yielding AX tick to unblock audio wait",
							g_simFrame,
							static_cast<double>(cur - g_resimFrameStartCycle) * 1000.0 / static_cast<double>(kCoreClock),
							g_resimAxFallbackCount);
					}
				}
			}
			g_nextAxCycle += kAxPeriodCycles;
			snd_core::AXOut_updateDeterministic();
		}
		if (cur >= g_nextVsyncCycle)
		{
			g_nextVsyncCycle += kVsyncPeriodCycles;
			LatteTiming_signalVsync();
		}
		nsyshid::Rollback_TickDeterministic(cur);
		coreinit::alarm_update();
	}

	void MarkFrameBoundary()
	{
		g_pendingBoundary.store(true, std::memory_order_release);
	}

	bool HasPendingBoundary()
	{
		return g_pendingBoundary.load(std::memory_order_acquire);
	}

	uint64_t GetSimFrame()
	{
		return g_simFrameAtomic.load(std::memory_order_acquire);
	}

	uint64_t GetBootSwapCount()
	{
		return g_bootSwapCountAtomic.load(std::memory_order_acquire);
	}

	bool WaitForBootFrame(uint64_t targetFrame, uint64_t timeoutMs)
	{
		std::unique_lock lk(g_boundaryCvMtx);
		return g_boundaryCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
			return g_bootSwapCountAtomic.load(std::memory_order_acquire) >= targetFrame;
		});
	}

	void SetHarnessPaused(bool paused)
	{
		std::lock_guard lk(g_boundaryCvMtx);
		g_harnessPaused = paused;
		if (!paused)
			g_harnessStepFrames = 0;
		g_boundaryCv.notify_all();
	}

	bool IsHarnessPaused()
	{
		std::lock_guard lk(g_boundaryCvMtx);
		return g_harnessPaused;
	}

	void RequestHarnessFrameAdvance(uint64_t frames)
	{
		std::lock_guard lk(g_boundaryCvMtx);
		g_harnessStepFrames += frames;
		g_boundaryCv.notify_all();
	}

	void NotifyBrawlOnlineRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
	                                  const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed)
	{
		g_net.UpdateRoomMembers(localSlot, members, mmHost, mmPort, token, probed);
	}

	void NotifyBrawlOnlineInputDelay(int delay)
	{
		const int clamped = std::clamp(delay, 0, 9);
		g_liveDelayOverride.store(clamped, std::memory_order_release);
		g_net.SetInputDelay(clamped);
	}

	void NotifyBrawlOnlineController(const std::string& controller)
	{
		g_net.SetControllerMode(controller);
	}

	void NotifyBrawlOnlineRoomLeft()
	{
		g_net.StopSession();
	}

	std::string GetBrawlOnlineProbeState()
	{
		return g_net.ProbeState();
	}

	std::optional<std::string> HarnessNetplayHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int delay, bool gcMode, uint64_t startBootFrame)
	{
		InitConfigOnce();
		return g_net.ConfigureDirectHost(localPort, peerHost, peerPort, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> HarnessNetplayJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int slot, int delay, bool gcMode, uint64_t startBootFrame)
	{
		InitConfigOnce();
		return g_net.ConfigureDirectJoin(localPort, peerHost, peerPort, slot, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> HarnessNetplayStart()
	{
		return g_net.RequestDirectStart();
	}

	void HarnessNetplayLeave()
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		g_net.StopSession();
		g_sessionRunning.store(false, std::memory_order_release);
		g_hasActiveNetOp = false;
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
	}

	void FillHarnessNetplayStatus(picojson::object& out)
	{
		out = g_net.BuildNetplayStatusJson();
	}

	void FillHarnessRollbackTimings(picojson::object& out)
	{
		out["save_ms_p50"] = picojson::value(Pct(g_test.saveMs, 0.50));
		out["save_ms_p95"] = picojson::value(Pct(g_test.saveMs, 0.95));
		out["save_ms_mean"] = picojson::value(Mean(g_test.saveMs));
		out["save_samples"] = picojson::value(static_cast<double>(g_test.saveMs.size()));
		out["restore_ms_p50"] = picojson::value(Pct(g_test.restoreMs, 0.50));
		out["restore_ms_p95"] = picojson::value(Pct(g_test.restoreMs, 0.95));
		out["restore_ms_mean"] = picojson::value(Mean(g_test.restoreMs));
		out["restore_samples"] = picojson::value(static_cast<double>(g_test.restoreMs.size()));
		out["hot_pages"] = picojson::value(static_cast<double>(g_cow.HotPageCount()));
		out["opt_level"] = picojson::value(static_cast<double>(RollbackGameOpt::GetActiveOptLevel()));
	}

	void ShutdownAll()
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		OnlinePlugin::Shutdown();
		g_baseRam.Clear();
		g_net.Shutdown();
		RollbackHarness::Shutdown();
		BrawlOnline::Shutdown();
	}

	bool CaptureBaseSnapshot(int32_t coreIndex)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		const uint64_t t0 = NowNs();
		// Freeze virtual clock and async host VSync/AX timers BEFORE draining GPU and copying RAM/HLE,
		// otherwise LatteThread / host timers can mutate flip counters or queues mid-capture.
		const bool wasActive = g_active.load(std::memory_order_relaxed);
		const uint64_t nowCycles = wasActive
			? g_virtualCycles.load(std::memory_order_relaxed)
			: PPCTimer_getFromRDTSC();
		if (!wasActive)
		{
			g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
			g_nextAxCycle = nowCycles + kAxPeriodCycles;
			g_active.store(true, std::memory_order_seq_cst);
		}
		struct ScopedRestoreActive
		{
			bool restore = false;
			~ScopedRestoreActive()
			{
				if (restore)
				{
					PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
					g_active.store(false, std::memory_order_seq_cst);
				}
			}
		} restoreActiveGuard{ !wasActive };

		TCL::Rollback_WaitGpuIdle();
		RollbackGameOpt::OnRollbackArmed();
		if (PoyoBridge::IsEnabled())
		{
			PoyoBridge::WaitForPrecompile();
			PoyoBridge::InstallResimSkipHooks();
		}

		g_baseHle = FrameSnapshot{};
		g_baseHle.simFrame = 0;
		g_baseHle.coreIndex = coreIndex;
		g_baseHle.virtualCycles = nowCycles;
		g_baseHle.nextVsyncCycle = g_nextVsyncCycle;
		g_baseHle.nextAxCycle = g_nextAxCycle;
		g_baseHle.decStart = ppcMainThreadDECCycleStart;
		g_baseHle.decValue = ppcMainThreadDECCycleValue;
		g_baseHle.cyclesSince2000Timer = ppcCyclesSince2000TimerClock;
		bool ok = false;
		try
		{
			CaptureHleBlobs(g_baseHle);
			ok = g_baseRam.Capture(memory_base, CollectWritableSpans());
		}
		catch (const std::bad_alloc& e)
		{
			g_baseHle = FrameSnapshot{};
			cemuLog_log(LogType::Force, "[RollbackBase] CaptureBaseSnapshot failed: out of memory ({})", e.what());
			ok = false;
		}
		catch (const std::exception& e)
		{
			g_baseHle = FrameSnapshot{};
			cemuLog_log(LogType::Force, "[RollbackBase] CaptureBaseSnapshot failed with exception: {}", e.what());
			ok = false;
		}
		if (restoreActiveGuard.restore)
		{
			PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			g_active.store(false, std::memory_order_seq_cst);
			restoreActiveGuard.restore = false;
		}
		if (!ok)
			return false;

		const double ms = static_cast<double>(NowNs() - t0) / 1e6;
		cemuLog_log(LogType::Force, "[RollbackBase] Captured immutable BaseSnapshot in {:.2f} ms ({} non-zero pages, {:.1f} MiB, threads={} B)",
			ms, g_baseRam.SavedPageCount(), static_cast<double>(g_baseRam.SavedBytes()) / (1024.0 * 1024.0),
			coreinit::Rollback_GetThreadsSnapshotBytes(g_baseHle.threadsSnap));
		return true;
	}

	bool HasBaseSnapshot()
	{
		return g_baseRam.IsValid();
	}

	bool RestoreBaseSnapshot(int32_t& coreIndex)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		if (!g_baseRam.IsValid())
			return false;

		const uint64_t t0 = NowNs();
		// Stop any active per-match CoW tracker before restoring the base RAM image.
		g_gameplayLocalMatch = false;
		g_sessionRunning.store(false, std::memory_order_release);
		g_resimulating.store(false, std::memory_order_release);
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		g_hasActiveNetOp = false;
		g_netOps.clear();
		g_netOpCursor = 0;
		ClearHistory();
		if (g_cow.IsArmed())
			g_cow.Shutdown();

		// Drain async GPU work (aborting pending draws of the abandoned frame).
		TCL::Rollback_WaitGpuIdle(true);
		g_prevRenderedHostMarker = 0;

		size_t restoredPages = 0;
		size_t zeroedPages = 0;
		try
		{
			if (!g_baseRam.Restore(memory_base, &restoredPages, &zeroedPages))
				return false;
		}
		catch (const std::bad_alloc& e)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] RestoreBaseSnapshot failed: out of memory ({})", e.what());
			return false;
		}
		catch (const std::exception& e)
		{
			cemuLog_log(LogType::Force, "[RollbackBase] RestoreBaseSnapshot failed with exception: {}", e.what());
			return false;
		}

		g_simFrame = 0;
		g_simFrameAtomic.store(0, std::memory_order_release);
		g_lastMatchRamHashAtomic.store(0, std::memory_order_release);
		coreIndex = g_baseHle.coreIndex;
		g_virtualCycles.store(g_baseHle.virtualCycles, std::memory_order_relaxed);
		g_nextVsyncCycle = g_baseHle.nextVsyncCycle;
		g_nextAxCycle = g_baseHle.nextAxCycle;
		ppcMainThreadDECCycleStart = g_baseHle.decStart;
		ppcMainThreadDECCycleValue = g_baseHle.decValue;
		ppcCyclesSince2000TimerClock = g_baseHle.cyclesSince2000Timer;
		g_active.store(true, std::memory_order_seq_cst);
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
		RestoreHleBlobs(g_baseHle);

		const double ms = static_cast<double>(NowNs() - t0) / 1e6;
		cemuLog_log(LogType::Force, "[RollbackBase] Restored BaseSnapshot in {:.2f} ms (restoredPg={}, zeroedPg={}, vcyc={})",
			ms, restoredPages, zeroedPages, g_baseHle.virtualCycles);
		return true;
	}

	bool EngageGameplayMatchRollback(int32_t coreIndex, bool startNetSession)
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		TCL::Rollback_WaitGpuIdle();
		RollbackGameOpt::OnRollbackArmed();
		if (PoyoBridge::IsEnabled())
		{
			PoyoBridge::WaitForPrecompile();
			PoyoBridge::InstallResimSkipHooks();
		}
		if (g_cow.IsArmed())
			g_cow.Shutdown();
		ClearHistory();

		if (!g_active.load(std::memory_order_relaxed))
		{
			const uint64_t nowCycles = PPCTimer_getFromRDTSC();
			g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
			g_nextAxCycle = nowCycles + kAxPeriodCycles;
			g_active.store(true, std::memory_order_seq_cst);
		}
		coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());

		size_t cowPages = 0;
		try
		{
			cowPages = g_cow.Init(memory_base, CollectWritableSpans());
		}
		catch (const std::bad_alloc& e)
		{
			cemuLog_log(LogType::Force, "[Rollback] EngageGameplayMatchRollback CoW init failed: out of memory ({})", e.what());
			cowPages = 0;
		}
		catch (const std::exception& e)
		{
			cemuLog_log(LogType::Force, "[Rollback] EngageGameplayMatchRollback CoW init failed: {}", e.what());
			cowPages = 0;
		}
		if (cowPages == 0)
			return false;

		g_simFrame = 0;
		g_simFrameAtomic.store(0, std::memory_order_release);
		g_resimulating.store(false, std::memory_order_release);
		g_prevRenderedHostMarker = 0;

		RollbackGameOpt::OnRollbackArmed();
		if (PoyoBridge::IsEnabled())
			PoyoBridge::InstallResimSkipHooks();

		if (startNetSession && g_net.IsConfigured())
		{
			ClearReplayRecording();
			uint64_t ramHash0 = 0;
			uint64_t thrHash0 = 0;
			if (OnlinePlugin::IsGameplayRollbackEnabled())
			{
				OnlinePlugin::ReseedMatchPrngNow();
				ramHash0 = static_cast<uint64_t>(OnlinePlugin::ComputeGameplayChecksum(0));
				thrHash0 = 0ULL;
			}
			else
			{
				ramHash0 = g_cow.GetRamXorHash();
				thrHash0 = coreinit::Rollback_HashThreads();
			}
			if (!g_net.StartSession(ramHash0, thrHash0))
			{
				g_cow.Shutdown();
				return false;
			}
			g_gameplayLocalMatch = false;
			g_sessionRunning.store(true, std::memory_order_release);
			if (coreinit::__CemuIsParallelCore2())
				coreinit::Rollback_RebuildCoreRunQueueCounts();
		}
		else
		{
			bool isReplay = false;
			{
				std::lock_guard lk(g_replayPlayMtx);
				isReplay = g_replayPlaybackActive;
				if (g_replayPlaybackActive)
					g_replayPlaybackMismatches = 0;
			}
			if (isReplay && OnlinePlugin::IsGameplayRollbackEnabled())
				OnlinePlugin::ReseedMatchPrngNow();
			FrameSnapshot s0 = TakeSnapshotSlot();
			CaptureSnapshot(s0, coreIndex, false);
			g_history.push_back(std::move(s0));
			if (!isReplay && g_test.phase == TestPhase::WaitingStart)
			{
				g_gameplayLocalMatch = false;
				g_gameplayLocalJustEngaged = false;
				g_test.baseSimFrame = 0;
				g_test.phase = g_fuzz.enabled ? TestPhase::FuzzLoop : TestPhase::RunA;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
				cemuLog_log(LogType::Force, "[RollbackTest] Activated deterministic rollback at gameplay match start (bootFrame={}, mode={}, opt={})",
					g_bootSwapCount, g_fuzz.enabled ? (g_fuzz.noRollback ? "FUZZ_REF" : "FUZZ") : "TEST",
					RollbackGameOpt::GetActiveOptLevel());
			}
			else
			{
				g_gameplayLocalMatch = true;
				g_gameplayLocalJustEngaged = isReplay;
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
			}
		}
		const uint64_t initHash = g_cow.GetRamXorHash();
		g_lastMatchRamHashAtomic.store(initHash, std::memory_order_release);
		cemuLog_log(LogType::Force, "[RollbackBase] Engaged per-match Gameplay Rollback (net={}, opt={}, ramHash0=0x{:016x})",
			startNetSession ? 1 : 0, RollbackGameOpt::GetActiveOptLevel(), initHash);
		return true;
	}

	void DisengageGameplayMatchRollback()
	{
		coreinit::ScopedParallelCore2Pause pauseCore2;
		g_net.StopSession();
		nsyshid::GameCubeAdapterDevice::StopAllHostRumble();
		if (auto c = InputManager::instance().get_vpad_controller(0))
			c->clear_rumble();
		for (int i = 0; i < InputManager::kMaxWPADControllers; ++i)
			if (auto w = InputManager::instance().get_wpad_controller(i))
				w->stop_rumble();
		TCL::Rollback_WaitGpuIdle(true);
		g_prevRenderedHostMarker = 0;
		g_gameplayLocalMatch = false;
		g_gameplayLocalJustEngaged = false;
		g_sessionRunning.store(false, std::memory_order_release);
		g_resimulating.store(false, std::memory_order_release);
		if (coreinit::__CemuIsParallelCore2())
			coreinit::Rollback_RebuildCoreRunQueueCounts();
		g_lastMatchRamHashAtomic.store(0, std::memory_order_release);
		g_hasActiveNetOp = false;
		g_netOps.clear();
		g_netOpCursor = 0;
		ClearHistory();
		if (g_cow.IsArmed())
			g_cow.Shutdown();
		if (g_active.load(std::memory_order_acquire))
		{
			PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
			g_active.store(false, std::memory_order_seq_cst);
		}
		coreinit::SetSingleThreadSchedulerBypass(false);
		cemuLog_log(LogType::Force, "[RollbackBase] Disengaged per-match Gameplay Rollback (net stopped, CoW disarmed, free-running menus)");
	}

	uint64_t GetCurrentMatchRamHash()
	{
		if (!g_cow.IsArmed())
			return 0;
		return g_cow.HashResidentRam();
	}

	uint64_t GetCachedMatchRamHash()
	{
		return g_lastMatchRamHashAtomic.load(std::memory_order_acquire);
	}

	NetHudMetrics GetNetHudMetrics()
	{
		NetHudMetrics m = g_net.BuildNetHudMetrics();
		const uint64_t simAtomic = g_simFrameAtomic.load(std::memory_order_acquire);
		if (simAtomic > m.simFrame)
			m.simFrame = simAtomic;
		return m;
	}

	void SetReplayPlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask, std::vector<ReplayPlaybackFrame> frames)
	{
		std::lock_guard lk(g_replayPlayMtx);
		g_replayPlaybackActive = active;
		g_replayPlaybackActiveAtomic.store(active, std::memory_order_release);
		g_replayPlaybackPortsMask = portsMask;
		g_replayPlaybackGcMask = gcSlotMask;
		g_replayPlaybackFrames = std::move(frames);
		g_replayPlaybackMismatches = 0;
	}

	bool IsReplayPlaybackActive() noexcept
	{
		return g_replayPlaybackActiveAtomic.load(std::memory_order_acquire);
	}

	void GetReplayPlaybackStats(bool& active, uint32_t& totalFrames, uint32_t& mismatches)
	{
		std::lock_guard lk(g_replayPlayMtx);
		active = g_replayPlaybackActive;
		totalFrames = static_cast<uint32_t>(g_replayPlaybackFrames.size());
		mismatches = g_replayPlaybackMismatches;
	}

	void ClearReplayRecording()
	{
		for (auto& e : g_replayRing)
			e.valid = false;
		g_replayCommittedNext = 0;
		g_replayMaxSavedFrame = 0;
		g_replayHaveSaved = false;
	}

	void FlushReplayRecording()
	{
		if (!g_replayHaveSaved)
			return;
		while (g_replayCommittedNext <= g_replayMaxSavedFrame)
		{
			auto& c = g_replayRing[g_replayCommittedNext % g_replayRing.size()];
			if (c.valid && c.frame == static_cast<uint32_t>(g_replayCommittedNext))
			{
				OnlinePlugin::OnConfirmedReplayFrame(c.frame, c.activeSlotMask, c.gcSlotMask, c.inputs, c.gcInputs, c.checksum);
				c.valid = false;
			}
			++g_replayCommittedNext;
		}
	}

	bool HasPeerDisconnected()
	{
		return g_net.HasPeerDisconnected();
	}

	std::optional<std::string> ConfigureGameplayNetHandover(int localSlot, uint16_t localPort,
	                                                        const std::vector<GameplayNetPeer>& peers,
	                                                        int delay, bool gcMode, uint8_t gcSlotMask)
	{
		InitConfigOnce();
		std::vector<RollbackNet::HandoverPeer> np;
		np.reserve(peers.size());
		for (const auto& p : peers)
		{
			RollbackNet::HandoverPeer hp{};
			hp.slot = p.slot;
			hp.isLocal = p.isLocal;
			hp.host = p.host;
			hp.port = p.port;
			hp.host6 = p.host6;
			hp.port6 = p.port6;
			hp.name = p.name;
			hp.code = p.code;
			np.push_back(std::move(hp));
		}
		const int effectiveDelay = (delay < 0) ? GetEffectiveInputDelay() : delay;
		return g_net.ConfigureMatchHandover(localSlot, localPort, np, effectiveDelay, gcMode, gcSlotMask);
	}

	bool TryGetRollbackInput(int32_t channel, PadInput& out)
	{
		if (g_net.IsConnected() && g_hasActiveNetOp && channel >= 0 && channel < kMaxNetPlayers &&
		    (g_activeNetOp.activeSlotMask & (1u << channel)))
		{
			if (g_net.IsSlotGC(channel))
				return false;
			out = g_activeNetOp.inputs[channel];
			return true;
		}
		if (!g_net.IsConnected() && channel >= 0 && channel < 4)
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (g_replayPlaybackActive && (g_replayPlaybackPortsMask & (1u << channel)) &&
			    !(g_replayPlaybackGcMask & (1u << channel)) && g_simFrame < g_replayPlaybackFrames.size())
			{
				out = g_replayPlaybackFrames[g_simFrame].inputs[channel];
				return true;
			}
		}
		if (!g_net.IsConnected() && channel >= 0 && channel < kMaxNetPlayers)
		{
			if (RollbackHarness::TryGetInjectedPad(channel, g_bootSwapCountAtomic.load(std::memory_order_relaxed), out))
				return true;
		}
		if (!g_sessionRunning.load(std::memory_order_relaxed) || channel != 0)
			return false;
		if (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify)
		{
			// Deterministic input sequence A during 8-frame bit-exact test
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			out = PadInput{};
			if (rel >= 1 && rel <= 4)
			{
				out.lx = 1.0f;
				out.buttons = 0x8000u; // A
			}
			return true;
		}
		if (g_test.phase == TestPhase::RunCDiverge || g_test.divergeInput)
		{
			// Distinct input sequence B (jump + special left)
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			out = PadInput{};
			if (rel >= 1 && rel <= 5)
			{
				out.lx = -1.0f;
				out.ly = 0.9f;
				out.buttons = 0x4000u | 0x2000u; // B + X
			}
			return true;
		}
		if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop)
		{
			static const bool fuzzVpad = [] {
				const char* v = std::getenv("CEMU_ROLLBACK_FUZZ_VPAD");
				return v && v[0] && v[0] != '0';
			}();
			if (fuzzVpad)
			{
				// Deterministic g_simFrame-indexed fighting inputs (movement, attacks, jump, block, burst).
				out = PadInput{};
				const uint64_t f = g_simFrame;
				const uint64_t cycle = f % 90;
				const uint64_t macro = (f / 90) % 4;
				const bool goRight = (macro == 0 || macro == 2);
				const uint32_t dirBtn = goRight ? 0x0400u : 0x0800u; // RIGHT / LEFT
				out.lx = goRight ? 0.9f : -0.9f;
				if (cycle < 18)
				{
					out.buttons = dirBtn | ((cycle % 6 < 3) ? 0x1000u : 0u); // walk + Y
				}
				else if (cycle < 34)
				{
					out.buttons = dirBtn | ((cycle < 22) ? 0x2000u : 0x8000u); // X -> A special
				}
				else if (cycle < 46)
				{
					out.buttons = (cycle < 40) ? 0x4000u : 0x2000u; // B jump -> X aerial
					out.ly = 0.8f;
				}
				else if (cycle < 60)
				{
					out.buttons = 0x0010u; // R block
					out.lx = 0.0f;
				}
				else if (cycle < 74)
				{
					out.buttons = (macro == 3 && cycle < 66) ? 0x0030u : ((cycle % 8 < 4) ? 0xA000u : 0x5000u); // L+R burst / X+A counter / Y+B grab
				}
				else
				{
					out.buttons = (cycle < 80) ? 0x0020u : (dirBtn | 0x8000u); // L support -> A
				}
				return true;
			}
		}
		return false;
	}

	bool TryGetRollbackGCInput(int32_t port, GameCube::PadStatus& out)
	{
		if (g_net.IsConnected() && g_hasActiveNetOp && port >= 0 && port < kMaxNetPlayers &&
		    g_net.IsSlotGC(port) && (g_activeNetOp.activeSlotMask & (1u << port)))
		{
			out = g_activeNetOp.gcInputs[port];
			return true;
		}
		if (!g_net.IsConnected() && port >= 0 && port < 4)
		{
			std::lock_guard lk(g_replayPlayMtx);
			if (g_replayPlaybackActive && (g_replayPlaybackPortsMask & (1u << port)) &&
			    (g_replayPlaybackGcMask & (1u << port)) && g_simFrame < g_replayPlaybackFrames.size())
			{
				out = g_replayPlaybackFrames[g_simFrame].gcInputs[port];
				return true;
			}
		}
		if (!g_net.IsConnected() && port >= 0 && port < kMaxNetPlayers)
		{
			if (RollbackHarness::TryGetInjectedGCPad(port, g_bootSwapCountAtomic.load(std::memory_order_relaxed), out))
				return true;
		}
		if (!g_net.IsConnected() && g_sessionRunning.load(std::memory_order_relaxed) && (port == 0 || port == 1))
		{
			// Deterministic native GameCube inputs for CEMU_ROLLBACK_TEST=1 (indexed purely by simFrame!)
			out = GameCube::PadStatus::Neutral();
			const uint64_t rel = g_simFrame - g_test.baseSimFrame;
			if (g_test.phase == TestPhase::RunA || g_test.phase == TestPhase::RunBVerify)
			{
				if (port == 0 && rel >= 1 && rel <= 5)
				{
					out.stickX = 40;
					out.buttons = GameCube::BTN_A;
				}
				else if (port == 1 && rel >= 2 && rel <= 6)
				{
					out.stickX = 215;
					out.buttons = GameCube::BTN_B;
				}
				return true;
			}
			if (g_test.phase == TestPhase::RunCDiverge || g_test.divergeInput)
			{
				if (port == 0 && rel >= 1 && rel <= 5)
				{
					out.stickX = 220;
					out.stickY = 210;
					out.buttons = GameCube::BTN_B | GameCube::BTN_X;
				}
				else if (port == 1 && rel >= 1 && rel <= 5)
				{
					out.stickX = 40;
					out.buttons = GameCube::BTN_X | GameCube::BTN_A;
				}
				return true;
			}
			if (g_test.phase == TestPhase::StressLoop || g_test.phase == TestPhase::FuzzLoop)
			{
				const uint64_t phase = g_simFrame % 40;
				if (port == 0)
				{
					if (phase < 15) { out.stickX = 40; }
					else if (phase < 23) { out.stickX = 60; out.stickY = 210; out.buttons = GameCube::BTN_X; }
					else if (phase < 31) { out.stickX = 210; out.buttons = GameCube::BTN_B; }
				}
				else
				{
					if (phase >= 5 && phase < 20) { out.stickX = 215; }
					else if (phase >= 20 && phase < 29) { out.stickX = 200; out.buttons = GameCube::BTN_A; }
				}
				return true;
			}
		}
		return false;
	}

	void HandleBoundary(int32_t& coreIndex)
	{
		struct FrameStartResetGuard
		{
			~FrameStartResetGuard()
			{
				g_resimFrameStartCycle = g_virtualCycles.load(std::memory_order_relaxed);
				g_resimAxFallbackLoggedThisFrame = false;
			}
		} frameStartResetGuard;

		g_pendingBoundary.store(false, std::memory_order_relaxed);
		InitConfigOnce();
		g_bootSwapCount++;
		g_bootSwapCountAtomic.store(g_bootSwapCount, std::memory_order_release);
		g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
		{
			std::lock_guard lk(g_boundaryCvMtx);
			g_boundaryCv.notify_all();
		}

		// Honor BrawlOnline room quit request (e.g. launcher clicked Leave / kicked / join refused)
		if (BrawlOnline::TakeQuitRequest())
		{
			cemuLog_log(LogType::Force, "[BrawlOnline] Quit requested by room state; exiting cleanly");
			ShutdownAll();
			std::_Exit(0);
		}

		// Honor harness pause / frame_advance cleanly at frame boundary
		{
			std::unique_lock lk(g_boundaryCvMtx);
			if (g_harnessPaused)
			{
				g_boundaryCv.wait(lk, [&] { return !g_harnessPaused || g_harnessStepFrames > 0; });
				if (g_harnessPaused && g_harnessStepFrames > 0)
					g_harnessStepFrames--;
			}
		}

		// Honor Smash4Online Gameplay-Only Rollback transitions cleanly off all guest fiber stacks
		const bool wasSessionRunning = g_sessionRunning.load(std::memory_order_relaxed);
		OnlinePlugin::OnFrameBoundary(coreIndex);
		if (!wasSessionRunning && g_sessionRunning.load(std::memory_order_relaxed) &&
		    !g_gameplayLocalMatch && !g_net.IsConnected())
		{
			// EngageGameplayMatchRollback() just captured S0 (simFrame=0) for deterministic
			// test/fuzz runs; return immediately so RunA executes 1 real frame before simFrame=1.
			return;
		}

		if (!g_sessionRunning.load(std::memory_order_relaxed))
		{
			if (g_net.IsConfigured() && !OnlinePlugin::IsGameplayRollbackEnabled())
			{
				if (!g_net.ShouldAutoStartAtBoundary(g_bootSwapCount))
					return;
				// Freeze GPU & precompile, arm 4KiB hot-shadow CoW, and run BrawlOnline/GekkoNet handshake!
				TCL::Rollback_WaitGpuIdle();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (g_cow.Init(memory_base, CollectWritableSpans()) == 0)
					return;
				g_simFrame = 0;
				g_simFrameAtomic.store(0, std::memory_order_release);
				ClearHistory();
				RollbackGameOpt::OnRollbackArmed();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::InstallResimSkipHooks();
				const uint64_t ramHash0 = g_cow.GetRamXorHash();
				const uint64_t thrHash0 = coreinit::Rollback_HashThreads();
				if (!g_net.StartSession(ramHash0, thrHash0))
					return;
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();

				// Drive the very first GekkoNet step (Save(0) + Advance(0)) before leaving HandleBoundary!
				auto onSave = [&](int32_t frame, uint32_t* checksumOut) {
					const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
					g_simFrame = fKey;
					if (g_history.empty() || g_history.back().simFrame != fKey)
					{
						FrameSnapshot snap = TakeSnapshotSlot();
						CaptureSnapshot(snap, coreIndex, !g_history.empty());
						g_history.push_back(std::move(snap));
						TrimHistory();
					}
					if (checksumOut)
						*checksumOut = FoldHash64(g_cow.GetRamXorHash() ^ coreinit::Rollback_HashThreads());
				};
				auto onLoad = [&](int32_t frame) -> bool {
					return RestoreToFrame(static_cast<uint64_t>(static_cast<int64_t>(frame)), coreIndex, true);
				};
				PadInput in0 = SampleLocalNetInput(0, 0.0);
				if (g_net.StepSession(in0, onSave, onLoad, g_netOps))
				{
					g_netOpCursor = 0;
					g_activeNetOp = g_netOps[0];
					g_hasActiveNetOp = true;
					g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
					g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
					g_resimulating.store(g_netOps.size() > 1, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.phase == TestPhase::WaitingStart && !OnlinePlugin::IsGameplayRollbackEnabled() && g_bootSwapCount >= g_test.startBootFrame)
			{
				// Freeze virtual clock and disable async host/timed VSync BEFORE waiting for GPU
				// and BEFORE copying resident RAM into the mirror (otherwise LatteThread mutates
				// flipExecuteCountBE / event queues mid-copy!).
				const uint64_t nowCycles = PPCTimer_getFromRDTSC();
				g_virtualCycles.store(nowCycles, std::memory_order_relaxed);
				g_nextVsyncCycle = nowCycles + kVsyncPeriodCycles;
				g_nextAxCycle = nowCycles + kAxPeriodCycles;
				g_active.store(true, std::memory_order_seq_cst);

				TCL::Rollback_WaitGpuIdle();
				coreinit::SetSingleThreadSchedulerBypass(!coreinit::__CemuIsMulticoreMode());
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (g_cow.Init(memory_base, CollectWritableSpans()) == 0)
				{
					coreinit::SetSingleThreadSchedulerBypass(false);
					PPCTimer_syncFromVirtualCycles(g_virtualCycles.load(std::memory_order_acquire));
					g_active.store(false, std::memory_order_seq_cst);
					g_test.phase = TestPhase::Done;
					return;
				}
				g_sessionRunning.store(true, std::memory_order_release);
				if (coreinit::__CemuIsParallelCore2())
					coreinit::Rollback_RebuildCoreRunQueueCounts();
				g_simFrame = 0;
				ClearHistory();

				// Capture baseline snapshot S0 (before any delta).
				FrameSnapshot s0 = TakeSnapshotSlot();
				CaptureSnapshot(s0, coreIndex, false);
				g_history.push_back(std::move(s0));

				RollbackGameOpt::OnRollbackArmed();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::InstallResimSkipHooks();

				g_test.baseSimFrame = 0;
				g_test.phase = g_fuzz.enabled ? TestPhase::FuzzLoop : TestPhase::RunA;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
				cemuLog_log(LogType::Force, "[RollbackTest] Activated deterministic rollback at bootFrame={}, mode={}, captured S0 (threadsBlob={} B, vcyc={}, flipReq={}, flipReqBE={}, flipExecBE={})",
					g_bootSwapCount, g_fuzz.enabled ? (g_fuzz.noRollback ? "FUZZ_REF" : "FUZZ") : "TEST",
					coreinit::Rollback_GetThreadsSnapshotBytes(g_history.back().threadsSnap), g_virtualCycles.load(std::memory_order_relaxed),
					LatteGPUState.flipRequestCount.load(),
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) : 0u,
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) : 0u);
			}
			return;
		}

		// Active rollback session: 1-frame pipelined GPU sync on rendered frames (wait only for previous
		// rendered frame unless a GPU->guest-RAM write occurred; RestoreToFrame drains fully before rewind).
		if (!g_resimulating.load(std::memory_order_relaxed))
		{
			const uint64_t tg0 = NowNs();
			if (TCL::Rollback_ConsumeFrameHasGpuGuestWrite())
				TCL::Rollback_WaitGpuIdle();
			else if (g_prevRenderedHostMarker != 0)
				TCL::Rollback_WaitGpuMarker(g_prevRenderedHostMarker);
			g_prevRenderedHostMarker = TCL::Rollback_GetHostSubmittedMarker();
			g_test.lastGpuWaitMs = static_cast<double>(NowNs() - tg0) / 1e6;
		}
		else
		{
			g_test.lastGpuWaitMs = 0.0;
		}

		// ---- BrawlOnline / GekkoNet networked rollback loop ----
		if (g_gameplayLocalMatch)
		{
			if (g_gameplayLocalJustEngaged)
			{
				g_gameplayLocalJustEngaged = false;
				return;
			}
			bool playDone = false;
			uint32_t playTotal = 0;
			uint32_t playMismatches = 0;
			bool hasCheck = false;
			uint32_t checkFrame = 0;
			uint32_t expectedChk = 0;
			{
				std::lock_guard lk(g_replayPlayMtx);
				if (g_replayPlaybackActive && g_simFrame < g_replayPlaybackFrames.size())
				{
					const auto& rf = g_replayPlaybackFrames[g_simFrame];
					if (rf.checksum != 0)
					{
						hasCheck = true;
						checkFrame = rf.frame;
						expectedChk = rf.checksum;
					}
				}
			}
			if (hasCheck && OnlinePlugin::IsGameplayRollbackEnabled())
			{
				const uint32_t actualChk = OnlinePlugin::ComputeGameplayChecksum(static_cast<int32_t>(checkFrame));
				if (actualChk != expectedChk)
				{
					std::lock_guard lk(g_replayPlayMtx);
					++g_replayPlaybackMismatches;
					cemuLog_log(LogType::Force, "[Smash4Replay] CHECKSUM MISMATCH at frame={} actual=0x{:08x} expected=0x{:08x}",
						checkFrame, actualChk, expectedChk);
				}
			}
			g_simFrame++;
			g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
			{
				std::lock_guard lk(g_replayPlayMtx);
				if (g_replayPlaybackActive && g_simFrame >= g_replayPlaybackFrames.size())
				{
					g_replayPlaybackActive = false;
					g_replayPlaybackActiveAtomic.store(false, std::memory_order_release);
					playDone = true;
					playTotal = static_cast<uint32_t>(g_replayPlaybackFrames.size());
					playMismatches = g_replayPlaybackMismatches;
				}
			}
			if (playDone)
			{
				cemuLog_log(LogType::Force, "[Smash4Replay] Playback COMPLETE (frames={}, mismatches={}) — returning to CSS",
					playTotal, playMismatches);
				OnlinePlugin::RequestReturnToCss();
			}
			FrameSnapshot snap = TakeSnapshotSlot();
			CaptureSnapshot(snap, coreIndex, true);
			g_history.push_back(std::move(snap));
			TrimHistory();
			if (!OnlinePlugin::IsGameplayRollbackEnabled())
				g_lastMatchRamHashAtomic.store(g_cow.GetRamXorHash(), std::memory_order_release);
			return;
		}

		if (g_net.IsConnected())
		{
			auto saveFrameSlot = [&](int32_t frame, uint32_t* checksumOut) {
				const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
				g_simFrame = fKey;
				if (g_history.empty() || g_history.back().simFrame != fKey)
				{
					FrameSnapshot snap = TakeSnapshotSlot();
					CaptureSnapshot(snap, coreIndex, true);
					g_history.push_back(std::move(snap));
					TrimHistory();
				}
				const bool gameplayRollback = OnlinePlugin::IsGameplayRollbackEnabled();
				const uint64_t rh = gameplayRollback ? 0ULL : g_cow.GetRamXorHash();
				if (!gameplayRollback)
					g_lastMatchRamHashAtomic.store(rh, std::memory_order_release);
				const bool recordReplayFrame = (frame >= 0 && gameplayRollback &&
				                                g_hasActiveNetOp && g_activeNetOp.frame == frame);
				uint32_t computedChk = 0;
				if (checksumOut || recordReplayFrame)
				{
					if (gameplayRollback)
						computedChk = OnlinePlugin::ComputeGameplayChecksum(frame);
					else if (checksumOut)
					{
						const uint64_t th = coreinit::Rollback_HashThreads();
						computedChk = FoldHash64(rh ^ th);
					}
					if (checksumOut)
						*checksumOut = computedChk;
				}
				if (recordReplayFrame)
				{
					const uint64_t uFrame = static_cast<uint64_t>(frame);
					auto& e = g_replayRing[uFrame % g_replayRing.size()];
					e.valid = true;
					e.frame = static_cast<uint32_t>(uFrame);
					e.activeSlotMask = g_activeNetOp.activeSlotMask;
					e.gcSlotMask = OnlinePlugin::GetGcSlotMask();
					for (int s = 0; s < 4; ++s)
					{
						e.inputs[s] = g_activeNetOp.inputs[s];
						e.gcInputs[s] = g_activeNetOp.gcInputs[s];
					}
					e.checksum = computedChk;
					if (!g_replayHaveSaved || uFrame > g_replayMaxSavedFrame)
					{
						g_replayHaveSaved = true;
						g_replayMaxSavedFrame = uFrame;
					}
					while (g_replayMaxSavedFrame >= 16 && g_replayCommittedNext <= g_replayMaxSavedFrame - 16)
					{
						auto& c = g_replayRing[g_replayCommittedNext % g_replayRing.size()];
						if (c.valid && c.frame == static_cast<uint32_t>(g_replayCommittedNext))
						{
							OnlinePlugin::OnConfirmedReplayFrame(c.frame, c.activeSlotMask, c.gcSlotMask, c.inputs, c.gcInputs, c.checksum);
							c.valid = false;
						}
						++g_replayCommittedNext;
					}
				}
			};

			// Complete any SaveEvent deferred until after the just-finished AdvanceEvent.
			if (g_hasActiveNetOp && g_activeNetOp.saveAfter)
			{
				saveFrameSlot(g_activeNetOp.saveFrame, g_activeNetOp.checksumOut);
			}

			// Continue executing remaining ops in the current GekkoNet rollback burst, if any.
			if (g_netOpCursor + 1 < g_netOps.size())
			{
				const bool wasResim = g_resimulating.load(std::memory_order_relaxed);
				g_netOpCursor++;
				g_activeNetOp = g_netOps[g_netOpCursor];
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
				const bool stillResim = (g_netOpCursor + 1 < g_netOps.size());
				g_resimulating.store(stillResim, std::memory_order_relaxed);
				if (wasResim && !stillResim)
				{
					nsyshid::GameCubeAdapterDevice::SyncHostRumbleFromState();
					std::shared_lock<std::shared_mutex> audioLock(g_audioMutex);
					if (g_tvAudio)
						g_tvAudio->NotifyDiscontinuity();
				}
				return;
			}

			// Finished the current frame/burst! Check if test session frame target is reached.
			const uint64_t completedFrames = g_net.Stats().framesSimulated;
			if (!g_netFinishedLogged && g_net.SessionFrames() > 0 && completedFrames >= g_net.SessionFrames())
			{
				g_netFinishedLogged = true;
				g_net.LogSummary();
			}
			if (g_netFinishedLogged && g_net.SessionFrames() > 0 && completedFrames >= g_net.SessionFrames() + 20)
			{
				if (const char* ae = std::getenv("CEMU_NET_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
				{
					TCL::Rollback_WaitGpuIdle();
					g_net.LogSummary();
					std::_Exit(0);
				}
			}

			// Pace to 60 Hz using BrawlOnline's gekko_frames_ahead() AND sample subframe input suggestions at ~1000 Hz!
			// During the wait between (completedFrames - 1) and completedFrames, the continuous timeline is
			// t = (completedFrames - 1) + phase, which predicts the button state arriving at completedFrames.
			const uint64_t nextLocalIdx = completedFrames;
			const uint64_t curLocalIdx = (completedFrames > 0) ? (completedFrames - 1) : 0;
			g_net.PaceAndSampleSubframe(nextLocalIdx, [&](double phase) {
				return SampleLocalNetInput(curLocalIdx, phase);
			});

			auto onLoad = [&](int32_t frame) -> bool {
				return RestoreToFrame(static_cast<uint64_t>(static_cast<int64_t>(frame)), coreIndex, true);
			};

			const PadInput localIn = SampleLocalNetInput(nextLocalIdx, 0.0);
			if (g_net.StepSession(localIn, saveFrameSlot, onLoad, g_netOps))
			{
				g_netOpCursor = 0;
				g_activeNetOp = g_netOps[0];
				g_hasActiveNetOp = true;
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_simFrameAtomic.store(g_simFrame, std::memory_order_release);
				g_resimulating.store(g_netOps.size() > 1, std::memory_order_relaxed);
			}
			return;
		}

		// Advance simulation frame counter & capture frame delta snapshot.
		g_simFrame++;
		FrameSnapshot snap = TakeSnapshotSlot();
		CaptureSnapshot(snap, coreIndex, true);
		g_history.push_back(std::move(snap));
		TrimHistory();

		// Drive automated self-rollback verification & stress test if enabled.
		switch (g_test.phase)
		{
		case TestPhase::RunA:
			if (g_simFrame == g_test.baseSimFrame + 1)
			{
				g_test.hashRamA1 = g_cow.HashResidentRam();
				const uint64_t incA1 = g_cow.GetRamXorHash();
				g_test.hashThrA1 = coreinit::Rollback_HashThreads();
				g_test.vcycA1 = g_virtualCycles.load(std::memory_order_relaxed);
				g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_test.refPagesA1);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA frame 1: ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} vcyc={} coreIdx={} hot={}",
					g_test.hashRamA1, incA1, incA1 == g_test.hashRamA1 ? "EXACT" : "DIFF",
					g_test.hashThrA1, g_test.vcycA1, coreIndex, g_cow.HotPageCount());
			}
			if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_test.hashRamA = g_cow.HashResidentRam();
				const uint64_t incA = g_cow.GetRamXorHash();
				g_test.hashThrA = coreinit::Rollback_HashThreads();
				g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_test.refPagesA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA finished frame {}: ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} touchedPages={}",
					g_simFrame, g_test.hashRamA, incA, incA == g_test.hashRamA ? "EXACT" : "DIFF",
					g_test.hashThrA, g_test.refPagesA.size());
				if (!RestoreToFrame(g_test.baseSimFrame, coreIndex, true))
				{
					cemuLog_log(LogType::Force, "[RollbackTest] ERROR: RestoreToFrame(S0) failed!");
					g_test.phase = TestPhase::Done;
					return;
				}
				g_test.phase = TestPhase::RunBVerify;
				g_resimulating.store(true, std::memory_order_relaxed);
			}
			break;

		case TestPhase::RunBVerify:
			if (g_simFrame == g_test.baseSimFrame + 1)
			{
				const uint64_t hr1 = g_cow.HashResidentRam();
				const uint64_t incB1 = g_cow.GetRamXorHash();
				const uint64_t ht1 = coreinit::Rollback_HashThreads();
				const uint64_t vc1 = g_virtualCycles.load(std::memory_order_relaxed);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunB frame 1: ramHash=0x{:016x} ({}) incHash=0x{:016x} ({}) thrHash=0x{:016x} ({}) vcyc={} (d={}) hot={}",
					hr1, hr1 == g_test.hashRamA1 ? "MATCH" : "DIFF",
					incB1, incB1 == hr1 ? "EXACT" : "DIFF",
					ht1, ht1 == g_test.hashThrA1 ? "MATCH" : "DIFF",
					vc1, (int64_t)(vc1 - g_test.vcycA1), g_cow.HotPageCount());
				if (hr1 != g_test.hashRamA1)
					g_cow.LogRamDiff(g_test.refPagesA1);
			}
			if (g_simFrame == g_test.baseSimFrame + 7)
			{
				// Render the final frame (frame 8) normally to match RunA's GPU state too.
				g_resimulating.store(false, std::memory_order_relaxed);
			}
			else if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
				const uint64_t hashRamB = g_cow.HashResidentRam();
				const uint64_t incB = g_cow.GetRamXorHash();
				const uint64_t hashThrB = coreinit::Rollback_HashThreads();
				const bool ramOk = (hashRamB == g_test.hashRamA);
				const bool incOk = (incB == hashRamB);
				const bool thrOk = (hashThrB == g_test.hashThrA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunBVerify frame {}: ramHash=0x{:016x} ({}) incHash=0x{:016x} ({}) thrHash=0x{:016x} ({})",
					g_simFrame, hashRamB, ramOk ? "EXACT MATCH" : "MISMATCH",
					incB, incOk ? "EXACT" : "DIFF",
					hashThrB, thrOk ? "EXACT MATCH" : "MISMATCH");
				if (!ramOk)
					g_cow.LogRamDiff(g_test.refPagesA);

				// Proceed to Phase 2: divergent-input rollback from S0.
				if (RestoreToFrame(g_test.baseSimFrame, coreIndex, true))
				{
					g_test.phase = TestPhase::RunCDiverge;
					g_resimulating.store(true, std::memory_order_relaxed);
				}
				else
				{
					g_test.phase = TestPhase::Done;
				}
			}
			break;

		case TestPhase::RunCDiverge:
			if (g_simFrame == g_test.baseSimFrame + 7)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
			}
			else if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
				const uint64_t hashRamC = g_cow.HashResidentRam();
				const uint64_t hashThrC = coreinit::Rollback_HashThreads();
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 2 RunCDiverge frame {}: ramHash=0x{:016x} (diverged={}) thrHash=0x{:016x}",
					g_simFrame, hashRamC, hashRamC != g_test.hashRamA ? "YES" : "NO", hashThrC);

				// Enter Phase 3: continuous 4-frame rollback stress test for 360 frames (30 rollbacks).
				g_test.phase = TestPhase::StressLoop;
				g_test.stressFramesDone = 0;
				g_test.stressRollbacksDone = 0;
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
				g_test.compiledAtStressStart = PoyoBridge::GetCompiledCount();
			}
			break;

		case TestPhase::StressLoop:
			if (g_resimulating.load(std::memory_order_relaxed))
			{
				const uint64_t nowNs = NowNs();
				if (g_test.resimFrameIdx < 3 && g_test.resimPrevFrameNs != 0)
					g_test.resimFrameMs[g_test.resimFrameIdx].push_back(static_cast<double>(nowNs - g_test.resimPrevFrameNs) / 1e6);
				g_test.resimFrameIdx++;
				g_test.resimPrevFrameNs = nowNs;
				if (g_simFrame + 1 >= g_test.resimTargetFrame)
				{
					// Last resim frame renders normally
					g_resimulating.store(false, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.resimTargetFrame != 0 && g_simFrame >= g_test.resimTargetFrame)
			{
				const uint64_t nowNs = NowNs();
				const double ms = static_cast<double>(nowNs - g_test.resimStartNs) / 1e6;
				g_test.resim4Ms.push_back(ms);
				if (g_test.resimPrevFrameNs != 0)
				{
					const double f4Total = static_cast<double>(nowNs - g_test.resimPrevFrameNs) / 1e6;
					g_test.render1GpuWaitMs.push_back(g_test.lastGpuWaitMs);
					g_test.resimFrameMs[3].push_back(std::max(0.0, f4Total - g_test.lastGpuWaitMs));
					g_test.resimPrevFrameNs = 0;
				}
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
				g_test.stressRollbacksDone++;
				if (g_test.stressRollbacksDone >= 30)
				{
					double meanDirty = 0, meanBytes = 0, meanFaults = 0;
					for (size_t p : g_test.dirtyPages) meanDirty += static_cast<double>(p);
					for (size_t b : g_test.bytesLogged) meanBytes += static_cast<double>(b);
					for (uint32_t f : g_test.faults) meanFaults += static_cast<double>(f);
					if (!g_test.dirtyPages.empty()) meanDirty /= g_test.dirtyPages.size();
					if (!g_test.bytesLogged.empty()) meanBytes /= g_test.bytesLogged.size();
					if (!g_test.faults.empty()) meanFaults /= g_test.faults.size();
					const auto& cc = g_cow.GetCounters();
					cemuLog_log(LogType::Force,
						"[RollbackTest] Phase 3 StressLoop COMPLETE ({} x 4-frame rollbacks | {} {}T): "
						"save_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f}) | "
						"dirtyPg={:.0f} logged={:.1f} KiB/f faults/f={:.2f} hot={} | "
						"restore_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f} clean={}/{}) | "
						"4f_resim_ms mean={:.2f} p50={:.2f} p95={:.2f} (preGpuW_p50={:.2f}/p95={:.2f} f1={:.2f} f2={:.2f} f3={:.2f} f4_cpu={:.2f} f4_gpuW={:.2f} +jit={})",
						g_test.stressRollbacksDone, g_cow.ActiveSimdName(), g_cow.ActiveWorkerCount(),
						Mean(g_test.saveMs), Pct(g_test.saveMs, 0.5), Pct(g_test.saveMs, 0.95),
						Pct(g_test.saveCowMs, 0.5), Pct(g_test.saveHleMs, 0.5),
						meanDirty, meanBytes / 1024.0, meanFaults, g_cow.HotPageCount(),
						Mean(g_test.restoreMs), Pct(g_test.restoreMs, 0.5), Pct(g_test.restoreMs, 0.95),
						Pct(g_test.restoreCowMs, 0.5), Pct(g_test.restoreHleMs, 0.5),
						cc.cleanRestores, cc.restores,
						Mean(g_test.resim4Ms), Pct(g_test.resim4Ms, 0.5), Pct(g_test.resim4Ms, 0.95),
						Pct(g_test.preRestoreGpuWaitMs, 0.5), Pct(g_test.preRestoreGpuWaitMs, 0.95),
						Pct(g_test.resimFrameMs[0], 0.5), Pct(g_test.resimFrameMs[1], 0.5),
						Pct(g_test.resimFrameMs[2], 0.5), Pct(g_test.resimFrameMs[3], 0.5),
						Pct(g_test.render1GpuWaitMs, 0.5),
						PoyoBridge::GetCompiledCount() - g_test.compiledAtStressStart);
					if (const char* hmPath = std::getenv("CEMU_COW_HEATMAP_OUT"); hmPath && hmPath[0])
						g_cow.DumpDirtyHeatmap(hmPath);
					if (PoyoBridge::IsEnabled())
						PoyoBridge::LogResimSkipStats();
					g_test.phase = TestPhase::Done;
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
						std::_Exit(0);
					return;
				}
			}
			g_test.stressFramesDone++;
			if (g_test.stressFramesDone % 12 == 0 && g_simFrame >= 12)
			{
				const uint64_t target = g_simFrame - 4;
				g_test.resimTargetFrame = g_simFrame;
				g_test.baseSimFrame = target;
				g_test.divergeInput = true;
				g_test.resimStartNs = NowNs();
				if (RestoreToFrame(target, coreIndex, true))
				{
					g_test.resimFrameIdx = 0;
					g_test.resimPrevFrameNs = NowNs();
					g_resimulating.store(true, std::memory_order_relaxed);
				}
			}
			break;

		case TestPhase::FuzzLoop:
		{
			if (g_fuzz.inRollback)
			{
				// Optional mid-resim chained rollback (tests nested rollbacks before reaching origin!)
				if (g_fuzz.rbWillChain && g_simFrame == g_fuzz.rbChainTriggerFrame)
				{
					g_fuzz.rbWillChain = false;
					const uint64_t target2 = (g_fuzz.rbOriginFrame > g_fuzz.rbChainTargetDepth)
						? (g_fuzz.rbOriginFrame - g_fuzz.rbChainTargetDepth)
						: 0;
					if (target2 >= g_history.front().simFrame && RestoreToFrame(target2, coreIndex, true))
					{
						g_fuzz.chainedRollbacks++;
						g_resimulating.store(g_simFrame + 1 < g_fuzz.rbOriginFrame, std::memory_order_relaxed);
						return;
					}
				}
				if (g_simFrame < g_fuzz.rbOriginFrame)
				{
					if (g_simFrame + 1 >= g_fuzz.rbOriginFrame)
						g_resimulating.store(false, std::memory_order_relaxed);
					return;
				}
				// Reached rbOriginFrame (rendered normally): finish rollback & verify bit-exactness!
				const double ms = static_cast<double>(NowNs() - g_fuzz.rbStartNs) / 1e6;
				if (g_fuzz.rbDepth < 16)
					g_fuzz.depthResimMs[g_fuzz.rbDepth].push_back(ms);
				g_resimulating.store(false, std::memory_order_relaxed);
				g_fuzz.inRollback = false;
				g_fuzz.totalRollbacks++;
				if (g_fuzz.rbDepth < 16)
					g_fuzz.depthCounts[g_fuzz.rbDepth]++;

				if (g_fuzz.verify)
				{
					const uint64_t newRam = g_cow.HashResidentRam();
					const uint64_t newInc = g_cow.GetRamXorHash();
					const uint64_t newThr = coreinit::Rollback_HashThreads();
					const uint64_t newVcyc = g_virtualCycles.load(std::memory_order_relaxed);
					const bool incOk = (newInc == newRam);
					const bool allOk = (newRam == g_fuzz.refRamHash) && (newThr == g_fuzz.refThrHash) &&
					                   (newVcyc == g_fuzz.refVcyc) && incOk;
					if (!incOk)
						g_fuzz.incHashMismatches++;
					if (OnlinePlugin::GetActive() != nullptr)
					{
						const uint32_t newGpChk = OnlinePlugin::ComputeGameplayChecksum(static_cast<int32_t>(g_simFrame));
						if (newGpChk == g_fuzz.refGpChk)
							g_fuzz.gpVerifyPassed++;
						else
						{
							g_fuzz.gpVerifyFailed++;
							cemuLog_log(LogType::Force,
								"[RollbackFuzz] GP MISMATCH at frame={} depth={}: gp=0x{:08x} (ref=0x{:08x})",
								g_simFrame, g_fuzz.rbDepth, newGpChk, g_fuzz.refGpChk);
						}
					}
					if (allOk)
					{
						g_fuzz.verifyPassed++;
					}
					else
					{
						g_fuzz.verifyFailed++;
						cemuLog_log(LogType::Force,
							"[RollbackFuzz] MISMATCH at frame={} depth={}: ram=0x{:016x} (ref=0x{:016x}) inc=0x{:016x} thr=0x{:016x} (ref=0x{:016x}) vcyc={} (ref={})",
							g_simFrame, g_fuzz.rbDepth, newRam, g_fuzz.refRamHash, newInc, newThr, g_fuzz.refThrHash, newVcyc, g_fuzz.refVcyc);
						if (newRam != g_fuzz.refRamHash && !g_fuzz.refPages.empty())
							g_cow.LogRamDiff(g_fuzz.refPages);
					}
					g_fuzz.refPages.clear();
				}
			}

			// Optional deterministic checkpoints (for comparing baseline vs excluded-range runs)
			for (uint64_t ck : g_fuzz.checkpoints)
			{
				if (g_simFrame == ck)
				{
					const uint64_t rh = g_cow.HashResidentRam();
					const uint64_t ih = g_cow.GetRamXorHash();
					const uint64_t th = coreinit::Rollback_HashThreads();
					cemuLog_log(LogType::Force,
						"[RollbackCheckpoint] frame={} ramHash=0x{:016x} incHash=0x{:016x} ({}) thrHash=0x{:016x} vcyc={} hot={}",
						g_simFrame, rh, ih, rh == ih ? "EXACT" : "DIFF", th,
						g_virtualCycles.load(std::memory_order_relaxed), g_cow.HotPageCount());
				}
			}

			if (g_simFrame >= g_fuzz.targetFrames)
			{
				double meanDirty = 0, meanBytes = 0, meanFaults = 0;
				for (size_t p : g_test.dirtyPages) meanDirty += static_cast<double>(p);
				for (size_t b : g_test.bytesLogged) meanBytes += static_cast<double>(b);
				for (uint32_t f : g_test.faults) meanFaults += static_cast<double>(f);
				if (!g_test.dirtyPages.empty()) meanDirty /= g_test.dirtyPages.size();
				if (!g_test.bytesLogged.empty()) meanBytes /= g_test.bytesLogged.size();
				if (!g_test.faults.empty()) meanFaults /= g_test.faults.size();
				const auto& cc = g_cow.GetCounters();
				cemuLog_log(LogType::Force,
					"[RollbackFuzz] COMPLETE ({} frames, {} rollbacks [{} chained], verify={}/{}, gpVerify={}/{}, incErr={} | {} {}T): "
					"save_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f}) | "
					"dirtyPg={:.0f} logged={:.1f} KiB/f faults/f={:.2f} hot={} cooled={} | "
					"restore_ms mean={:.3f} p50={:.3f} p95={:.3f} (cow_p50={:.3f} hle_p50={:.3f} clean={}/{}) +jit={}",
					g_simFrame, g_fuzz.totalRollbacks, g_fuzz.chainedRollbacks,
					g_fuzz.verifyPassed, g_fuzz.verifyPassed + g_fuzz.verifyFailed,
					g_fuzz.gpVerifyPassed, g_fuzz.gpVerifyPassed + g_fuzz.gpVerifyFailed,
					g_fuzz.incHashMismatches,
					g_cow.ActiveSimdName(), g_cow.ActiveWorkerCount(),
					Mean(g_test.saveMs), Pct(g_test.saveMs, 0.5), Pct(g_test.saveMs, 0.95),
					Pct(g_test.saveCowMs, 0.5), Pct(g_test.saveHleMs, 0.5),
					meanDirty, meanBytes / 1024.0, meanFaults, g_cow.HotPageCount(), cc.pagesCooled,
					Mean(g_test.restoreMs), Pct(g_test.restoreMs, 0.5), Pct(g_test.restoreMs, 0.95),
					Pct(g_test.restoreCowMs, 0.5), Pct(g_test.restoreHleMs, 0.5),
					cc.cleanRestores, cc.restores,
					PoyoBridge::GetCompiledCount() - g_test.compiledAtStressStart);
				for (uint32_t d = 1; d <= g_fuzz.maxDepth && d < 16; ++d)
				{
					if (g_fuzz.depthCounts[d] > 0)
					{
						cemuLog_log(LogType::Force,
							"[RollbackFuzz]   depth={}f: count={} resim_ms mean={:.2f} p50={:.2f} p95={:.2f} max={:.2f}",
							d, g_fuzz.depthCounts[d],
							Mean(g_fuzz.depthResimMs[d]), Pct(g_fuzz.depthResimMs[d], 0.5),
							Pct(g_fuzz.depthResimMs[d], 0.95), Pct(g_fuzz.depthResimMs[d], 1.0));
					}
				}
				if (const char* hmPath = std::getenv("CEMU_COW_HEATMAP_OUT"); hmPath && hmPath[0])
					g_cow.DumpDirtyHeatmap(hmPath);
				if (PoyoBridge::IsEnabled())
					PoyoBridge::LogResimSkipStats();
				g_test.phase = TestPhase::Done;
				if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
				{
					TCL::Rollback_WaitGpuIdle();
					std::_Exit(g_fuzz.verifyFailed == 0 ? 0 : 2);
				}
				return;
			}

			if (!g_fuzz.noRollback && g_simFrame >= g_fuzz.nextRollbackFrame && g_history.size() > g_fuzz.maxDepth + 1)
			{
				const uint32_t depth = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % g_fuzz.maxDepth);
				const uint64_t target = g_simFrame - depth;
				const uint64_t stride = 4u + (g_fuzz.NextRng() % 13u); // next rollback in 4..16 frames
				g_fuzz.nextRollbackFrame = g_simFrame + stride;

				if (g_fuzz.verify)
				{
					g_fuzz.refRamHash = g_cow.HashResidentRam();
					g_fuzz.refIncHash = g_cow.GetRamXorHash();
					if (g_fuzz.refIncHash != g_fuzz.refRamHash)
					{
						g_fuzz.incHashMismatches++;
						cemuLog_log(LogType::Force, "[RollbackFuzz] PRE-RB INC HASH DIFF at frame={}: ram=0x{:016x} inc=0x{:016x}",
							g_simFrame, g_fuzz.refRamHash, g_fuzz.refIncHash);
					}
					g_fuzz.refThrHash = coreinit::Rollback_HashThreads();
					g_fuzz.refVcyc = g_virtualCycles.load(std::memory_order_relaxed);
					g_fuzz.refGpChk = OnlinePlugin::GetActive()
						? OnlinePlugin::ComputeGameplayChecksum(static_cast<int32_t>(g_simFrame))
						: 0u;
					// Capture touched pages only on first few or if we ever see a mismatch (kept lightweight)
					if (g_fuzz.verifyFailed > 0 || g_fuzz.totalRollbacks < 3)
						g_cow.CaptureTouchedPages(g_history.front().cowSnapId, g_fuzz.refPages);
				}

				g_fuzz.rbOriginFrame = g_simFrame;
				g_fuzz.rbDepth = depth;
				g_fuzz.rbWillChain = (depth >= 3) && ((g_fuzz.NextRng() % 100u) < g_fuzz.chainPct);
				if (g_fuzz.rbWillChain)
				{
					const uint32_t adv = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % (depth - 1u));
					g_fuzz.rbChainTriggerFrame = target + adv;
					g_fuzz.rbChainTargetDepth = 1u + static_cast<uint32_t>(g_fuzz.NextRng() % g_fuzz.maxDepth);
				}
				g_fuzz.rbStartNs = NowNs();
				if (RestoreToFrame(target, coreIndex, true))
				{
					g_fuzz.inRollback = true;
					g_resimulating.store(g_simFrame + 1 < g_fuzz.rbOriginFrame, std::memory_order_relaxed);
				}
			}
			break;
		}

		default:
			break;
		}
	}
}
