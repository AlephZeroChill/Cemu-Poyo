#pragma once

#include <vulkan/vulkan_core.h>

namespace VulkanFormatFeatures
{
	// Color-renderable packed formats (R4G4B4A4, R5G6B5, A1R5G5B5) are unconditionally
	// created with VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT in LatteTextureVk and may be
	// rendered to with blending enabled, sampled, and uploaded via transfer dst.
	inline constexpr VkFormatFeatureFlags kRequiredColorAttachmentFeatures =
		VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
		VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

	// Depth-stencil formats (D24_UNORM_S8_UINT) are created with
	// VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, sampled, and uploaded via transfer dst.
	inline constexpr VkFormatFeatureFlags kRequiredDepthStencilAttachmentFeatures =
		VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
		VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

	// R4G4_UNORM_PACK8 is excluded from VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT in
	// LatteTextureVk; it only requires sampled image and transfer destination support.
	inline constexpr VkFormatFeatureFlags kRequiredSampledOnlyFeatures =
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
		VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

	constexpr bool HasRequiredOptimalTilingFeatures(
		VkFormatFeatureFlags actual,
		VkFormatFeatureFlags required) noexcept
	{
		return required != 0 && (actual & required) == required;
	}
}
