#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceConfig.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define EXPECT_TRUE(x) Check((x), #x, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __LINE__)
#define EXPECT_EQ(a, b) Check((a) == (b), #a " == " #b, __LINE__)

	bool HasExtension(const std::vector<const char*>& exts, const char* name)
	{
		return std::any_of(exts.begin(), exts.end(), [name](const char* e) {
			return e != nullptr && std::strcmp(e, name) == 0;
		});
	}

	std::vector<VkStructureType> WalkPNextSTypes(const void* head)
	{
		std::vector<VkStructureType> types;
		const auto* cur = static_cast<const VkBaseInStructure*>(head);
		int guard = 0;
		while (cur != nullptr)
		{
			EXPECT_TRUE(++guard < 64);
			types.push_back(cur->sType);
			cur = cur->pNext;
		}
		return types;
	}

	bool HasSType(const std::vector<VkStructureType>& types, VkStructureType sType)
	{
		return std::find(types.begin(), types.end(), sType) != types.end();
	}

	// Verifies VUID invariants between ResolvedDeviceConfig, used_extensions, and pNext chain.
	void VerifyVuidConsistency(
		const VulkanDeviceConfig::ResolvedDeviceConfig& cfg,
		uint32_t instanceApiVersion,
		uint32_t deviceApiVersion)
	{
		const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
		VulkanDeviceConfig::DeviceFeatureChain chain;
		const void* pNext = chain.Build(cfg);
		const auto sTypes = WalkPNextSTypes(pNext);

		// Zero duplicate extension names and zero duplicate pNext sTypes.
		std::set<std::string> uniqueExts;
		for (const char* e : exts)
		{
			EXPECT_TRUE(e != nullptr);
			EXPECT_TRUE(uniqueExts.insert(e).second);
		}
		std::set<VkStructureType> uniqueSTypes;
		for (VkStructureType st : sTypes)
		{
			EXPECT_TRUE(uniqueSTypes.insert(st).second);
		}

		// Required extensions always present.
		EXPECT_TRUE(HasExtension(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME));
		EXPECT_TRUE(HasExtension(exts, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME));

		// Unused / physical-device-only extensions never passed to vkCreateDevice.
		EXPECT_FALSE(HasExtension(exts, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_EXT_TOOLING_INFO_EXTENSION_NAME));

		// Every pNext feature struct has its required extension or core Vulkan version.
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT))
		{
			const bool isCore13 = VulkanDeviceConfig::IsPipelineCreationCacheControlCore(instanceApiVersion, deviceApiVersion);
			EXPECT_TRUE(isCore13 || HasExtension(exts, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME));
			EXPECT_EQ(chain.cacheControlFeature.pipelineCreationCacheControl, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME));
			EXPECT_EQ(chain.customBorderColorFeature.customBorderColors, VK_TRUE);
			EXPECT_EQ(chain.customBorderColorFeature.customBorderColorWithoutFormat, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) ||
			HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR))
		{
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR));
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR));
			EXPECT_TRUE(HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME));
			EXPECT_TRUE(HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME));
			EXPECT_EQ(chain.presentIdFeature.presentId, VK_TRUE);
			EXPECT_EQ(chain.presentWaitFeature.presentWait, VK_TRUE);
		}
		if (HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) ||
			HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME))
		{
			EXPECT_TRUE(cfg.present_wait);
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR));
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME));
			EXPECT_EQ(chain.pipelineRobustnessFeature.pipelineRobustness, VK_TRUE);
		}
		if (HasExtension(exts, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME) ||
			HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT))
		{
			EXPECT_TRUE(HasExtension(exts, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME));
			EXPECT_TRUE(HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT));
			EXPECT_EQ(chain.depthClipEnableFeature.depthClipEnable, VK_TRUE);
		}
		if (HasSType(sTypes, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR))
		{
			EXPECT_TRUE(HasExtension(exts, VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME));
			EXPECT_EQ(chain.vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor, VK_TRUE);
		}
	}

	void TestIntelIrisXePresentWaitFeatureGating()
	{
		// Intel Iris Xe (0x8086:0x9a49) Vulkan 1.4 profile where VK_KHR_present_wait
		// extensions are advertised by the ICD while presentWait feature is VK_FALSE
		// and attachment_feedback_loop is absent.
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.tooling_info = true;
		ext.pipeline_feedback = true;
		ext.pipeline_creation_cache_control = true;
		ext.custom_border_color = true;
		ext.driver_properties = true;
		ext.external_memory_host = true;
		ext.synchronization2 = true;
		ext.shader_float_controls = true;
		ext.present_wait = true; // extension names exposed by ICD
		ext.depth_clip_enable = true;
		ext.pipeline_robustness = true;
		ext.vertex_attribute_divisor = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS; // 5
		q.pipelineCreationCacheControlFeature = true;
		q.customBorderColorsFeature = true;
		q.customBorderColorWithoutFormatFeature = true;
		q.presentIdFeature = true;
		q.presentWaitFeature = false; // unsupported feature!
		q.pipelineRobustnessFeature = true;
		q.depthClipEnableFeature = true;
		q.vertexAttributeInstanceRateDivisorFeature = true;
		q.vertexAttributeSupportsNonZeroFirstInstance = true;
		q.maxVertexAttribDivisor = 0xFFFFFFFFu;
		q.shaderRoundingModeRTEFloat32Prop = true;

		const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		// present_wait MUST be disabled when the queried feature bit is false.
		EXPECT_FALSE(cfg.present_wait);
		// Core 1.3+ pipeline_creation_cache_control enabled without redundant ext string.
		EXPECT_TRUE(cfg.pipeline_creation_cache_control);
		EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
		// Depth clip enable properly enabled with its feature struct.
		EXPECT_TRUE(cfg.depth_clip_enable);
		// Unused synchronization2 disabled.
		EXPECT_FALSE(cfg.synchronization2);

		VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);

		const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
		EXPECT_FALSE(HasExtension(exts, VK_KHR_PRESENT_ID_EXTENSION_NAME));
		EXPECT_FALSE(HasExtension(exts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME));
	}

	void TestPipelineCreationCacheControlVulkan12Vs13()
	{
		// Case A: Vulkan 1.2 without VK_EXT_pipeline_creation_cache_control.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			EXPECT_FALSE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_2, VK_API_VERSION_1_2));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_2;
			q.deviceApiVersion = VK_API_VERSION_1_2;
			q.pipelineCreationCacheControlFeature = true; // even if garbage/stale
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.pipeline_creation_cache_control);
			EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Case B: Vulkan 1.2 WITH VK_EXT_pipeline_creation_cache_control.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			ext.pipeline_creation_cache_control = true;
			EXPECT_TRUE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_2, VK_API_VERSION_1_2));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_2;
			q.deviceApiVersion = VK_API_VERSION_1_2;
			q.pipelineCreationCacheControlFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pipeline_creation_cache_control);
			EXPECT_TRUE(cfg.enable_pipeline_creation_cache_control_ext);
			const auto exts = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);
			EXPECT_TRUE(HasExtension(exts, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME));
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Case C: Vulkan 1.3+ core without extension listed separately.
		{
			VulkanDeviceConfig::ExtensionAvailability ext{};
			EXPECT_TRUE(VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(ext, VK_API_VERSION_1_3, VK_API_VERSION_1_3));
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_3;
			q.deviceApiVersion = VK_API_VERSION_1_3;
			q.pipelineCreationCacheControlFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.pipeline_creation_cache_control);
			EXPECT_FALSE(cfg.enable_pipeline_creation_cache_control_ext);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestCustomBorderColorAndDepthClipFeatureGating()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.custom_border_color = true;
		ext.depth_clip_enable = true;

		// customBorderColors=false must disable custom_border_color completely.
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.customBorderColorsFeature = false;
			q.customBorderColorWithoutFormatFeature = true;
			q.depthClipEnableFeature = false;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_FALSE(cfg.custom_border_color);
			EXPECT_FALSE(cfg.custom_border_color_without_format);
			EXPECT_FALSE(cfg.depth_clip_enable);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
		// Both true enables both cleanly.
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.customBorderColorsFeature = true;
			q.customBorderColorWithoutFormatFeature = true;
			q.depthClipEnableFeature = true;
			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.custom_border_color);
			EXPECT_TRUE(cfg.custom_border_color_without_format);
			EXPECT_TRUE(cfg.depth_clip_enable);
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestNvidiaAndRadvOptionalFeaturesPreserved()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.present_wait = true;
		ext.pipeline_robustness = true;
		ext.attachment_feedback_loop_layout = true;
		ext.attachment_feedback_loop_dynamic_state = true;

		for (VkDriverId driver : { VK_DRIVER_ID_NVIDIA_PROPRIETARY, VK_DRIVER_ID_MESA_RADV })
		{
			VulkanDeviceConfig::QueriedFeatureSupport q{};
			q.instanceApiVersion = VK_API_VERSION_1_4;
			q.deviceApiVersion = VK_API_VERSION_1_4;
			q.driverId = driver;
			q.pipelineCreationCacheControlFeature = true;
			q.presentIdFeature = true;
			q.presentWaitFeature = true;
			q.pipelineRobustnessFeature = true;
			q.attachmentFeedbackLoopLayoutFeature = true;
			q.attachmentFeedbackLoopDynamicStateFeature = true;

			const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
			EXPECT_TRUE(cfg.present_wait);
			EXPECT_TRUE(cfg.pipeline_robustness);
			EXPECT_TRUE(cfg.UseAttachmentFeedbackLoop());
			VerifyVuidConsistency(cfg, q.instanceApiVersion, q.deviceApiVersion);
		}
	}

	void TestSafeFallbackStripAndCoreFeatures()
	{
		VulkanDeviceConfig::ExtensionAvailability ext{};
		ext.depth_range_unrestricted = true;
		ext.pipeline_feedback = true;
		ext.pipeline_creation_cache_control = true;
		ext.custom_border_color = true;
		ext.external_memory_host = true;
		ext.shader_float_controls = true;
		ext.present_wait = true;
		ext.depth_clip_enable = true;
		ext.pipeline_robustness = true;
		ext.vertex_attribute_divisor = true;
		ext.attachment_feedback_loop_layout = true;
		ext.attachment_feedback_loop_dynamic_state = true;

		VulkanDeviceConfig::QueriedFeatureSupport q{};
		q.instanceApiVersion = VK_API_VERSION_1_4;
		q.deviceApiVersion = VK_API_VERSION_1_4;
		q.driverId = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
		q.pipelineCreationCacheControlFeature = true;
		q.customBorderColorsFeature = true;
		q.customBorderColorWithoutFormatFeature = true;
		q.presentIdFeature = true;
		q.presentWaitFeature = true;
		q.pipelineRobustnessFeature = true;
		q.depthClipEnableFeature = true;
		q.vertexAttributeInstanceRateDivisorFeature = true;
		q.vertexAttributeSupportsNonZeroFirstInstance = true;
		q.maxVertexAttribDivisor = 0xFFFFu;
		q.attachmentFeedbackLoopLayoutFeature = true;
		q.attachmentFeedbackLoopDynamicStateFeature = true;
		q.shaderRoundingModeRTEFloat32Prop = true;

		const auto fullCfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
		EXPECT_TRUE(fullCfg.HasAnyOptionalExtensionsOrFeatures());
		const auto safeCfg = VulkanDeviceConfig::StripOptionalFeaturesForSafeFallback(fullCfg);
		EXPECT_FALSE(safeCfg.HasAnyOptionalExtensionsOrFeatures());

		const auto safeExts = VulkanDeviceConfig::BuildDeviceExtensionNames(safeCfg);
		EXPECT_EQ(safeExts.size(), size_t{ 2 });
		EXPECT_TRUE(HasExtension(safeExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME));
		EXPECT_TRUE(HasExtension(safeExts, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME));

		VulkanDeviceConfig::DeviceFeatureChain chain;
		EXPECT_TRUE(chain.Build(safeCfg) == nullptr);
		VerifyVuidConsistency(safeCfg, q.instanceApiVersion, q.deviceApiVersion);

		// Core features strictly gated on physical device support, and robustBufferAccess flips on fallback.
		VkPhysicalDeviceFeatures supported{};
		supported.independentBlend = VK_TRUE;
		supported.samplerAnisotropy = VK_TRUE;
		supported.imageCubeArray = VK_FALSE; // unsupported on hypothetical driver
		supported.logicOp = VK_TRUE;
		supported.geometryShader = VK_TRUE;
		supported.occlusionQueryPrecise = VK_TRUE;
		supported.depthClamp = VK_TRUE;
		supported.depthBiasClamp = VK_TRUE;
		supported.robustBufferAccess = VK_TRUE;
		supported.vertexPipelineStoresAndAtomics = VK_TRUE;

		const auto fullCore = VulkanDeviceConfig::BuildCoreDeviceFeatures(supported, fullCfg.pipeline_robustness);
		EXPECT_EQ(fullCore.imageCubeArray, VK_FALSE);
		EXPECT_EQ(fullCore.robustBufferAccess, VK_FALSE);

		const auto safeCore = VulkanDeviceConfig::BuildCoreDeviceFeatures(supported, safeCfg.pipeline_robustness);
		EXPECT_EQ(safeCore.imageCubeArray, VK_FALSE);
		EXPECT_EQ(safeCore.robustBufferAccess, VK_TRUE);
	}

	void TestStagedRecoveryStateMachineAndLayerDisableEnv()
	{
		using Stage = VulkanDeviceConfig::DeviceCreationStage;

		// Full progression: Stage1 -> Stage2 -> Stage3a -> Stage3b -> Failed.
		Stage s = Stage::Stage1_Full;
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage2_MinimalExtensions);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3a_NoImplicitLayers_Full);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3b_NoImplicitLayers_Minimal);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Failed);

		// When no optional extensions are enabled, skip Stage2 and Stage3b cleanly.
		s = VulkanDeviceConfig::NextCreationStage(Stage::Stage1_Full, /*hasOptional=*/false, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Stage3a_NoImplicitLayers_Full);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/false, /*canIsolate=*/true);
		EXPECT_EQ(s, Stage::Failed);

		// When implicit layer isolation is not possible (already active + api <= 1.3), stop after Stage2.
		s = VulkanDeviceConfig::NextCreationStage(Stage::Stage1_Full, /*hasOptional=*/true, /*canIsolate=*/false);
		EXPECT_EQ(s, Stage::Stage2_MinimalExtensions);
		s = VulkanDeviceConfig::NextCreationStage(s, /*hasOptional=*/true, /*canIsolate=*/false);
		EXPECT_EQ(s, Stage::Failed);

		// BuildImplicitLayerDisableEnvValue cases.
		{
			const auto v1 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue(nullptr);
			EXPECT_TRUE(v1.has_value() && *v1 == "~implicit~");
			const auto v2 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("   ");
			EXPECT_TRUE(v2.has_value() && *v2 == "~implicit~");
			const auto v3 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("VK_LAYER_FOO");
			EXPECT_TRUE(v3.has_value() && *v3 == "VK_LAYER_FOO,~implicit~");
			const auto v4 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("~implicit~");
			EXPECT_FALSE(v4.has_value());
			const auto v5 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("VK_LAYER_FOO, ~implicit~ ,VK_LAYER_BAR");
			EXPECT_FALSE(v5.has_value());
			const auto v6 = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue("~all~");
			EXPECT_FALSE(v6.has_value());
		}

		// ComputeSafeFallbackInstanceApiVersion clamps 1.4 -> 1.3, preserves 1.1..1.3.
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_4), VK_API_VERSION_1_3);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_3), VK_API_VERSION_1_3);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_2), VK_API_VERSION_1_2);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_1), VK_API_VERSION_1_1);
		EXPECT_EQ(VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(VK_API_VERSION_1_0), VK_API_VERSION_1_1);
	}

	void TestExhaustiveFeatureMatrixVuidInvariants()
	{
		// Sweep 2^8 key extension/feature combinations across Vulkan 1.2 and 1.4.
		const uint32_t versions[2] = { VK_API_VERSION_1_2, VK_API_VERSION_1_4 };
		for (uint32_t ver : versions)
		{
			for (uint32_t mask = 0; mask < 256u; ++mask)
			{
				VulkanDeviceConfig::ExtensionAvailability ext{};
				VulkanDeviceConfig::QueriedFeatureSupport q{};
				q.instanceApiVersion = ver;
				q.deviceApiVersion = ver;
				q.driverId = (mask & 1u) ? VK_DRIVER_ID_NVIDIA_PROPRIETARY : VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;

				ext.pipeline_creation_cache_control = (mask & (1u << 1)) != 0;
				q.pipelineCreationCacheControlFeature = (mask & (1u << 2)) != 0;

				ext.custom_border_color = (mask & (1u << 3)) != 0;
				q.customBorderColorsFeature = (mask & (1u << 4)) != 0;
				q.customBorderColorWithoutFormatFeature = (mask & (1u << 5)) != 0;

				ext.present_wait = (mask & (1u << 6)) != 0;
				q.presentIdFeature = (mask & (1u << 7)) != 0;
				q.presentWaitFeature = ((mask & (1u << 6)) != 0) && ((mask & (1u << 1)) != 0);

				ext.depth_clip_enable = (mask & (1u << 2)) != 0;
				q.depthClipEnableFeature = (mask & (1u << 3)) != 0;

				ext.pipeline_robustness = (mask & (1u << 4)) != 0;
				q.pipelineRobustnessFeature = (mask & (1u << 5)) != 0;

				const auto cfg = VulkanDeviceConfig::ResolveDeviceConfig(ext, q);
				VerifyVuidConsistency(cfg, ver, ver);
			}
		}
	}
}

int main()
{
	TestIntelIrisXePresentWaitFeatureGating();
	TestPipelineCreationCacheControlVulkan12Vs13();
	TestCustomBorderColorAndDepthClipFeatureGating();
	TestNvidiaAndRadvOptionalFeaturesPreserved();
	TestSafeFallbackStripAndCoreFeatures();
	TestStagedRecoveryStateMachineAndLayerDisableEnv();
	TestExhaustiveFeatureMatrixVuidInvariants();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuVulkanDeviceConfigTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuVulkanDeviceConfigTest: ALL PASS\n");
	return 0;
}
