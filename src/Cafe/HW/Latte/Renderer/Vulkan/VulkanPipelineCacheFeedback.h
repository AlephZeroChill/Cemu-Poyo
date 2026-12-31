#pragma once

#include <vulkan/vulkan_core.h>

namespace VulkanPipelineCacheFeedback
{
	// Classifies whether a completed vkCreateGraphicsPipelines call satisfied
	// creation from cache without compiling shaders:
	// - When forceCompile is false, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT
	//   was passed and vkCreateGraphicsPipelines returned VK_SUCCESS, meaning the
	//   driver satisfied creation from application or internal disk cache (even when
	//   drivers such as Mesa RADV serve it from internal disk cache with
	//   APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT cleared).
	// - When forceCompile is true, treat it as a cache hit only when pipeline
	//   creation feedback is enabled and reports both VALID_BIT and
	//   APPLICATION_PIPELINE_CACHE_HIT_BIT.
	inline bool ClassifyMonolithicPipelineCacheHit(
		bool forceCompile,
		bool pipelineFeedbackEnabled,
		VkPipelineCreationFeedbackFlagsEXT feedbackFlags) noexcept
	{
		if (!forceCompile)
			return true;
		if (!pipelineFeedbackEnabled)
			return false;
		const bool valid = (feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT) != 0;
		return valid &&
			((feedbackFlags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT) != 0);
	}
} // namespace VulkanPipelineCacheFeedback
