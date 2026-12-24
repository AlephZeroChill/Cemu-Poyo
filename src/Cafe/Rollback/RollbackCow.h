#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Rollback
{
	struct WritableSpan
	{
		uint32_t base;
		uint32_t size;
	};

	struct CodeCaveRegion
	{
		uint64_t base;
		uint64_t size;
	};

	// Collects page-aligned WritableSpan entries for PatchGroup CODE_CAVE regions within
	// [caveBase, caveEnd), merging overlapping/adjacent regions and subtracting sorted
	// non-overlapping `mergedExcl`. Returns the number of merged regions before exclusion.
	inline size_t CollectCodeCaveSpans(uint64_t caveBase,
	                                   uint64_t caveEnd,
	                                   std::span<const CodeCaveRegion> regions,
	                                   const std::vector<std::pair<uint32_t, uint32_t>>& mergedExcl,
	                                   std::vector<WritableSpan>& outSpans,
	                                   uint64_t* outTotalBytes = nullptr)
	{
		if (outTotalBytes)
			*outTotalBytes = 0;
		if (caveEnd <= caveBase || regions.empty())
			return 0;

		constexpr uint64_t kPageMask = 4095ULL;
		std::vector<std::pair<uint64_t, uint64_t>> pgRanges;
		pgRanges.reserve(regions.size());
		for (const auto& reg : regions)
		{
			if (reg.size == 0 || reg.base < caveBase || reg.base >= caveEnd)
				continue;
			const uint64_t regEnd = (reg.size > caveEnd - reg.base) ? caveEnd : (reg.base + reg.size);
			const uint64_t a = std::max<uint64_t>(caveBase, reg.base & ~kPageMask);
			const uint64_t b = std::min<uint64_t>(caveEnd, (regEnd + kPageMask) & ~kPageMask);
			if (b > a)
				pgRanges.emplace_back(a, b);
		}
		if (pgRanges.empty())
			return 0;

		std::sort(pgRanges.begin(), pgRanges.end());
		std::vector<std::pair<uint64_t, uint64_t>> mergedPg;
		for (const auto& pr : pgRanges)
		{
			if (!mergedPg.empty() && pr.first <= mergedPg.back().second)
				mergedPg.back().second = std::max(mergedPg.back().second, pr.second);
			else
				mergedPg.push_back(pr);
		}

		uint64_t totalCaveBytes = 0;
		for (const auto& pr : mergedPg)
		{
			uint64_t cur = pr.first;
			const uint64_t end = pr.second;
			for (const auto& ex : mergedExcl)
			{
				if (static_cast<uint64_t>(ex.second) <= cur)
					continue;
				if (static_cast<uint64_t>(ex.first) >= end)
					break;
				if (static_cast<uint64_t>(ex.first) > cur)
				{
					const uint64_t len = static_cast<uint64_t>(ex.first) - cur;
					outSpans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(len)});
					totalCaveBytes += len;
				}
				cur = std::max<uint64_t>(cur, ex.second);
			}
			if (cur < end)
			{
				const uint64_t len = end - cur;
				outSpans.push_back({static_cast<uint32_t>(cur), static_cast<uint32_t>(len)});
				totalCaveBytes += len;
			}
		}
		if (outTotalBytes)
			*outTotalBytes = totalCaveBytes;
		return mergedPg.size();
	}

	struct CowCounters
	{
		uint64_t snapshots = 0;
		uint64_t restores = 0;
		uint64_t cleanRestores = 0;
		uint64_t dirtyRestores = 0;
		uint64_t faults = 0;
		uint64_t pagesPromoted = 0;
		uint64_t pagesCooled = 0;
		uint64_t pagesReprotected = 0;
		uint64_t pagesDiffed = 0;
		uint64_t granulesLogged = 0;
		uint64_t bytesLogged = 0;
	};

	struct CowSnapshotProfile
	{
		double totalMs = 0.0;
		double finalizeMs = 0.0;
		double unshadowedHashMs = 0.0;
		double settleMs = 0.0;
		double promoteMs = 0.0;
		size_t hotPages = 0;
		size_t openUnshadowed = 0;
		size_t cooledPages = 0;
		size_t dirtyPages = 0;
		size_t dirtyGranules = 0;
		size_t bytesLogged = 0;
		uint32_t faultsSincePrev = 0;
	};

	struct CowRestoreProfile
	{
		double totalMs = 0.0;
		double rewindMs = 0.0;
		double syncMs = 0.0;
		double settleMs = 0.0;
		bool liveClean = false;
		size_t logsRewound = 0;
		size_t granulesApplied = 0;
		size_t faultPagesApplied = 0;
		size_t hotPagesSynced = 0;
	};

	// Hybrid 4 KiB page-fault + cache-line shadow tracker for deterministic Wii U RAM snapshots:
	//   - Cold pages stay read-protected (4 KiB mprotect) with a signal-safe pre-allocated backup pool.
	//   - Frequently written pages stay writable and are tracked via 64-byte-aligned shadow copies.
	//   - Single-pass SIMD (AVX-512 / AVX2 / SSE2) diff + 64B cache-line undo arena + AES-NI XOR hash.
	//   - Parallel worker pool with work-stealing and concurrent host-state capture overlap.
	//   - Pooled per-frame delta arenas for zero steady-state heap churn.
	class CowTracker
	{
	public:
		static constexpr size_t kPageSize = 4096;
		static constexpr size_t kGranuleSize = 64;
		static constexpr size_t kGranulesPerPage = kPageSize / kGranuleSize; // 64
		static constexpr size_t kTotalPages = 1u << 20; // 4 GiB / 4 KiB = 1,048,576

		CowTracker();
		~CowTracker();

		CowTracker(const CowTracker&) = delete;
		CowTracker& operator=(const CowTracker&) = delete;

		// Arms 4 KiB write protection over `spans`, opens baseline snapshot S0, and computes the
		// initial resident RAM XOR hash. Returns S0's snapId (>= 1), or 0 on failure.
		uint64_t Init(uint8_t* memBase, const std::vector<WritableSpan>& spans);

		// Disarms write protection and releases resources.
		void Shutdown();

		bool IsArmed() const noexcept;

		// Must be called before host/HLE/GPU writes into tracked guest RAM to ensure the page is
		// recorded and writable without taking a SIGSEGV inside kernel/driver code.
		void EnsureWritableRange(void* ptr, size_t size);

		// Finalizes changes since the previous snapshot into the current open delta log, updates
		// shadows + (optionally) incremental RAM hash, cools/reprotects idle pages, opens the next
		// delta log, and promotes newly-faulted pages into the shadow set.
		// Optional `alongside` callback (must NOT touch tracked guest RAM!) runs concurrently on
		// a worker thread during the parallel hot-page SIMD scan.
		uint64_t Snapshot(CowSnapshotProfile* profOut = nullptr, const std::function<void()>& alongside = {},
		                  bool isResim = false, bool computeHash = true);

		// Restores guest RAM, shadows, and incremental RAM hash back to `targetSnapId` (keeping
		// `targetSnapId` open so it can be restored again).
		// If `liveCleanHint` is true and no unshadowed faults occurred since the newest snapshot,
		// takes the zero-scan fast path (rewinding only logged 64-byte granules).
		bool Restore(uint64_t targetSnapId, bool liveCleanHint = false,
		             CowRestoreProfile* profOut = nullptr, const std::function<void()>& alongside = {});

		// O(1) FIFO drop of the oldest snapshot, recycling its delta arena and fault buffers.
		void DropOldest();

		// Current incremental 64-byte-granule XOR hash of tracked resident RAM at the newest snapshot.
		uint64_t GetRamXorHash() const noexcept;

		// Full scan of resident tracked RAM using the exact same 64-byte granule hash (for S0 / verification).
		uint64_t HashResidentRam() const;

		// Debug/verification helpers (for RunA/RunB diff diagnostics and dirty-region profiling).
		void CaptureTouchedPages(uint64_t sinceSnapId, std::unordered_map<uint32_t, std::vector<uint8_t>>& outPages) const;
		void LogRamDiff(const std::unordered_map<uint32_t, std::vector<uint8_t>>& refPages) const;
		bool VerifyLiveMatchesShadow(size_t* outDiffPages = nullptr) const;
		void DumpDirtyHeatmap(const char* path) const;

		uint64_t CurrentSnapId() const noexcept;
		size_t HotPageCount() const noexcept;
		size_t ActiveLogCount() const noexcept;
		const CowCounters& GetCounters() const noexcept;
		const char* ActiveSimdName() const noexcept;
		int ActiveWorkerCount() const noexcept;

		struct Impl;
	private:
		Impl* m_impl = nullptr;
	};

	// Immutable sparse RAM snapshot for Gameplay-Only Rollback (captured once at clean idle CSS,
	// restored before every Game 1 / Game 2+ / Salty Runback with zero CoW overhead in menus).
	class BaseRamSnapshot
	{
	public:
		BaseRamSnapshot();
		~BaseRamSnapshot();

		BaseRamSnapshot(const BaseRamSnapshot&) = delete;
		BaseRamSnapshot& operator=(const BaseRamSnapshot&) = delete;

		bool Capture(uint8_t* memBase, const std::vector<WritableSpan>& spans);
		bool Restore(uint8_t* memBase, size_t* outRestoredPages = nullptr, size_t* outZeroedPages = nullptr) const;
		void Clear();

		bool IsValid() const noexcept;
		size_t SavedPageCount() const noexcept;
		size_t SavedBytes() const noexcept;

		struct Impl;
	private:
		Impl* m_impl = nullptr;
	};
} // namespace Rollback
