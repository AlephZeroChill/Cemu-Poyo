// Unit tests for Vulkan optimal-tiling format feature gating.
// Ensures sampled-only packed formats (such as VK_FORMAT_R4G4B4A4_UNORM_PACK16 on NVIDIA
// GPUs) are rejected when color-attachment and blend features are required, triggering the
// RGBA8 fallback instead of creating invalid color attachments.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanFormatFeatures.h"

#include <array>
#include <cstdint>
#include <cstdio>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] vulkan_format_features_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define VKFMT_CHECK(expr) Check((expr), #expr, __LINE__)

	void TestNvidiaSampledOnlyR4G4B4A4Rejected()
	{
		// Exact optimalTilingFeatures reported by NVIDIA Vulkan drivers for
		// VK_FORMAT_R4G4B4A4_UNORM_PACK16 (no COLOR_ATTACHMENT or COLOR_ATTACHMENT_BLEND).
		constexpr VkFormatFeatureFlags kNvidiaR4G4B4A4Features =
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
			VK_FORMAT_FEATURE_BLIT_SRC_BIT |
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
			VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			kNvidiaR4G4B4A4Features,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures));

		// Adding only COLOR_ATTACHMENT without COLOR_ATTACHMENT_BLEND must still reject.
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			kNvidiaR4G4B4A4Features | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures));

		// Adding both COLOR_ATTACHMENT and COLOR_ATTACHMENT_BLEND must accept.
		VKFMT_CHECK(VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			kNvidiaR4G4B4A4Features |
				VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
				VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures));
	}

	void TestExhaustiveSingleBitOmissionColor()
	{
		constexpr VkFormatFeatureFlags kRequired = VulkanFormatFeatures::kRequiredColorAttachmentFeatures;
		constexpr std::array<VkFormatFeatureFlags, 4> kBits = {
			VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT,
			VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT,
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
		};

		VKFMT_CHECK(VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kRequired, kRequired));

		constexpr VkFormatFeatureFlags kSuperset =
			kRequired |
			VK_FORMAT_FEATURE_BLIT_SRC_BIT |
			VK_FORMAT_FEATURE_BLIT_DST_BIT |
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
			VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
		VKFMT_CHECK(VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kSuperset, kRequired));

		for (VkFormatFeatureFlags bit : kBits)
		{
			VKFMT_CHECK((kRequired & bit) == bit);
			VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kRequired & ~bit, kRequired));
			VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kSuperset & ~bit, kRequired));
		}
	}

	void TestExhaustiveSingleBitOmissionDepthStencil()
	{
		constexpr VkFormatFeatureFlags kRequired = VulkanFormatFeatures::kRequiredDepthStencilAttachmentFeatures;
		constexpr std::array<VkFormatFeatureFlags, 3> kBits = {
			VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT,
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
		};

		VKFMT_CHECK(VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kRequired, kRequired));

		// Sampled-only depth format without DEPTH_STENCIL_ATTACHMENT_BIT must reject.
		constexpr VkFormatFeatureFlags kSampledOnlyDepth =
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
			VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kSampledOnlyDepth, kRequired));

		for (VkFormatFeatureFlags bit : kBits)
		{
			VKFMT_CHECK((kRequired & bit) == bit);
			VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kRequired & ~bit, kRequired));
		}
	}

	void TestSampledOnlyR4G4Preserved()
	{
		constexpr VkFormatFeatureFlags kRequired = VulkanFormatFeatures::kRequiredSampledOnlyFeatures;

		// Native R4G4_UNORM_PACK8 without color attachment must still be accepted for sampled use.
		constexpr VkFormatFeatureFlags kNativeR4G4Features =
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
			VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		VKFMT_CHECK(VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(kNativeR4G4Features, kRequired));

		// Missing either SAMPLED_IMAGE or TRANSFER_DST must reject.
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			kNativeR4G4Features & ~VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, kRequired));
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			kNativeR4G4Features & ~VK_FORMAT_FEATURE_TRANSFER_DST_BIT, kRequired));
	}

	void TestZeroAndEdgeMasks()
	{
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			0, VulkanFormatFeatures::kRequiredColorAttachmentFeatures));
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			0, VulkanFormatFeatures::kRequiredDepthStencilAttachmentFeatures));
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			0, VulkanFormatFeatures::kRequiredSampledOnlyFeatures));

		// Fail-closed if a caller passes an empty required mask.
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(0, 0));
		VKFMT_CHECK(!VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures, 0));
	}
}

int main()
{
	TestNvidiaSampledOnlyR4G4B4A4Rejected();
	TestExhaustiveSingleBitOmissionColor();
	TestExhaustiveSingleBitOmissionDepthStencil();
	TestSampledOnlyR4G4Preserved();
	TestZeroAndEdgeMasks();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanFormatFeaturesTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanFormatFeaturesTest PASSED\n");
	return 0;
}
