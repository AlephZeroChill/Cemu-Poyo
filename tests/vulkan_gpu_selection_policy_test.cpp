// Unit and property tests for Vulkan physical device selection and ranking policy.
// Verifies discrete GPU preference over integrated/virtual/CPU devices when <vkDevice>
// is unset or stale, preservation of explicit user UUID overrides, and GetDevices() order.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGpuSelectionPolicy.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

namespace
{
	using VulkanGpuSelectionPolicy::DeviceCandidate;
	using VulkanGpuSelectionPolicy::DeviceUuid;
	using VulkanGpuSelectionPolicy::GetDeviceTypeName;
	using VulkanGpuSelectionPolicy::GetDeviceTypePriority;
	using VulkanGpuSelectionPolicy::GetSelectionReasonName;
	using VulkanGpuSelectionPolicy::HasExplicitDeviceUuid;
	using VulkanGpuSelectionPolicy::IsZeroUuid;
	using VulkanGpuSelectionPolicy::RankSuitableCandidateIndices;
	using VulkanGpuSelectionPolicy::SelectionReason;
	using VulkanGpuSelectionPolicy::SelectPhysicalDevice;

	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_gpu_selection_policy_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKGPU_CHECK(expr) Check((expr), #expr, __LINE__)

	DeviceUuid MakeUuid(uint8_t tag)
	{
		DeviceUuid uuid{};
		if (tag != 0)
		{
			for (size_t i = 0; i < uuid.size(); ++i)
				uuid[i] = static_cast<uint8_t>(tag + i);
		}
		return uuid;
	}

	DeviceCandidate MakeCandidate(
		const char* name,
		VkPhysicalDeviceType type,
		uint8_t uuidTag,
		bool suitable = true,
		uint32_t vendorId = 0,
		uint32_t deviceId = 0)
	{
		DeviceCandidate c{};
		c.name = name;
		c.uuid = MakeUuid(uuidTag);
		c.deviceType = type;
		c.vendorId = vendorId;
		c.deviceId = deviceId;
		c.suitable = suitable;
		return c;
	}

	void TestDualGpuDesktopAutoSelectsDiscrete()
	{
		// Dual-GPU desktop topology: Intel UHD 630 enumerates before RTX 2080 SUPER,
		// with unset all-zero <vkDevice> in settings.xml.
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Intel(R) UHD Graphics 630", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true, 0x8086, 0x3e98),
			MakeCandidate("NVIDIA GeForce RTX 2080 SUPER", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true, 0x10de, 0x1e81),
			MakeCandidate("Microsoft Basic Render Driver", VK_PHYSICAL_DEVICE_TYPE_CPU, 0x30, true, 0x1414, 0x008c),
		};

		const DeviceUuid unsetUuid{};
		VKGPU_CHECK(IsZeroUuid(unsetUuid));
		VKGPU_CHECK(!HasExplicitDeviceUuid(unsetUuid));

		const auto res = SelectPhysicalDevice(candidates, unsetUuid);
		VKGPU_CHECK(res.selectedIndex.has_value());
		VKGPU_CHECK(res.selectedIndex.value_or(999) == 1);
		VKGPU_CHECK(res.reason == SelectionReason::AutoSelected);

		// GetDevices() ranking must place RTX 2080 SUPER at index 0 so GeneralSettings2 default
		// dropdown selection matches auto-selection and never pins the iGPU on save.
		const auto ranked = RankSuitableCandidateIndices(candidates);
		VKGPU_CHECK(ranked.size() == 3);
		if (ranked.size() == 3)
		{
			VKGPU_CHECK(ranked[0] == 1);
			VKGPU_CHECK(ranked[1] == 0);
			VKGPU_CHECK(ranked[2] == 2);
		}
	}

	void TestExplicitUserUuidChoicePreserved()
	{
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Intel(R) UHD Graphics 630", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true, 0x8086, 0x3e98),
			MakeCandidate("NVIDIA GeForce RTX 2080 SUPER", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true, 0x10de, 0x1e81),
			MakeCandidate("llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 0x30, true, 0x10005, 0x0000),
		};

		// Explicit choice of integrated GPU must still be honored even with discrete GPU present.
		const auto pickIgpu = SelectPhysicalDevice(candidates, MakeUuid(0x10));
		VKGPU_CHECK(pickIgpu.selectedIndex.has_value() && *pickIgpu.selectedIndex == 0);
		VKGPU_CHECK(pickIgpu.reason == SelectionReason::ExplicitUuidMatch);

		// Explicit choice of discrete GPU must match directly.
		const auto pickDgpu = SelectPhysicalDevice(candidates, MakeUuid(0x20));
		VKGPU_CHECK(pickDgpu.selectedIndex.has_value() && *pickDgpu.selectedIndex == 1);
		VKGPU_CHECK(pickDgpu.reason == SelectionReason::ExplicitUuidMatch);

		// Explicit choice of CPU device must still be honored if suitable.
		const auto pickCpu = SelectPhysicalDevice(candidates, MakeUuid(0x30));
		VKGPU_CHECK(pickCpu.selectedIndex.has_value() && *pickCpu.selectedIndex == 2);
		VKGPU_CHECK(pickCpu.reason == SelectionReason::ExplicitUuidMatch);
	}

	void TestStaleOrUnsuitableUuidFallsBackToPreferredGpu()
	{
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Intel(R) UHD Graphics 630", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true),
			MakeCandidate("Old Discrete GPU (Unsuitable)", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x40, false),
			MakeCandidate("NVIDIA GeForce RTX 2080 SUPER", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true),
		};

		// Missing / removed GPU UUID must fall back to the discrete GPU, not index 0 (iGPU).
		const auto staleRes = SelectPhysicalDevice(candidates, MakeUuid(0x99));
		VKGPU_CHECK(staleRes.selectedIndex.has_value() && *staleRes.selectedIndex == 2);
		VKGPU_CHECK(staleRes.reason == SelectionReason::ConfiguredUuidNotFoundFallback);

		// UUID matching an unsuitable GPU must also fall back to the best suitable GPU.
		const auto unsuitableRes = SelectPhysicalDevice(candidates, MakeUuid(0x40));
		VKGPU_CHECK(unsuitableRes.selectedIndex.has_value() && *unsuitableRes.selectedIndex == 2);
		VKGPU_CHECK(unsuitableRes.reason == SelectionReason::ConfiguredUuidNotFoundFallback);
	}

	void TestUnsuitableDiscreteFallsBackToSuitableIntegrated()
	{
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Broken Discrete GPU", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, false),
			MakeCandidate("Intel(R) Iris(R) Xe Graphics", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true),
			MakeCandidate("llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 0x30, true),
		};

		const auto res = SelectPhysicalDevice(candidates, DeviceUuid{});
		VKGPU_CHECK(res.selectedIndex.has_value() && *res.selectedIndex == 1);
		VKGPU_CHECK(res.reason == SelectionReason::AutoSelected);

		const auto ranked = RankSuitableCandidateIndices(candidates);
		VKGPU_CHECK(ranked.size() == 2 && ranked[0] == 1 && ranked[1] == 2);
	}

	void TestExhaustiveAllTypePermutations()
	{
		const std::array<VkPhysicalDeviceType, 5> expectedOrder = {
			VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
			VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
			VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU,
			VK_PHYSICAL_DEVICE_TYPE_CPU,
			VK_PHYSICAL_DEVICE_TYPE_OTHER,
		};

		// Strict priority ordering check.
		for (size_t i = 0; i + 1 < expectedOrder.size(); ++i)
		{
			VKGPU_CHECK(GetDeviceTypePriority(expectedOrder[i]) > GetDeviceTypePriority(expectedOrder[i + 1]));
		}

		// Exhaustively verify all 5! = 120 permutations of all 5 device types.
		std::array<size_t, 5> perm = { 0, 1, 2, 3, 4 };
		size_t permCount = 0;
		do
		{
			std::vector<DeviceCandidate> candidates;
			candidates.reserve(5);
			size_t discreteIdx = 999;
			for (size_t i = 0; i < 5; ++i)
			{
				const VkPhysicalDeviceType t = expectedOrder[perm[i]];
				if (t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
					discreteIdx = i;
				candidates.push_back(MakeCandidate("GPU", t, static_cast<uint8_t>(0x50 + i), true));
			}

			const auto res = SelectPhysicalDevice(candidates, DeviceUuid{});
			VKGPU_CHECK(res.selectedIndex.has_value() && *res.selectedIndex == discreteIdx);
			VKGPU_CHECK(res.reason == SelectionReason::AutoSelected);

			const auto ranked = RankSuitableCandidateIndices(candidates);
			VKGPU_CHECK(ranked.size() == 5);
			if (ranked.size() == 5)
			{
				for (size_t r = 0; r < 5; ++r)
					VKGPU_CHECK(candidates[ranked[r]].deviceType == expectedOrder[r]);
			}
			++permCount;
		} while (std::next_permutation(perm.begin(), perm.end()));
		VKGPU_CHECK(permCount == 120);

		// Verify sub-tier winners when higher tiers are absent.
		for (size_t startTier = 1; startTier < expectedOrder.size(); ++startTier)
		{
			std::vector<size_t> subPerm(expectedOrder.size() - startTier);
			std::iota(subPerm.begin(), subPerm.end(), startTier);
			do
			{
				std::vector<DeviceCandidate> candidates;
				size_t winnerIdx = 999;
				for (size_t i = 0; i < subPerm.size(); ++i)
				{
					const VkPhysicalDeviceType t = expectedOrder[subPerm[i]];
					if (t == expectedOrder[startTier])
						winnerIdx = i;
					candidates.push_back(MakeCandidate("GPU", t, static_cast<uint8_t>(0x70 + i), true));
				}
				const auto res = SelectPhysicalDevice(candidates, DeviceUuid{});
				VKGPU_CHECK(res.selectedIndex.has_value() && *res.selectedIndex == winnerIdx);
			} while (std::next_permutation(subPerm.begin(), subPerm.end()));
		}
	}

	void TestSameTierPreservesEnumerationOrderAndHandlesDuplicateIcds()
	{
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Intel UHD 630 #1", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true),
			MakeCandidate("Primary RTX 4070", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true),
			MakeCandidate("Intel UHD 630 #2", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true),
			MakeCandidate("Secondary RTX 3090", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x21, true),
			MakeCandidate("llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 0x30, true),
		};

		const auto ranked = RankSuitableCandidateIndices(candidates);
		VKGPU_CHECK(ranked.size() == 5);
		if (ranked.size() == 5)
		{
			VKGPU_CHECK(ranked[0] == 1);
			VKGPU_CHECK(ranked[1] == 3);
			VKGPU_CHECK(ranked[2] == 0);
			VKGPU_CHECK(ranked[3] == 2);
			VKGPU_CHECK(ranked[4] == 4);
		}

		// Duplicate UUID where first entry is unsuitable and second entry is suitable:
		// explicit UUID match must select the suitable duplicate.
		const std::vector<DeviceCandidate> dupCandidates = {
			MakeCandidate("Dup GPU Unsuitable", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x44, false),
			MakeCandidate("Other Discrete", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x55, true),
			MakeCandidate("Dup GPU Suitable", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x44, true),
		};
		const auto dupRes = SelectPhysicalDevice(dupCandidates, MakeUuid(0x44));
		VKGPU_CHECK(dupRes.selectedIndex.has_value() && *dupRes.selectedIndex == 2);
		VKGPU_CHECK(dupRes.reason == SelectionReason::ExplicitUuidMatch);
	}

	void TestAllZeroDriverUuidNeverHijacksAutoSelection()
	{
		// Broken ICD reporting an all-zero deviceUUID must NOT be treated as an explicit match
		// when settings.xml vk_graphic_device_uuid is all-zero (unset).
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Broken Zero-UUID iGPU", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x00, true),
			MakeCandidate("NVIDIA GeForce RTX 2080 SUPER", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true),
		};

		const auto res = SelectPhysicalDevice(candidates, DeviceUuid{});
		VKGPU_CHECK(res.selectedIndex.has_value() && *res.selectedIndex == 1);
		VKGPU_CHECK(res.reason == SelectionReason::AutoSelected);
	}

	void TestEmptyAndAllUnsuitableFailClosed()
	{
		const std::vector<DeviceCandidate> empty;
		const auto emptyRes = SelectPhysicalDevice(empty, DeviceUuid{});
		VKGPU_CHECK(!emptyRes.selectedIndex.has_value());
		VKGPU_CHECK(emptyRes.reason == SelectionReason::NoSuitableDevice);
		VKGPU_CHECK(RankSuitableCandidateIndices(empty).empty());

		const std::vector<DeviceCandidate> allUnsuitable = {
			MakeCandidate("Unsuitable dGPU", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, false),
			MakeCandidate("Unsuitable iGPU", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, false),
		};
		const auto autoFail = SelectPhysicalDevice(allUnsuitable, DeviceUuid{});
		VKGPU_CHECK(!autoFail.selectedIndex.has_value());
		VKGPU_CHECK(autoFail.reason == SelectionReason::NoSuitableDevice);

		const auto explicitFail = SelectPhysicalDevice(allUnsuitable, MakeUuid(0x20));
		VKGPU_CHECK(!explicitFail.selectedIndex.has_value());
		VKGPU_CHECK(explicitFail.reason == SelectionReason::NoSuitableDevice);
	}

	void TestPreferredUuidOverrideOverload()
	{
		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Intel UHD 630", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x10, true),
			MakeCandidate("NVIDIA GeForce RTX 2080 SUPER", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x20, true),
		};

		// No preferredUuid + unset config -> auto-select discrete GPU.
		const auto r1 = SelectPhysicalDevice(candidates, std::nullopt, DeviceUuid{});
		VKGPU_CHECK(r1.selectedIndex.has_value() && *r1.selectedIndex == 1);
		VKGPU_CHECK(r1.reason == SelectionReason::AutoSelected);

		// All-zero preferredUuid + explicit config -> defers to explicit config.
		const auto r2 = SelectPhysicalDevice(candidates, DeviceUuid{}, MakeUuid(0x10));
		VKGPU_CHECK(r2.selectedIndex.has_value() && *r2.selectedIndex == 0);
		VKGPU_CHECK(r2.reason == SelectionReason::ExplicitUuidMatch);

		// Explicit preferredUuid overrides configuredUuid.
		const auto r3 = SelectPhysicalDevice(candidates, MakeUuid(0x20), MakeUuid(0x10));
		VKGPU_CHECK(r3.selectedIndex.has_value() && *r3.selectedIndex == 1);
		VKGPU_CHECK(r3.reason == SelectionReason::ExplicitUuidMatch);

		// Missing preferredUuid falls back to matching configuredUuid before highest-tier fallback.
		const auto r4 = SelectPhysicalDevice(candidates, MakeUuid(0x99), MakeUuid(0x10));
		VKGPU_CHECK(r4.selectedIndex.has_value() && *r4.selectedIndex == 0);
		VKGPU_CHECK(r4.reason == SelectionReason::ExplicitUuidMatch);

		// Missing preferredUuid + missing configuredUuid falls back to highest-tier suitable GPU.
		const auto r5 = SelectPhysicalDevice(candidates, MakeUuid(0x99), MakeUuid(0x88));
		VKGPU_CHECK(r5.selectedIndex.has_value() && *r5.selectedIndex == 1);
		VKGPU_CHECK(r5.reason == SelectionReason::ConfiguredUuidNotFoundFallback);

		// Missing preferredUuid + unset configuredUuid auto-selects highest-tier suitable GPU.
		const auto r6 = SelectPhysicalDevice(candidates, MakeUuid(0x99), DeviceUuid{});
		VKGPU_CHECK(r6.selectedIndex.has_value() && *r6.selectedIndex == 1);
		VKGPU_CHECK(r6.reason == SelectionReason::AutoSelected);
	}

	void TestUnknownDeviceTypeAndFormattingLabels()
	{
		const auto unknownType = static_cast<VkPhysicalDeviceType>(999);
		VKGPU_CHECK(GetDeviceTypePriority(unknownType) == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(unknownType), "unknown") == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU), "discrete") == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU), "integrated") == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU), "virtual") == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(VK_PHYSICAL_DEVICE_TYPE_CPU), "cpu") == 0);
		VKGPU_CHECK(std::strcmp(GetDeviceTypeName(VK_PHYSICAL_DEVICE_TYPE_OTHER), "other") == 0);

		VKGPU_CHECK(std::strcmp(GetSelectionReasonName(SelectionReason::ExplicitUuidMatch), "explicit-uuid") == 0);
		VKGPU_CHECK(std::strcmp(GetSelectionReasonName(SelectionReason::AutoSelected), "auto-preferred") == 0);
		VKGPU_CHECK(std::strcmp(GetSelectionReasonName(SelectionReason::ConfiguredUuidNotFoundFallback), "fallback-preferred") == 0);
		VKGPU_CHECK(std::strcmp(GetSelectionReasonName(SelectionReason::NoSuitableDevice), "none") == 0);

		const std::vector<DeviceCandidate> candidates = {
			MakeCandidate("Unknown Type", unknownType, 0x01, true),
			MakeCandidate("Software CPU", VK_PHYSICAL_DEVICE_TYPE_CPU, 0x02, true),
		};
		const auto res = SelectPhysicalDevice(candidates, DeviceUuid{});
		VKGPU_CHECK(res.selectedIndex.has_value() && *res.selectedIndex == 1);
	}

	void TestSeededPropertySweep()
	{
		const std::array<VkPhysicalDeviceType, 6> types = {
			VK_PHYSICAL_DEVICE_TYPE_OTHER,
			VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
			VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
			VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU,
			VK_PHYSICAL_DEVICE_TYPE_CPU,
			static_cast<VkPhysicalDeviceType>(77),
		};

		uint64_t rng = 0x417B06C0DE123456ULL;
		auto nextU32 = [&rng]() -> uint32_t {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			return static_cast<uint32_t>(rng);
		};

		for (int trial = 0; trial < 1000; ++trial)
		{
			const size_t n = nextU32() % 9;
			std::vector<DeviceCandidate> candidates;
			candidates.reserve(n);
			size_t suitableCount = 0;
			for (size_t i = 0; i < n; ++i)
			{
				const VkPhysicalDeviceType t = types[nextU32() % types.size()];
				const uint8_t tag = static_cast<uint8_t>(nextU32() % 6); // includes 0 and collisions
				const bool suitable = (nextU32() % 3) != 0;
				if (suitable)
					++suitableCount;
				candidates.push_back(MakeCandidate("GPU", t, tag, suitable));
			}

			const uint8_t reqTag = static_cast<uint8_t>(nextU32() % 8);
			const DeviceUuid reqUuid = MakeUuid(reqTag);

			const auto ranked = RankSuitableCandidateIndices(candidates);
			VKGPU_CHECK(ranked.size() == suitableCount);
			for (size_t r = 0; r < ranked.size(); ++r)
			{
				VKGPU_CHECK(ranked[r] < candidates.size());
				VKGPU_CHECK(candidates[ranked[r]].suitable);
				if (r > 0)
				{
					const uint8_t prevPrio = GetDeviceTypePriority(candidates[ranked[r - 1]].deviceType);
					const uint8_t currPrio = GetDeviceTypePriority(candidates[ranked[r]].deviceType);
					VKGPU_CHECK(prevPrio >= currPrio);
					if (prevPrio == currPrio)
						VKGPU_CHECK(ranked[r - 1] < ranked[r]);
				}
			}

			const auto res = SelectPhysicalDevice(candidates, reqUuid);
			if (suitableCount == 0)
			{
				VKGPU_CHECK(!res.selectedIndex.has_value());
				VKGPU_CHECK(res.reason == SelectionReason::NoSuitableDevice);
				continue;
			}

			VKGPU_CHECK(res.selectedIndex.has_value());
			const size_t picked = *res.selectedIndex;
			VKGPU_CHECK(picked < candidates.size());
			VKGPU_CHECK(candidates[picked].suitable);

			std::optional<size_t> expectedExplicit;
			if (HasExplicitDeviceUuid(reqUuid))
			{
				for (size_t i = 0; i < candidates.size(); ++i)
				{
					if (candidates[i].suitable && candidates[i].uuid == reqUuid)
					{
						expectedExplicit = i;
						break;
					}
				}
			}

			if (expectedExplicit.has_value())
			{
				VKGPU_CHECK(picked == *expectedExplicit);
				VKGPU_CHECK(res.reason == SelectionReason::ExplicitUuidMatch);
			}
			else
			{
				VKGPU_CHECK(picked == ranked.front());
				const SelectionReason expectedReason = HasExplicitDeviceUuid(reqUuid)
					? SelectionReason::ConfiguredUuidNotFoundFallback
					: SelectionReason::AutoSelected;
				VKGPU_CHECK(res.reason == expectedReason);
			}
		}
	}
}

int main()
{
	TestDualGpuDesktopAutoSelectsDiscrete();
	TestExplicitUserUuidChoicePreserved();
	TestStaleOrUnsuitableUuidFallsBackToPreferredGpu();
	TestUnsuitableDiscreteFallsBackToSuitableIntegrated();
	TestExhaustiveAllTypePermutations();
	TestSameTierPreservesEnumerationOrderAndHandlesDuplicateIcds();
	TestAllZeroDriverUuidNeverHijacksAutoSelection();
	TestEmptyAndAllUnsuitableFailClosed();
	TestPreferredUuidOverrideOverload();
	TestUnknownDeviceTypeAndFormattingLabels();
	TestSeededPropertySweep();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanGpuSelectionPolicyTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanGpuSelectionPolicyTest PASSED\n");
	return 0;
}
