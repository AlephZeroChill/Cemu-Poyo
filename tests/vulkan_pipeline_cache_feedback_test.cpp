// Standalone unit tests for Vulkan monolithic pipeline cache-hit feedback classification.

#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCacheFeedback.h"

#include <cstdio>

namespace
{
int g_failures = 0;

void Check(bool cond, const char* expr, int line)
{
	if (!cond)
	{
		std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
		++g_failures;
	}
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

void TestMonolithicCacheHitClassification()
{
	constexpr VkPipelineCreationFeedbackFlagsEXT kValid =
		VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT;
	constexpr VkPipelineCreationFeedbackFlagsEXT kAppHit =
		VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT |
		VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT;
	constexpr VkPipelineCreationFeedbackFlagsEXT kHitWithoutValid =
		VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT;

	// Async/probe path (!forceCompile) passed FAIL_ON_PIPELINE_COMPILE_REQUIRED and
	// returned VK_SUCCESS: always a cache hit even when drivers such as Mesa RADV
	// satisfy it from their internal disk cache with APPLICATION_PIPELINE_CACHE_HIT_BIT cleared.
	CHECK(VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(false, true, kAppHit));
	CHECK(VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(false, true, kValid));
	CHECK(VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(false, true, 0));
	CHECK(VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(false, false, 0));

	// Forced compilation path (forceCompile == true):
	// Cache hit only when feedback is enabled AND both VALID_BIT and APPLICATION_PIPELINE_CACHE_HIT_BIT are set.
	CHECK(VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, true, kAppHit));
	CHECK(!VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, true, kValid));
	CHECK(!VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, true, 0));
	CHECK(!VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, true, kHitWithoutValid));
	CHECK(!VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, false, kAppHit));
	CHECK(!VulkanPipelineCacheFeedback::ClassifyMonolithicPipelineCacheHit(true, false, 0));
}
} // namespace

int main()
{
	TestMonolithicCacheHitClassification();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanPipelineCacheFeedbackTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanPipelineCacheFeedbackTest: PASS\n");
	return 0;
}
