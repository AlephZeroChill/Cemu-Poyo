// Unit tests for Vulkan ring-allocator upload buffer step-down and OOM fallback logic.
// Ensures failed CreateBuffer/vkMapMemory allocations reclaim idle buffers, step down
// cleanly to smaller buffer sizes without violating sizeRequiredForAlloc, and terminate
// cleanly on total exhaustion instead of null-dereferencing inside the Vulkan driver.

#include "Cafe/HW/Latte/Renderer/Vulkan/VKRUploadBufferFallback.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vkr_upload_buffer_fallback_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKRFB_CHECK(expr) Check((expr), #expr, __LINE__)

	constexpr uint32_t kMiB = 1024u * 1024u;
	constexpr uint32_t kKiB = 1024u;

	void TestHappyPathNoStepDown()
	{
		std::vector<uint32_t> tried;
		int reclaimCalls = 0;
		int failCalls = 0;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			64u * kKiB,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return true;
			},
			[&]() -> bool {
				++reclaimCalls;
				return true;
			},
			[&](uint32_t, uint32_t) {
				++failCalls;
			});

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.allocatedSize == 32u * kMiB);
		VKRFB_CHECK(res.attempts == 1u);
		VKRFB_CHECK(!res.reclaimedBeforeStepDown);
		VKRFB_CHECK(!res.steppedDown);
		VKRFB_CHECK(reclaimCalls == 0);
		VKRFB_CHECK(failCalls == 0);
		VKRFB_CHECK(tried.size() == 1u && tried[0] == 32u * kMiB);
	}

	void TestReclaimRecoversWithoutStepDown()
	{
		std::vector<uint32_t> tried;
		bool memoryReclaimed = false;
		int reclaimCalls = 0;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			512u * kKiB,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return memoryReclaimed && sz <= 32u * kMiB;
			},
			[&]() -> bool {
				++reclaimCalls;
				memoryReclaimed = true;
				return true;
			},
			[&](uint32_t, uint32_t) {});

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.allocatedSize == 32u * kMiB);
		VKRFB_CHECK(res.attempts == 2u);
		VKRFB_CHECK(res.reclaimedBeforeStepDown);
		VKRFB_CHECK(!res.steppedDown);
		VKRFB_CHECK(reclaimCalls == 1);
		VKRFB_CHECK(tried.size() == 2u && tried[0] == 32u * kMiB && tried[1] == 32u * kMiB);
	}

	void TestStepDownSucceedsUnderLowRam()
	{
		std::vector<uint32_t> tried;
		std::vector<uint32_t> nextHints;
		constexpr uint32_t kSimulatedAvailableMax = 4u * kMiB;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			128u * kKiB,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return sz <= kSimulatedAvailableMax;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t nextSz) { nextHints.push_back(nextSz); });

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.allocatedSize == 4u * kMiB);
		VKRFB_CHECK(res.steppedDown);
		VKRFB_CHECK(res.attempts == 4u);
		VKRFB_CHECK(tried.size() == 4u);
		VKRFB_CHECK(tried[0] == 32u * kMiB);
		VKRFB_CHECK(tried[1] == 16u * kMiB);
		VKRFB_CHECK(tried[2] == 8u * kMiB);
		VKRFB_CHECK(tried[3] == 4u * kMiB);
		VKRFB_CHECK(nextHints.size() == 3u);
		VKRFB_CHECK(nextHints[0] == 16u * kMiB);
		VKRFB_CHECK(nextHints[1] == 8u * kMiB);
		VKRFB_CHECK(nextHints[2] == 4u * kMiB);
	}

	void TestStepDownNeverDropsBelowRequiredSize()
	{
		// Non-power-of-two required size: 3 MiB with 32 MiB default chunk.
		// Must step 32 -> 16 -> 8 -> 4 -> 3 MiB and stop at 3 MiB (never < 3 MiB).
		constexpr uint32_t kRequired = 3u * kMiB;
		std::vector<uint32_t> tried;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			kRequired,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return sz <= kRequired;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t) {});

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.allocatedSize == kRequired);
		VKRFB_CHECK(res.allocatedSize >= kRequired);
		VKRFB_CHECK(tried.size() == 5u);
		VKRFB_CHECK(tried[0] == 32u * kMiB);
		VKRFB_CHECK(tried[1] == 16u * kMiB);
		VKRFB_CHECK(tried[2] == 8u * kMiB);
		VKRFB_CHECK(tried[3] == 4u * kMiB);
		VKRFB_CHECK(tried[4] == 3u * kMiB);
	}

	void TestLargeRequiredExceedingDefaultChunk()
	{
		// Required 33 MiB with 32 MiB default chunk -> initial 64 MiB.
		// If 64 MiB fails, must step down to 33 MiB and succeed.
		constexpr uint32_t kRequired = 33u * kMiB;
		std::vector<uint32_t> tried;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			kRequired,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return sz <= 40u * kMiB;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t) {});

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.initialSize == 64u * kMiB);
		VKRFB_CHECK(res.minAllocSize == 33u * kMiB);
		VKRFB_CHECK(res.allocatedSize == 33u * kMiB);
		VKRFB_CHECK(res.steppedDown);
		VKRFB_CHECK(tried.size() == 2u && tried[0] == 64u * kMiB && tried[1] == 33u * kMiB);
	}

	void TestTotalExhaustionTerminatesStrictlyDecreasing()
	{
		std::vector<uint32_t> tried;
		uint32_t finalNextHint = 12345u;

		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			64u * kKiB,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				tried.push_back(sz);
				return false;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t nextSz) { finalNextHint = nextSz; });

		VKRFB_CHECK(!res.succeeded);
		VKRFB_CHECK(res.allocatedSize == 0u);
		VKRFB_CHECK(res.minAllocSize == VKRUploadBufferFallback::kDefaultMinStepDownBytes);
		VKRFB_CHECK(finalNextHint == 0u);
		VKRFB_CHECK(!tried.empty());
		VKRFB_CHECK(tried.front() == 32u * kMiB);
		VKRFB_CHECK(tried.back() == VKRUploadBufferFallback::kDefaultMinStepDownBytes);
		for (size_t i = 1; i < tried.size(); ++i)
		{
			VKRFB_CHECK(tried[i] < tried[i - 1]);
		}
	}

	void TestBoundaryAndOverflowSafety()
	{
		// Zero required size must still produce valid bounded sizes and terminate.
		const uint32_t zeroInit = VKRUploadBufferFallback::ComputeInitialAllocSize(0u, 32u * kMiB);
		const uint32_t zeroMin = VKRUploadBufferFallback::ComputeMinAllocSize(0u, 32u * kMiB);
		VKRFB_CHECK(zeroInit == 32u * kMiB);
		VKRFB_CHECK(zeroMin == VKRUploadBufferFallback::kDefaultMinStepDownBytes);

		// Overflow edge case: sizeRequired near UINT32_MAX must not wrap or hang.
		constexpr uint32_t kHuge = 0xFFFFFFFFu;
		const uint32_t hugeInit = VKRUploadBufferFallback::ComputeInitialAllocSize(kHuge, 32u * kMiB);
		const uint32_t hugeMin = VKRUploadBufferFallback::ComputeMinAllocSize(kHuge, 32u * kMiB);
		VKRFB_CHECK(hugeInit == kHuge);
		VKRFB_CHECK(hugeMin == kHuge);

		uint32_t hugeAttempts = 0;
		const auto hugeRes = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			kHuge,
			32u * kMiB,
			[&](uint32_t) -> bool {
				++hugeAttempts;
				return false;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t) {});
		VKRFB_CHECK(!hugeRes.succeeded);
		VKRFB_CHECK(hugeAttempts == 1u);

		// Zero defaultChunkSize defensive guard.
		const uint32_t zeroChunkInit = VKRUploadBufferFallback::ComputeInitialAllocSize(8192u, 0u);
		VKRFB_CHECK(zeroChunkInit == 8192u);
	}

	void TestSimulatedMapFailureCleansUpAndStepsDown()
	{
		// Simulate CreateBuffer succeeding at 32 MiB / 16 MiB while vkMapMemory fails above 8 MiB.
		int liveBuffers = 0;
		const auto res = VKRUploadBufferFallback::AllocateWithReclaimAndStepDown(
			256u * kKiB,
			32u * kMiB,
			[&](uint32_t sz) -> bool {
				// Simulate CreateBuffer succeeding
				++liveBuffers;
				// Simulate vkMapMemory failing for sizes > 8 MiB
				const bool mapOk = (sz <= 8u * kMiB);
				if (!mapOk)
				{
					// Cleanup path must destroy the unmapped buffer before returning false
					--liveBuffers;
					return false;
				}
				return true;
			},
			[&]() -> bool { return false; },
			[&](uint32_t, uint32_t) {});

		VKRFB_CHECK(res.succeeded);
		VKRFB_CHECK(res.allocatedSize == 8u * kMiB);
		VKRFB_CHECK(liveBuffers == 1);
	}
}

int main()
{
	TestHappyPathNoStepDown();
	TestReclaimRecoversWithoutStepDown();
	TestStepDownSucceedsUnderLowRam();
	TestStepDownNeverDropsBelowRequiredSize();
	TestLargeRequiredExceedingDefaultChunk();
	TestTotalExhaustionTerminatesStrictlyDecreasing();
	TestBoundaryAndOverflowSafety();
	TestSimulatedMapFailureCleansUpAndStepsDown();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "vkr_upload_buffer_fallback_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("vkr_upload_buffer_fallback_test: PASS\n");
	return 0;
}
