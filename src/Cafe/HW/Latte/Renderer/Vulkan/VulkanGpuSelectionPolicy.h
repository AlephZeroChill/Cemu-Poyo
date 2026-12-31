#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace VulkanGpuSelectionPolicy
{
	static_assert(VK_UUID_SIZE == 16, "Vulkan device UUID size mismatch");

	using DeviceUuid = std::array<uint8_t, VK_UUID_SIZE>;

	struct DeviceCandidate
	{
		std::string name;
		DeviceUuid uuid{};
		VkPhysicalDeviceType deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
		uint32_t vendorId = 0;
		uint32_t deviceId = 0;
		bool suitable = false;
	};

	enum class SelectionReason
	{
		NoSuitableDevice,
		ExplicitUuidMatch,
		AutoSelected,
		ConfiguredUuidNotFoundFallback,
	};

	struct SelectionResult
	{
		std::optional<size_t> selectedIndex;
		SelectionReason reason = SelectionReason::NoSuitableDevice;
	};

	inline constexpr bool IsZeroUuid(const DeviceUuid& uuid) noexcept
	{
		for (uint8_t byte : uuid)
		{
			if (byte != 0)
				return false;
		}
		return true;
	}

	inline constexpr bool HasExplicitDeviceUuid(const DeviceUuid& uuid) noexcept
	{
		return !IsZeroUuid(uuid);
	}

	inline constexpr uint8_t GetDeviceTypePriority(VkPhysicalDeviceType deviceType) noexcept
	{
		switch (deviceType)
		{
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
			return 4;
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
			return 3;
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
			return 2;
		case VK_PHYSICAL_DEVICE_TYPE_CPU:
			return 1;
		case VK_PHYSICAL_DEVICE_TYPE_OTHER:
		default:
			return 0;
		}
	}

	inline constexpr const char* GetDeviceTypeName(VkPhysicalDeviceType deviceType) noexcept
	{
		switch (deviceType)
		{
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
			return "discrete";
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
			return "integrated";
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
			return "virtual";
		case VK_PHYSICAL_DEVICE_TYPE_CPU:
			return "cpu";
		case VK_PHYSICAL_DEVICE_TYPE_OTHER:
			return "other";
		default:
			return "unknown";
		}
	}

	inline constexpr const char* GetSelectionReasonName(SelectionReason reason) noexcept
	{
		switch (reason)
		{
		case SelectionReason::ExplicitUuidMatch:
			return "explicit-uuid";
		case SelectionReason::AutoSelected:
			return "auto-preferred";
		case SelectionReason::ConfiguredUuidNotFoundFallback:
			return "fallback-preferred";
		case SelectionReason::NoSuitableDevice:
		default:
			return "none";
		}
	}

	// Returns indices of suitable devices ordered by hardware tier preference
	// (DISCRETE_GPU > INTEGRATED_GPU > VIRTUAL_GPU > CPU > OTHER), preserving
	// Vulkan loader enumeration order within the same tier.
	inline std::vector<size_t> RankSuitableCandidateIndices(const std::vector<DeviceCandidate>& candidates)
	{
		std::vector<size_t> ranked;
		ranked.reserve(candidates.size());
		for (size_t i = 0; i < candidates.size(); ++i)
		{
			if (candidates[i].suitable)
				ranked.push_back(i);
		}
		std::stable_sort(ranked.begin(), ranked.end(), [&candidates](size_t lhs, size_t rhs) {
			return GetDeviceTypePriority(candidates[lhs].deviceType) >
				GetDeviceTypePriority(candidates[rhs].deviceType);
		});
		return ranked;
	}

	// Selects a suitable physical device:
	//  1. If requestedUuid is non-zero and matches a suitable candidate, selects it verbatim.
	//  2. If requestedUuid is unset (all zero), selects the highest-priority suitable candidate.
	//  3. If requestedUuid is non-zero but unmatched or unsuitable, falls back to the highest-priority
	//     suitable candidate rather than raw enumeration index 0.
	inline SelectionResult SelectPhysicalDevice(
		const std::vector<DeviceCandidate>& candidates,
		const DeviceUuid& requestedUuid)
	{
		const std::vector<size_t> rankedSuitable = RankSuitableCandidateIndices(candidates);
		if (rankedSuitable.empty())
			return { std::nullopt, SelectionReason::NoSuitableDevice };

		if (HasExplicitDeviceUuid(requestedUuid))
		{
			for (size_t i = 0; i < candidates.size(); ++i)
			{
				if (candidates[i].suitable && candidates[i].uuid == requestedUuid)
					return { i, SelectionReason::ExplicitUuidMatch };
			}
			return { rankedSuitable.front(), SelectionReason::ConfiguredUuidNotFoundFallback };
		}

		return { rankedSuitable.front(), SelectionReason::AutoSelected };
	}

	inline SelectionResult SelectPhysicalDevice(
		const std::vector<DeviceCandidate>& candidates,
		const std::optional<DeviceUuid>& preferredUuid,
		const DeviceUuid& configuredUuid)
	{
		if (preferredUuid.has_value() && HasExplicitDeviceUuid(*preferredUuid))
		{
			const auto preferredRes = SelectPhysicalDevice(candidates, *preferredUuid);
			if (preferredRes.reason == SelectionReason::ExplicitUuidMatch ||
				preferredRes.reason == SelectionReason::NoSuitableDevice)
			{
				return preferredRes;
			}
			return SelectPhysicalDevice(candidates, configuredUuid);
		}
		return SelectPhysicalDevice(candidates, configuredUuid);
	}
}
