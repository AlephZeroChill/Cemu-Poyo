// Unit tests for VulkanRenderer deferred fence-tracked ImGui texture deletion
// (VKRDeferredImguiDelete). Verifies:
// 1. Null IDs are ignored and duplicate enqueues retain the maximum retire cmdBufferId
//    so a texture can never be double-freed or freed before the latest GPU use retires.
// 2. ExtractRetired strictly follows HasCommandBufferFinished(id) == (finished > id),
//    leaving in-flight textures queued and retiring completed ones without WaitDeviceIdle.
// 3. ExtractAll drains all remaining entries on Shutdown/RecreateSwapchain after WaitDeviceIdle.
// 4. 500-frame live hover churn stays bounded to the GPU in-flight window with zero leaks
//    and zero premature/double destructions.

#include "Cafe/HW/Latte/Renderer/Vulkan/VKRDeferredImguiDelete.h"

#include <cstdint>
#include <cstdio>
#include <unordered_set>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vkr_deferred_imgui_delete_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKR_DEFER_CHECK(expr) Check((expr), #expr, __LINE__)

	void TestNullAndDeduplication()
	{
		std::vector<VKRDeferredImguiDelete::Entry> q;
		void* texA = reinterpret_cast<void*>(0x1001u);
		void* texB = reinterpret_cast<void*>(0x1002u);

		VKRDeferredImguiDelete::Enqueue(q, nullptr, 5u);
		VKR_DEFER_CHECK(q.empty());

		VKRDeferredImguiDelete::Enqueue(q, texA, 10u);
		VKRDeferredImguiDelete::Enqueue(q, texB, 12u);
		// Duplicate enqueue with lower cmdId must keep max (10u).
		VKRDeferredImguiDelete::Enqueue(q, texA, 7u);
		VKR_DEFER_CHECK(q.size() == 2u);
		VKR_DEFER_CHECK(q[0].id == texA && q[0].retireCmdBufferId == 10u);

		// Duplicate enqueue with higher cmdId must extend fence lifetime (15u).
		VKRDeferredImguiDelete::Enqueue(q, texA, 15u);
		VKR_DEFER_CHECK(q.size() == 2u);
		VKR_DEFER_CHECK(q[0].id == texA && q[0].retireCmdBufferId == 15u);

		uint64_t finished = 12u;
		auto hasFinished = [&](uint64_t id) { return finished > id; };

		// At finished == 12, neither 12 nor 15 has retired (HasCommandBufferFinished uses >).
		auto r0 = VKRDeferredImguiDelete::ExtractRetired(q, hasFinished);
		VKR_DEFER_CHECK(r0.empty());
		VKR_DEFER_CHECK(q.size() == 2u);

		// At finished == 13, texB (12) retires while texA (15) stays queued.
		finished = 13u;
		auto r1 = VKRDeferredImguiDelete::ExtractRetired(q, hasFinished);
		VKR_DEFER_CHECK(r1.size() == 1u && r1[0] == texB);
		VKR_DEFER_CHECK(q.size() == 1u && q[0].id == texA);

		// At finished == 16, texA (15) retires and queue is empty.
		finished = 16u;
		auto r2 = VKRDeferredImguiDelete::ExtractRetired(q, hasFinished);
		VKR_DEFER_CHECK(r2.size() == 1u && r2[0] == texA);
		VKR_DEFER_CHECK(q.empty());
	}

	void TestForceDrainAllOnShutdownOrSwapchainRecreate()
	{
		std::vector<VKRDeferredImguiDelete::Entry> q;
		void* t1 = reinterpret_cast<void*>(0x2001u);
		void* t2 = reinterpret_cast<void*>(0x2002u);
		void* t3 = reinterpret_cast<void*>(0x2003u);

		VKRDeferredImguiDelete::Enqueue(q, t1, 100u);
		VKRDeferredImguiDelete::Enqueue(q, t2, 101u);
		VKRDeferredImguiDelete::Enqueue(q, t3, 102u);

		auto all = VKRDeferredImguiDelete::ExtractAll(q);
		VKR_DEFER_CHECK(all.size() == 3u);
		VKR_DEFER_CHECK(all[0] == t1 && all[1] == t2 && all[2] == t3);
		VKR_DEFER_CHECK(q.empty());

		auto again = VKRDeferredImguiDelete::ExtractAll(q);
		VKR_DEFER_CHECK(again.empty());
	}

	void TestHighChurnOverlayHoverFrames()
	{
		std::vector<VKRDeferredImguiDelete::Entry> q;
		std::unordered_set<uintptr_t> liveSet;
		std::unordered_set<uintptr_t> destroyedSet;
		size_t peakQueuedBeforeRetire = 0u;
		size_t peakQueuedAfterRetire = 0u;
		constexpr uint64_t kGpuInFlightLag = 3u;
		constexpr uint64_t kFrames = 500u;

		for (uint64_t frame = 1u; frame <= kFrames; ++frame)
		{
			const uint64_t currentCmdId = frame;
			void* tex = reinterpret_cast<void*>(static_cast<uintptr_t>(0x10000u + frame));
			liveSet.insert(reinterpret_cast<uintptr_t>(tex));
			VKRDeferredImguiDelete::Enqueue(q, tex, currentCmdId);
			if (q.size() > peakQueuedBeforeRetire)
				peakQueuedBeforeRetire = q.size();

			const uint64_t finishedCount = (frame > kGpuInFlightLag) ? (frame - kGpuInFlightLag) : 0u;
			auto retired = VKRDeferredImguiDelete::ExtractRetired(
				q, [&](uint64_t retireId) { return finishedCount > retireId; });
			if (q.size() > peakQueuedAfterRetire)
				peakQueuedAfterRetire = q.size();
			for (void* id : retired)
			{
				const uintptr_t key = reinterpret_cast<uintptr_t>(id);
				const uint64_t originFrame = key - 0x10000u;
				VKR_DEFER_CHECK(finishedCount > originFrame); // Never freed while GPU still in flight
				VKR_DEFER_CHECK(liveSet.erase(key) == 1u);
				VKR_DEFER_CHECK(destroyedSet.insert(key).second); // Never double-freed
			}
		}

		// Queue stays tightly bounded to the strict (finished > retireId) in-flight window.
		VKR_DEFER_CHECK(peakQueuedBeforeRetire == kGpuInFlightLag + 2u);
		VKR_DEFER_CHECK(peakQueuedAfterRetire == kGpuInFlightLag + 1u);

		// Final drain after WaitDeviceIdle retires remaining in-flight textures cleanly.
		auto tail = VKRDeferredImguiDelete::ExtractAll(q);
		for (void* id : tail)
		{
			const uintptr_t key = reinterpret_cast<uintptr_t>(id);
			VKR_DEFER_CHECK(liveSet.erase(key) == 1u);
			VKR_DEFER_CHECK(destroyedSet.insert(key).second);
		}
		VKR_DEFER_CHECK(q.empty());
		VKR_DEFER_CHECK(liveSet.empty());
		VKR_DEFER_CHECK(destroyedSet.size() == kFrames);
	}
} // namespace

int main()
{
	TestNullAndDeduplication();
	TestForceDrainAllOnShutdownOrSwapchainRecreate();
	TestHighChurnOverlayHoverFrames();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "vkr_deferred_imgui_delete_test: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("vkr_deferred_imgui_delete_test: ALL PASS\n");
	return 0;
}
