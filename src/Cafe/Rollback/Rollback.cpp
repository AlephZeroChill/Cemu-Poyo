#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/nn_hpad/nn_hpad.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cemu/Logging/CemuLogging.h"
#include "input/InputManager.h"
#include "input/emulated/VPADController.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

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
		constexpr size_t kPageSize = 4096;
		constexpr size_t kMaxHistoryFrames = 24;

		inline uint64_t NowNs()
		{
			return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		inline uint64_t Mix64(uint64_t h, uint64_t v) noexcept
		{
			h ^= v;
			h *= 0x9E3779B97F4A7C15ULL;
			h ^= h >> 30;
			return h;
		}

		inline uint64_t HashBytes(uint64_t h, const void* ptr, size_t len) noexcept
		{
			const uint64_t* p64 = static_cast<const uint64_t*>(ptr);
			const size_t n64 = len / 8;
			for (size_t i = 0; i < n64; ++i)
				h = Mix64(h, p64[i]);
			const uint8_t* tail = reinterpret_cast<const uint8_t*>(p64 + n64);
			for (size_t i = 0; i < (len & 7); ++i)
				h = Mix64(h, tail[i]);
			return h;
		}

		struct UndoPage
		{
			uint32_t pageIdx; // guestAddr >> 12
			uint8_t oldBytes[kPageSize];
		};

		struct UndoDelta
		{
			std::vector<UndoPage> pages;
		};

		struct FrameSnapshot
		{
			uint64_t simFrame = 0;
			int32_t coreIndex = 0;
			uint64_t virtualCycles = 0;
			uint64_t nextVsyncCycle = 0;
			uint64_t nextAxCycle = 0;
			uint64_t decStart = 0;
			uint64_t decValue = 0;
			uint64_t cyclesSince2000Timer = 0;

			// Pages modified DURING frame `simFrame` (to undo back to `simFrame - 1`).
			UndoDelta undoFromPrev;

			std::vector<uint8_t> threadsBlob;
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
		};

		constexpr size_t kChunkShift = 16;
		constexpr size_t kChunkSize = 1u << kChunkShift; // 64 KiB write-unlock granule
		constexpr size_t kNumChunks = 1u << (32 - kChunkShift); // 65536 chunks cover 4 GiB

		struct WritableSpan
		{
			uint32_t base;
			uint32_t size;
		};

#if defined(__linux__)
		// Async-signal-safe tracking state for 64 KiB mprotect + SIGSEGV write barrier.
		struct SigTrackState
		{
			std::atomic<bool> active{false};
			uintptr_t baseAddr = 0;
			uint16_t chunkPageMask[kNumChunks]{}; // bit p set iff 4KiB page (chunk*16+p) is tracked writable guest RAM
			std::atomic<uint64_t> dirtyBits[kNumChunks / 64]{};
			uint32_t dirtyList[kNumChunks]{};
			std::atomic<uint32_t> dirtyCount{0};
			std::atomic<uint32_t> totalFaults{0};
			struct sigaction prevAction{};
			bool installed = false;
		};
		SigTrackState g_sigTrack;

		void RollbackSigsegvHandler(int sig, siginfo_t* si, void* uctx)
		{
			if (g_sigTrack.active.load(std::memory_order_relaxed) && si)
			{
				const uintptr_t addr = reinterpret_cast<uintptr_t>(si->si_addr);
				const uintptr_t base = g_sigTrack.baseAddr;
				if (addr >= base && addr < base + 0x100000000ULL)
				{
					const uint32_t pageIdx = static_cast<uint32_t>((addr - base) >> 12);
					const uint32_t chunkIdx = pageIdx >> 4;
					const uint16_t mask = g_sigTrack.chunkPageMask[chunkIdx];
					if (mask & (1u << (pageIdx & 15)))
					{
						if (mask == 0xFFFFu)
						{
							::mprotect(reinterpret_cast<void*>(base + (static_cast<size_t>(chunkIdx) << kChunkShift)),
								kChunkSize, PROT_READ | PROT_WRITE);
						}
						else
						{
							::mprotect(reinterpret_cast<void*>(base + (static_cast<size_t>(pageIdx) << 12)),
								kPageSize, PROT_READ | PROT_WRITE);
						}
						const uint64_t bit = 1ULL << (chunkIdx & 63);
						const uint64_t prev = g_sigTrack.dirtyBits[chunkIdx >> 6].fetch_or(bit, std::memory_order_relaxed);
						if ((prev & bit) == 0)
						{
							const uint32_t pos = g_sigTrack.dirtyCount.fetch_add(1, std::memory_order_relaxed);
							if (pos < kNumChunks)
								g_sigTrack.dirtyList[pos] = chunkIdx;
						}
						g_sigTrack.totalFaults.fetch_add(1, std::memory_order_relaxed);
						return;
					}
				}
			}
			if (g_sigTrack.installed)
			{
				if ((g_sigTrack.prevAction.sa_flags & SA_SIGINFO) && g_sigTrack.prevAction.sa_sigaction)
				{
					g_sigTrack.prevAction.sa_sigaction(sig, si, uctx);
					return;
				}
				if (g_sigTrack.prevAction.sa_handler != SIG_DFL && g_sigTrack.prevAction.sa_handler != SIG_IGN && g_sigTrack.prevAction.sa_handler != nullptr)
				{
					g_sigTrack.prevAction.sa_handler(sig);
					return;
				}
			}
			::signal(sig, SIG_DFL);
			::raise(sig);
		}
#endif

		inline bool IsZeroPage(const uint8_t* p) noexcept
		{
			const uint64_t* p64 = reinterpret_cast<const uint64_t*>(p);
			uint64_t acc = 0;
			for (size_t i = 0; i < kPageSize / 8; i += 4)
				acc |= p64[i] | p64[i + 1] | p64[i + 2] | p64[i + 3];
			return acc == 0;
		}

		inline uint64_t HashPageContribution(uint32_t pageIdx, const uint8_t* p) noexcept
		{
			if (IsZeroPage(p))
				return 0;
			uint64_t h = Mix64(0x9E3779B97F4A7C15ULL, pageIdx);
			return HashBytes(h, p, kPageSize);
		}

		inline uint32_t FoldHash64(uint64_t h) noexcept
		{
			return static_cast<uint32_t>(h ^ (h >> 32));
		}

		class RollbackMemory
		{
		public:
			bool Init()
			{
#if defined(__linux__)
				if (m_mirror)
					return true;
				void* p = ::mmap(nullptr, 0x100000000ULL, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
				if (p == MAP_FAILED)
				{
					cemuLog_log(LogType::Force, "[Rollback] Failed to reserve 4 GiB mirror");
					return false;
				}
				m_mirror = static_cast<uint8_t*>(p);
				::madvise(m_mirror, 0x100000000ULL, MADV_NOHUGEPAGE);
				m_pagemapFd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
				if (m_pagemapFd < 0)
				{
					cemuLog_log(LogType::Force, "[Rollback] Failed to open /proc/self/pagemap");
					return false;
				}
				RefreshWritableSpans();

				const uint64_t t0 = NowNs();
				size_t copiedPages = 0;
				m_ramXorHash = 0;
				std::vector<page_region> regions(8192);
				for (const auto& sp : m_spans)
				{
					uint64_t cur = reinterpret_cast<uintptr_t>(memory_base) + sp.base;
					const uint64_t end = cur + sp.size;
					while (cur < end)
					{
						pm_scan_arg arg{};
						arg.size = sizeof(arg);
						arg.flags = 0;
						arg.start = cur;
						arg.end = end;
						arg.vec = reinterpret_cast<uint64_t>(regions.data());
						arg.vec_len = regions.size();
						arg.category_mask = PAGE_IS_PRESENT;
						arg.return_mask = PAGE_IS_PRESENT;
						long n = ::ioctl(m_pagemapFd, PAGEMAP_SCAN, &arg);
						if (n < 0)
							break;
						for (long i = 0; i < n; ++i)
						{
							const uint64_t off = regions[i].start - reinterpret_cast<uintptr_t>(memory_base);
							const size_t len = static_cast<size_t>(regions[i].end - regions[i].start);
							std::memcpy(m_mirror + off, memory_base + off, len);
							for (size_t po = 0; po < len; po += kPageSize)
								m_ramXorHash ^= HashPageContribution(static_cast<uint32_t>((off + po) >> 12), m_mirror + off + po);
							copiedPages += len / kPageSize;
						}
						if (arg.walk_end <= cur)
							break;
						cur = arg.walk_end;
					}
				}

				// Populate chunk page masks and install 64 KiB mprotect + SIGSEGV write barrier.
				std::memset(g_sigTrack.chunkPageMask, 0, sizeof(g_sigTrack.chunkPageMask));
				for (size_t i = 0; i < kNumChunks / 64; ++i)
					g_sigTrack.dirtyBits[i].store(0, std::memory_order_relaxed);
				g_sigTrack.dirtyCount.store(0, std::memory_order_relaxed);
				g_sigTrack.totalFaults.store(0, std::memory_order_relaxed);
				g_sigTrack.baseAddr = reinterpret_cast<uintptr_t>(memory_base);

				for (const auto& sp : m_spans)
				{
					const uint32_t firstPage = sp.base >> 12;
					const uint32_t numPages = sp.size >> 12;
					for (uint32_t pg = firstPage; pg < firstPage + numPages; ++pg)
						g_sigTrack.chunkPageMask[pg >> 4] |= static_cast<uint16_t>(1u << (pg & 15));
				}

				if (!g_sigTrack.installed)
				{
					struct sigaction sa{};
					sa.sa_sigaction = RollbackSigsegvHandler;
					sigemptyset(&sa.sa_mask);
					sa.sa_flags = SA_SIGINFO;
					if (::sigaction(SIGSEGV, &sa, &g_sigTrack.prevAction) == 0)
						g_sigTrack.installed = true;
				}
				g_sigTrack.active.store(true, std::memory_order_release);
				for (const auto& sp : m_spans)
					::mprotect(memory_base + sp.base, sp.size, PROT_READ);

				const double ms = (double)(NowNs() - t0) / 1e6;
				cemuLog_log(LogType::Force, "[Rollback] Initialized 4 GiB sparse mirror + 64KiB mprotect barrier ({} resident pages = {:.1f} MiB copied in {:.2f} ms)",
					copiedPages, (double)copiedPages * 4.0 / 1024.0, ms);
				return true;
#else
				return false;
#endif
			}

			void EnsureWritableRange(void* ptr, size_t size)
			{
#if defined(__linux__)
				if (!g_sigTrack.active.load(std::memory_order_relaxed) || size == 0)
					return;
				const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
				const uintptr_t base = g_sigTrack.baseAddr;
				if (addr < base || addr >= base + 0x100000000ULL)
					return;
				const uintptr_t end = std::min<uintptr_t>(addr + size, base + 0x100000000ULL);
				uint32_t firstPage = static_cast<uint32_t>((addr - base) >> 12);
				uint32_t lastPage = static_cast<uint32_t>(((end - 1) - base) >> 12);
				for (uint32_t pg = firstPage; pg <= lastPage; ++pg)
				{
					const uint32_t chunkIdx = pg >> 4;
					const uint16_t mask = g_sigTrack.chunkPageMask[chunkIdx];
					if (!(mask & (1u << (pg & 15))))
						continue;
					const uint64_t bit = 1ULL << (chunkIdx & 63);
					if ((g_sigTrack.dirtyBits[chunkIdx >> 6].load(std::memory_order_relaxed) & bit) == 0)
					{
						if (mask == 0xFFFFu)
							::mprotect(memory_base + (static_cast<size_t>(chunkIdx) << kChunkShift), kChunkSize, PROT_READ | PROT_WRITE);
						else
							::mprotect(memory_base + (static_cast<size_t>(pg) << 12), kPageSize, PROT_READ | PROT_WRITE);
						const uint64_t prev = g_sigTrack.dirtyBits[chunkIdx >> 6].fetch_or(bit, std::memory_order_relaxed);
						if ((prev & bit) == 0)
						{
							const uint32_t pos = g_sigTrack.dirtyCount.fetch_add(1, std::memory_order_relaxed);
							if (pos < kNumChunks)
								g_sigTrack.dirtyList[pos] = chunkIdx;
						}
					}
				}
#endif
			}

			void ProtectChunks(std::vector<uint32_t>& chunks)
			{
#if defined(__linux__)
				if (chunks.empty())
					return;
				std::sort(chunks.begin(), chunks.end());
				chunks.erase(std::unique(chunks.begin(), chunks.end()), chunks.end());
				size_t i = 0;
				while (i < chunks.size())
				{
					const uint32_t c0 = chunks[i];
					const uint16_t mask0 = g_sigTrack.chunkPageMask[c0];
					if (mask0 == 0xFFFFu)
					{
						size_t j = i + 1;
						while (j < chunks.size() && chunks[j] == chunks[j - 1] + 1 && g_sigTrack.chunkPageMask[chunks[j]] == 0xFFFFu)
							++j;
						::mprotect(memory_base + (static_cast<size_t>(c0) << kChunkShift),
							(j - i) * kChunkSize, PROT_READ);
						i = j;
					}
					else
					{
						for (uint32_t p = 0; p < 16; ++p)
						{
							if (mask0 & (1u << p))
								::mprotect(memory_base + (static_cast<size_t>(c0) << kChunkShift) + (static_cast<size_t>(p) << 12),
									kPageSize, PROT_READ);
						}
						++i;
					}
				}
#endif
			}

			void ClearSoftDirty()
			{
#if defined(__linux__)
				// Re-protect any chunks that became writable (e.g. after ApplyUndo).
				const uint32_t n = std::min<uint32_t>(g_sigTrack.dirtyCount.exchange(0, std::memory_order_acq_rel), kNumChunks);
				if (n > 0)
				{
					std::vector<uint32_t> chunks(n);
					for (uint32_t i = 0; i < n; ++i)
					{
						const uint32_t c = g_sigTrack.dirtyList[i];
						chunks[i] = c;
						g_sigTrack.dirtyBits[c >> 6].fetch_and(~(1ULL << (c & 63)), std::memory_order_relaxed);
					}
					ProtectChunks(chunks);
				}
#endif
			}

			void CaptureDelta(UndoDelta& out, bool logBreakdown = false)
			{
				out.pages.clear();
#if defined(__linux__)
				const uint64_t t0 = NowNs();
				const uint32_t faults = g_sigTrack.totalFaults.exchange(0, std::memory_order_relaxed);
				const uint32_t n = std::min<uint32_t>(g_sigTrack.dirtyCount.exchange(0, std::memory_order_acq_rel), kNumChunks);
				static thread_local std::vector<uint32_t> chunks;
				chunks.resize(n);
				for (uint32_t i = 0; i < n; ++i)
				{
					const uint32_t c = g_sigTrack.dirtyList[i];
					chunks[i] = c;
					g_sigTrack.dirtyBits[c >> 6].fetch_and(~(1ULL << (c & 63)), std::memory_order_relaxed);
				}

				const uint64_t tc0 = NowNs();
				out.pages.reserve(n * 8);
				for (uint32_t i = 0; i < n; ++i)
				{
					const uint32_t c = chunks[i];
					const uint16_t mask = g_sigTrack.chunkPageMask[c];
					const size_t chunkOff = static_cast<size_t>(c) << kChunkShift;
					for (uint32_t p = 0; p < 16; ++p)
					{
						if (!(mask & (1u << p)))
							continue;
						const size_t off = chunkOff + (static_cast<size_t>(p) << 12);
						if (std::memcmp(memory_base + off, m_mirror + off, kPageSize) != 0)
						{
							out.pages.emplace_back();
							UndoPage& up = out.pages.back();
							up.pageIdx = static_cast<uint32_t>(off >> 12);
							m_ramXorHash ^= HashPageContribution(up.pageIdx, m_mirror + off);
							std::memcpy(up.oldBytes, m_mirror + off, kPageSize);
							std::memcpy(m_mirror + off, memory_base + off, kPageSize);
							m_ramXorHash ^= HashPageContribution(up.pageIdx, m_mirror + off);
						}
					}
				}
				const uint64_t copyNs = NowNs() - tc0;

				const uint64_t tp0 = NowNs();
				ProtectChunks(chunks);
				const uint64_t protNs = NowNs() - tp0;

				if (logBreakdown)
				{
					cemuLog_log(LogType::Force,
						"[RollbackProf] chunks={} faults={} dirty={} ({:.1f} MiB) total={:.2f}ms (diff+copy={:.2f} reprot={:.2f})",
						n, faults, out.pages.size(), (double)out.pages.size() * 4.0 / 1024.0,
						(double)(NowNs() - t0) / 1e6, (double)copyNs / 1e6, (double)protNs / 1e6);
				}
#endif
			}

			void ApplyUndo(const UndoDelta& d)
			{
				for (const auto& up : d.pages)
				{
					const size_t off = static_cast<size_t>(up.pageIdx) << 12;
					EnsureWritableRange(memory_base + off, kPageSize);
					m_ramXorHash ^= HashPageContribution(up.pageIdx, m_mirror + off);
					std::memcpy(memory_base + off, up.oldBytes, kPageSize);
					std::memcpy(m_mirror + off, up.oldBytes, kPageSize);
					m_ramXorHash ^= HashPageContribution(up.pageIdx, m_mirror + off);
				}
			}

			uint64_t GetRamXorHash() const noexcept { return m_ramXorHash; }

			uint64_t HashResidentRam()
			{
				uint64_t h = 0xCBF29CE484222325ULL;
#if defined(__linux__)
				RefreshWritableSpans();
				std::vector<page_region> regions(8192);
				const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(memory_base);
				for (const auto& sp : m_spans)
				{
					uint64_t cur = baseAddr + sp.base;
					const uint64_t end = cur + sp.size;
					while (cur < end)
					{
						pm_scan_arg arg{};
						arg.size = sizeof(arg);
						arg.flags = 0;
						arg.start = cur;
						arg.end = end;
						arg.vec = reinterpret_cast<uint64_t>(regions.data());
						arg.vec_len = regions.size();
						arg.category_mask = PAGE_IS_PRESENT;
						arg.return_mask = PAGE_IS_PRESENT;
						long n = ::ioctl(m_pagemapFd, PAGEMAP_SCAN, &arg);
						if (n < 0)
							break;
						for (long i = 0; i < n; ++i)
						{
							for (uint64_t addr = regions[i].start; addr < regions[i].end; addr += kPageSize)
							{
								const uint64_t off = addr - baseAddr;
								const uint8_t* ptr = memory_base + off;
								if (IsZeroPage(ptr))
									continue;
								h = Mix64(h, off);
								h = HashBytes(h, ptr, kPageSize);
							}
						}
						if (arg.walk_end <= cur)
							break;
						cur = arg.walk_end;
					}
				}
#endif
				return h;
			}

			void CaptureReferencePages(const std::deque<FrameSnapshot>& history, size_t fromIdx,
				std::unordered_map<uint32_t, std::vector<uint8_t>>& outPages)
			{
				outPages.clear();
				for (size_t i = fromIdx; i < history.size(); ++i)
				{
					for (const auto& up : history[i].undoFromPrev.pages)
					{
						if (outPages.find(up.pageIdx) == outPages.end())
						{
							std::vector<uint8_t> buf(kPageSize);
							std::memcpy(buf.data(), memory_base + (static_cast<size_t>(up.pageIdx) << 12), kPageSize);
							outPages.emplace(up.pageIdx, std::move(buf));
						}
					}
				}
			}

			void LogRamDiff(const std::unordered_map<uint32_t, std::vector<uint8_t>>& refPages)
			{
				size_t diffPages = 0;
				for (const auto& [pg, refBuf] : refPages)
				{
					const uint8_t* cur = memory_base + (static_cast<size_t>(pg) << 12);
					if (std::memcmp(cur, refBuf.data(), kPageSize) != 0)
					{
						if (diffPages < 12)
						{
							for (size_t off = 0; off < kPageSize; off += 4)
							{
								uint32_t a, b;
								std::memcpy(&a, refBuf.data() + off, 4);
								std::memcpy(&b, cur + off, 4);
								if (a != b)
								{
									cemuLog_log(LogType::Force, "[RollbackDiff] guest 0x{:08x}: runA=0x{:08x} runB=0x{:08x}",
										(pg << 12) + (uint32_t)off, a, b);
									break;
								}
							}
						}
						diffPages++;
					}
				}
				cemuLog_log(LogType::Force, "[RollbackDiff] total differing pages in touched set: {} / {}", diffPages, refPages.size());
			}

		private:
			void RefreshWritableSpans()
			{
				m_spans.clear();
				for (MMURange* r : memory_getMMURanges())
				{
					if (!r || !r->isMapped())
						continue;
					const auto id = r->areaId;
					// Skip read-only code areas (TEXT_AREA, TRAMPOLINE_AREA, CODE_LOW0, CODE_CAVE)
					if (id == MMU_MEM_AREA_ID::CODE_MAIN ||
						id == MMU_MEM_AREA_ID::CODE_TRAMPOLINE ||
						id == MMU_MEM_AREA_ID::CODE_LOW0 ||
						id == MMU_MEM_AREA_ID::CODE_CAVE ||
						id == MMU_MEM_AREA_ID::IOSU_PRIVATE)
						continue;
					m_spans.push_back({r->getBase(), r->getSize()});
				}
			}

			uint8_t* m_mirror = nullptr;
			int m_pagemapFd = -1;
			uint64_t m_ramXorHash = 0;
			std::vector<WritableSpan> m_spans;
		};

		// Global rollback state (only mutated on OSSched[core=0] thread)
		std::atomic<bool> g_active{false};
		std::atomic<bool> g_sessionRunning{false};
		std::atomic<bool> g_resimulating{false};
		std::atomic<bool> g_pendingBoundary{false};
		std::atomic<uint64_t> g_virtualCycles{0};
		uint64_t g_nextVsyncCycle = 0;
		uint64_t g_nextAxCycle = 0;
		uint64_t g_simFrame = 0;
		uint64_t g_bootSwapCount = 0;

		RollbackMemory g_mem;
		std::deque<FrameSnapshot> g_history;

		// BrawlOnline / GekkoNet networked rollback state
		RollbackNet g_net;
		std::vector<GekkoAdvanceOp> g_netOps;
		size_t g_netOpCursor = 0;
		GekkoAdvanceOp g_activeNetOp{};
		bool g_hasActiveNetOp = false;
		bool g_netFinishedLogged = false;

		// Self-test state machine (CEMU_ROLLBACK_TEST=1)
		enum class TestPhase : uint8_t
		{
			Off,
			WaitingStart,
			RunA,          // 8 frames baseline -> capture hashes + ref pages
			RunBVerify,    // Restore S0, re-run 8 frames identical inputs -> assert bit-exact
			RunCDiverge,   // Restore S0, re-run 8 frames divergent inputs -> assert different & stable
			StressLoop,    // Continuous 4-frame rollback every 12 frames for 400 frames
			Done,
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
			std::vector<double> restoreMs;
			std::vector<double> resim4Ms;
			std::vector<size_t> dirtyPages;
			uint64_t resimStartNs = 0;
		};

		TestState g_test;

		void InitConfigOnce()
		{
			static bool inited = false;
			if (inited)
				return;
			inited = true;
			if (g_net.InitFromEnv())
				return;
			const char* testEnv = std::getenv("CEMU_ROLLBACK_TEST");
			if (testEnv && testEnv[0] != '\0' && testEnv[0] != '0')
			{
				g_test.phase = TestPhase::WaitingStart;
				if (const char* sf = std::getenv("CEMU_ROLLBACK_START_FRAME"); sf && *sf)
					g_test.startBootFrame = std::strtoull(sf, nullptr, 10);
			}
		}

		PadInput SampleLocalNetInput(uint64_t frameIdx, double subframePhase)
		{
			PadInput out{};
			if (g_net.TryReadLocalScriptInput(frameIdx, subframePhase, out))
				return out;
			if (g_net.IsGCMode())
			{
				GameCube::PadStatus gc{};
				if (nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(0, gc, true))
				{
					out.hasRawGC = true;
					out.rawGC = gc;
					return out;
				}
			}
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
			}
			return out;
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
			if (captureMemoryDelta)
				g_mem.CaptureDelta(snap.undoFromPrev, logProf);
			else
				snap.undoFromPrev.pages.clear();

			coreinit::Rollback_CaptureThreads(snap.threadsBlob);
			coreinit::Rollback_CaptureAlarms(snap.alarmsBlob);
			GX2::Rollback_CaptureState(snap.gx2Blob);
			TCL::Rollback_CaptureState(snap.tclBlob);
			snd_core::Rollback_CaptureState(snap.audioBlob);
			vpad::Rollback_CaptureState(snap.vpadBlob);
			padscore::Rollback_CaptureState(snap.padscoreBlob);
			nsyshid::Rollback_CaptureState(snap.hidBlob);
			nn::hpad::Rollback_CaptureState(snap.hpadBlob);
			LatteTiming_CaptureRollbackState(snap.latteTimingBlob);
			snap.h264Snap = H264::Rollback_CaptureState();

			if (captureMemoryDelta && g_test.phase == TestPhase::StressLoop && !g_resimulating.load(std::memory_order_relaxed))
			{
				g_test.saveMs.push_back((double)(NowNs() - t0) / 1e6);
				g_test.dirtyPages.push_back(snap.undoFromPrev.pages.size());
			}
		}

		bool RestoreToFrame(uint64_t targetSimFrame, int32_t& coreIndexOut)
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

			const uint64_t t0 = NowNs();
			// First, capture any pages modified since the latest snapshot so we don't miss tail writes.
			UndoDelta tailDelta;
			g_mem.CaptureDelta(tailDelta);
			g_mem.ApplyUndo(tailDelta);

			// Walk undo deltas backwards from newest down to targetIdx + 1.
			for (size_t i = g_history.size(); i-- > targetIdx + 1;)
				g_mem.ApplyUndo(g_history[i].undoFromPrev);

			g_mem.ClearSoftDirty();

			// Trim history after targetIdx (keep targetIdx itself so we can restore to it again if needed).
			while (g_history.size() > targetIdx + 1)
				g_history.pop_back();

			const FrameSnapshot& snap = g_history[targetIdx];
			g_simFrame = snap.simFrame;
			coreIndexOut = snap.coreIndex;
			g_virtualCycles.store(snap.virtualCycles, std::memory_order_relaxed);
			g_nextVsyncCycle = snap.nextVsyncCycle;
			g_nextAxCycle = snap.nextAxCycle;
			ppcMainThreadDECCycleStart = snap.decStart;
			ppcMainThreadDECCycleValue = snap.decValue;
			ppcCyclesSince2000TimerClock = snap.cyclesSince2000Timer;

			coreinit::Rollback_RestoreThreads(snap.threadsBlob);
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

			const double ms = (double)(NowNs() - t0) / 1e6;
			if (g_test.phase == TestPhase::StressLoop)
				g_test.restoreMs.push_back(ms);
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
			return (a && a[0] && a[0] != '0') || (b && b[0] && b[0] != '0') || (c && c[0]);
		}();
		return enabled;
	}

	bool IsNetEnabled()
	{
		static const bool netEnabled = [] {
			const char* c = std::getenv("CEMU_NET_PEER");
			return c && c[0] != '\0';
		}();
		return netEnabled;
	}

	void InitDeterministicBootClock()
	{
		if (!IsNetEnabled())
			return;
		InitConfigOnce();
		constexpr uint64_t kBootStartCycles = 1'000'000'000ULL;
		g_virtualCycles.store(kBootStartCycles, std::memory_order_relaxed);
		g_nextVsyncCycle = kBootStartCycles + kVsyncPeriodCycles;
		g_nextAxCycle = kBootStartCycles + kAxPeriodCycles;
		g_active.store(true, std::memory_order_seq_cst);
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

	void EnsureWritable(void* ptr, size_t size)
	{
		g_mem.EnsureWritableRange(ptr, size);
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

	void AdvanceIdleToNextEvent(uint64_t soonestAlarmTimerTick)
	{
		if (!g_active.load(std::memory_order_relaxed))
			return;
		const uint64_t cur = g_virtualCycles.load(std::memory_order_relaxed);
		uint64_t target = std::min(g_nextVsyncCycle, g_nextAxCycle);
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
		if (cur >= g_nextAxCycle)
		{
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
		return g_simFrame;
	}

	bool TryGetRollbackInput(int32_t channel, PadInput& out)
	{
		if (g_net.IsConnected() && g_hasActiveNetOp && (channel == 0 || channel == 1))
		{
			if (g_net.IsGCMode())
				return false;
			out = g_activeNetOp.inputs[channel];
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
		return false;
	}

	bool TryGetRollbackGCInput(int32_t port, GameCube::PadStatus& out)
	{
		if (g_net.IsConnected() && g_net.IsGCMode() && g_hasActiveNetOp && (port == 0 || port == 1))
		{
			out = g_activeNetOp.gcInputs[port];
			return true;
		}
		return false;
	}

	void HandleBoundary(int32_t& coreIndex)
	{
		g_pendingBoundary.store(false, std::memory_order_relaxed);
		InitConfigOnce();
		g_bootSwapCount++;

		if (!g_sessionRunning.load(std::memory_order_relaxed))
		{
			if (g_net.IsConfigured())
			{
				if (g_bootSwapCount < g_net.StartBootFrame())
					return;
				// Freeze GPU & precompile, initialize 64KiB mprotect mirror, and run BrawlOnline/GekkoNet handshake!
				TCL::Rollback_WaitGpuIdle();
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (!g_mem.Init())
					return;
				g_simFrame = 0;
				g_history.clear();
				const uint64_t ramHash0 = g_mem.GetRamXorHash();
				const uint64_t thrHash0 = coreinit::Rollback_HashThreads();
				if (!g_net.StartSession(ramHash0, thrHash0))
					return;
				g_sessionRunning.store(true, std::memory_order_release);

				// Drive the very first GekkoNet step (Save(0) + Advance(0)) before leaving HandleBoundary!
				auto onSave = [&](int32_t frame, uint32_t* checksumOut) {
					const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
					g_simFrame = fKey;
					if (g_history.empty() || g_history.back().simFrame != fKey)
					{
						FrameSnapshot snap;
						CaptureSnapshot(snap, coreIndex, !g_history.empty());
						g_history.push_back(std::move(snap));
						while (g_history.size() > kMaxHistoryFrames)
							g_history.pop_front();
					}
					if (checksumOut)
						*checksumOut = FoldHash64(g_mem.GetRamXorHash() ^ coreinit::Rollback_HashThreads());
				};
				auto onLoad = [&](int32_t frame) -> bool {
					return RestoreToFrame(static_cast<uint64_t>(static_cast<int64_t>(frame)), coreIndex);
				};
				PadInput in0 = SampleLocalNetInput(0, 0.0);
				if (g_net.StepSession(in0, onSave, onLoad, g_netOps))
				{
					g_netOpCursor = 0;
					g_activeNetOp = g_netOps[0];
					g_hasActiveNetOp = true;
					g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
					g_resimulating.store(g_netOps.size() > 1, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.phase == TestPhase::WaitingStart && g_bootSwapCount >= g_test.startBootFrame)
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
				if (PoyoBridge::IsEnabled())
					PoyoBridge::WaitForPrecompile();
				if (!g_mem.Init())
				{
					g_active.store(false, std::memory_order_release);
					g_test.phase = TestPhase::Done;
					return;
				}
				g_sessionRunning.store(true, std::memory_order_release);
				g_simFrame = 0;
				g_history.clear();

				// Capture baseline snapshot S0 (before any delta).
				FrameSnapshot s0;
				CaptureSnapshot(s0, coreIndex, false);
				g_history.push_back(std::move(s0));

				g_test.baseSimFrame = 0;
				g_test.phase = TestPhase::RunA;
				cemuLog_log(LogType::Force, "[RollbackTest] Activated deterministic rollback at bootFrame={}, captured S0 (threadsBlob={} B, vcyc={}, flipReq={}, flipReqBE={}, flipExecBE={})",
					g_bootSwapCount, g_history.back().threadsBlob.size(), g_virtualCycles.load(std::memory_order_relaxed),
					LatteGPUState.flipRequestCount.load(),
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) : 0u,
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) : 0u);
			}
			return;
		}

		// Active rollback session: drain GPU on rendered frames before scanning dirty pages.
		if (!g_resimulating.load(std::memory_order_relaxed))
			TCL::Rollback_WaitGpuIdle();

		// ---- BrawlOnline / GekkoNet networked rollback loop ----
		if (g_net.IsConnected())
		{
			auto saveFrameSlot = [&](int32_t frame, uint32_t* checksumOut) {
				const uint64_t fKey = static_cast<uint64_t>(static_cast<int64_t>(frame));
				g_simFrame = fKey;
				if (g_history.empty() || g_history.back().simFrame != fKey)
				{
					FrameSnapshot snap;
					CaptureSnapshot(snap, coreIndex, true);
					g_history.push_back(std::move(snap));
					while (g_history.size() > kMaxHistoryFrames)
						g_history.pop_front();
				}
				if (checksumOut)
				{
					const uint64_t rh = g_mem.GetRamXorHash();
					const uint64_t th = coreinit::Rollback_HashThreads();
					*checksumOut = FoldHash64(rh ^ th);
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
				g_netOpCursor++;
				g_activeNetOp = g_netOps[g_netOpCursor];
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_resimulating.store(g_netOpCursor + 1 < g_netOps.size(), std::memory_order_relaxed);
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
				return RestoreToFrame(static_cast<uint64_t>(static_cast<int64_t>(frame)), coreIndex);
			};

			const PadInput localIn = SampleLocalNetInput(nextLocalIdx, 0.0);
			if (g_net.StepSession(localIn, saveFrameSlot, onLoad, g_netOps))
			{
				g_netOpCursor = 0;
				g_activeNetOp = g_netOps[0];
				g_hasActiveNetOp = true;
				g_simFrame = static_cast<uint64_t>(g_activeNetOp.frame);
				g_resimulating.store(g_netOps.size() > 1, std::memory_order_relaxed);
			}
			return;
		}

		// Advance simulation frame counter & capture frame delta snapshot.
		g_simFrame++;
		FrameSnapshot snap;
		CaptureSnapshot(snap, coreIndex, true);
		g_history.push_back(std::move(snap));
		while (g_history.size() > kMaxHistoryFrames)
			g_history.pop_front();

		// Drive automated self-rollback verification & stress test if enabled.
		switch (g_test.phase)
		{
		case TestPhase::RunA:
			if (g_simFrame == g_test.baseSimFrame + 1)
			{
				g_test.hashRamA1 = g_mem.HashResidentRam();
				g_test.hashThrA1 = coreinit::Rollback_HashThreads();
				g_test.vcycA1 = g_virtualCycles.load(std::memory_order_relaxed);
				g_mem.CaptureReferencePages(g_history, 1, g_test.refPagesA1);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA frame 1: ramHash=0x{:016x} thrHash=0x{:016x} vcyc={} coreIdx={} dirty={} flipReq={} flipReqBE={} flipExecBE={}",
					g_test.hashRamA1, g_test.hashThrA1, g_test.vcycA1, coreIndex, g_history.back().undoFromPrev.pages.size(),
					LatteGPUState.flipRequestCount.load(),
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) : 0u,
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) : 0u);
			}
			if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_test.hashRamA = g_mem.HashResidentRam();
				g_test.hashThrA = coreinit::Rollback_HashThreads();
				g_mem.CaptureReferencePages(g_history, 1, g_test.refPagesA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunA finished frame {}: ramHash=0x{:016x} thrHash=0x{:016x} touchedPages={}",
					g_simFrame, g_test.hashRamA, g_test.hashThrA, g_test.refPagesA.size());
				if (!RestoreToFrame(g_test.baseSimFrame, coreIndex))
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
				const uint64_t hr1 = g_mem.HashResidentRam();
				const uint64_t ht1 = coreinit::Rollback_HashThreads();
				const uint64_t vc1 = g_virtualCycles.load(std::memory_order_relaxed);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunB frame 1: ramHash=0x{:016x} ({}) thrHash=0x{:016x} ({}) vcyc={} (d={}) coreIdx={} dirty={} flipReq={} flipReqBE={} flipExecBE={}",
					hr1, hr1 == g_test.hashRamA1 ? "MATCH" : "DIFF",
					ht1, ht1 == g_test.hashThrA1 ? "MATCH" : "DIFF",
					vc1, (int64_t)(vc1 - g_test.vcycA1), coreIndex, g_history.back().undoFromPrev.pages.size(),
					LatteGPUState.flipRequestCount.load(),
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) : 0u,
					LatteGPUState.sharedArea ? _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) : 0u);
				if (hr1 != g_test.hashRamA1)
					g_mem.LogRamDiff(g_test.refPagesA1);
			}
			if (g_simFrame == g_test.baseSimFrame + 7)
			{
				// Render the final frame (frame 8) normally to match RunA's GPU state too.
				g_resimulating.store(false, std::memory_order_relaxed);
			}
			else if (g_simFrame >= g_test.baseSimFrame + 8)
			{
				g_resimulating.store(false, std::memory_order_relaxed);
				const uint64_t hashRamB = g_mem.HashResidentRam();
				const uint64_t hashThrB = coreinit::Rollback_HashThreads();
				const bool ramOk = (hashRamB == g_test.hashRamA);
				const bool thrOk = (hashThrB == g_test.hashThrA);
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 1 RunBVerify frame {}: ramHash=0x{:016x} ({}) thrHash=0x{:016x} ({})",
					g_simFrame, hashRamB, ramOk ? "EXACT MATCH" : "MISMATCH", hashThrB, thrOk ? "EXACT MATCH" : "MISMATCH");
				if (!ramOk)
					g_mem.LogRamDiff(g_test.refPagesA);

				// Proceed to Phase 2: divergent-input rollback from S0.
				if (RestoreToFrame(g_test.baseSimFrame, coreIndex))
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
				const uint64_t hashRamC = g_mem.HashResidentRam();
				const uint64_t hashThrC = coreinit::Rollback_HashThreads();
				cemuLog_log(LogType::Force, "[RollbackTest] Phase 2 RunCDiverge frame {}: ramHash=0x{:016x} (diverged={}) thrHash=0x{:016x}",
					g_simFrame, hashRamC, hashRamC != g_test.hashRamA ? "YES" : "NO", hashThrC);

				// Enter Phase 3: continuous 4-frame rollback stress test for 360 frames (30 rollbacks).
				g_test.phase = TestPhase::StressLoop;
				g_test.stressFramesDone = 0;
				g_test.stressRollbacksDone = 0;
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
			}
			break;

		case TestPhase::StressLoop:
			if (g_resimulating.load(std::memory_order_relaxed))
			{
				if (g_simFrame + 1 >= g_test.resimTargetFrame)
				{
					// Last resim frame renders normally
					g_resimulating.store(false, std::memory_order_relaxed);
				}
				return;
			}
			if (g_test.resimTargetFrame != 0 && g_simFrame >= g_test.resimTargetFrame)
			{
				const double ms = (double)(NowNs() - g_test.resimStartNs) / 1e6;
				g_test.resim4Ms.push_back(ms);
				g_test.resimTargetFrame = 0;
				g_test.divergeInput = false;
				g_test.stressRollbacksDone++;
				if (g_test.stressRollbacksDone >= 30)
				{
					double meanDirty = 0;
					for (size_t p : g_test.dirtyPages) meanDirty += (double)p;
					if (!g_test.dirtyPages.empty()) meanDirty /= g_test.dirtyPages.size();
					cemuLog_log(LogType::Force,
						"[RollbackTest] Phase 3 StressLoop COMPLETE ({} x 4-frame rollbacks): "
						"save_ms mean={:.2f} p50={:.2f} p95={:.2f} | dirtyPages mean={:.0f} ({:.2f} MiB) | "
						"restore_ms mean={:.2f} p50={:.2f} p95={:.2f} | "
						"4f_resim_ms mean={:.2f} p50={:.2f} p95={:.2f}",
						g_test.stressRollbacksDone,
						Mean(g_test.saveMs), Pct(g_test.saveMs, 0.5), Pct(g_test.saveMs, 0.95),
						meanDirty, meanDirty * 4.0 / 1024.0,
						Mean(g_test.restoreMs), Pct(g_test.restoreMs, 0.5), Pct(g_test.restoreMs, 0.95),
						Mean(g_test.resim4Ms), Pct(g_test.resim4Ms, 0.5), Pct(g_test.resim4Ms, 0.95));
					g_test.phase = TestPhase::Done;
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
				if (RestoreToFrame(target, coreIndex))
				{
					g_resimulating.store(true, std::memory_order_relaxed);
				}
			}
			break;

		default:
			break;
		}
	}
}
