#pragma once

// Pure C++20 Vulkan logical device feature/extension policy, pNext chain
// builder, core-feature sanitizer, and staged vkCreateDevice recovery state
// machine.
//
// Intentionally free of Cemu runtime dependencies so standalone unit tests
// can exhaustively verify Vulkan specification compliance (VUID parity) and
// every device-creation fallback transition directly.

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace VulkanDeviceConfig
{
	inline std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept
	{
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
			sv.remove_prefix(1);
		while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
			sv.remove_suffix(1);
		return sv;
	}

	struct ExtensionAvailability
	{
		bool tooling_info = false;
		bool depth_range_unrestricted = false;
		bool nv_fill_rectangle = false;
		bool pipeline_feedback = false;
		bool pipeline_creation_cache_control = false;
		bool custom_border_color = false;
		bool cubic_filter = false;
		bool driver_properties = false;
		bool external_memory_host = false;
		bool synchronization2 = false;
		bool shader_float_controls = false;
		bool present_wait = false; // requires both VK_KHR_present_wait and VK_KHR_present_id
		bool depth_clip_enable = false;
		bool pipeline_robustness = false;
		bool vertex_attribute_divisor = false;
		bool attachment_feedback_loop_layout = false;
		bool attachment_feedback_loop_dynamic_state = false;
	};

	struct QueriedFeatureSupport
	{
		uint32_t instanceApiVersion = VK_API_VERSION_1_1;
		uint32_t deviceApiVersion = VK_API_VERSION_1_1;
		VkDriverId driverId = static_cast<VkDriverId>(0);

		bool pipelineCreationCacheControlFeature = false;
		bool customBorderColorsFeature = false;
		bool customBorderColorWithoutFormatFeature = false;
		bool presentIdFeature = false;
		bool presentWaitFeature = false;
		bool pipelineRobustnessFeature = false;
		bool depthClipEnableFeature = false;
		bool vertexAttributeInstanceRateDivisorFeature = false;
		bool vertexAttributeSupportsNonZeroFirstInstance = false;
		uint32_t maxVertexAttribDivisor = 0;
		bool attachmentFeedbackLoopLayoutFeature = false;
		bool attachmentFeedbackLoopDynamicStateFeature = false;
		bool shaderRoundingModeRTEFloat32Prop = false;
	};

	struct ResolvedDeviceConfig
	{
		bool depth_range_unrestricted = false;
		bool nv_fill_rectangle = false;
		bool pipeline_feedback = false;
		bool pipeline_creation_cache_control = false;
		bool enable_pipeline_creation_cache_control_ext = false;
		bool custom_border_color = false;
		bool custom_border_color_without_format = false;
		bool cubic_filter = false;
		bool external_memory_host = false;
		bool synchronization2 = false;
		bool dynamic_rendering = false;
		bool shader_float_controls = false;
		bool shader_rounding_mode_rte_float32 = false;
		bool present_wait = false;
		bool depth_clip_enable = false;
		bool pipeline_robustness = false;
		bool vertex_attribute_divisor = false;
		bool attachment_feedback_loop_layout = false;
		bool attachment_feedback_loop_dynamic_state = false;

		bool UseAttachmentFeedbackLoop() const noexcept
		{
			return attachment_feedback_loop_layout && attachment_feedback_loop_dynamic_state;
		}

		bool HasAnyOptionalExtensionsOrFeatures() const noexcept
		{
			return depth_range_unrestricted ||
				nv_fill_rectangle ||
				pipeline_feedback ||
				pipeline_creation_cache_control ||
				enable_pipeline_creation_cache_control_ext ||
				custom_border_color ||
				custom_border_color_without_format ||
				cubic_filter ||
				external_memory_host ||
				synchronization2 ||
				dynamic_rendering ||
				shader_float_controls ||
				present_wait ||
				depth_clip_enable ||
				pipeline_robustness ||
				vertex_attribute_divisor ||
				UseAttachmentFeedbackLoop();
		}
	};

	inline bool IsPipelineCreationCacheControlCore(uint32_t instanceApiVersion, uint32_t deviceApiVersion) noexcept
	{
		return (instanceApiVersion >= VK_API_VERSION_1_3) && (deviceApiVersion >= VK_API_VERSION_1_3);
	}

	inline bool CanQueryPipelineCreationCacheControl(
		const ExtensionAvailability& ext,
		uint32_t instanceApiVersion,
		uint32_t deviceApiVersion) noexcept
	{
		return IsPipelineCreationCacheControlCore(instanceApiVersion, deviceApiVersion) ||
			ext.pipeline_creation_cache_control;
	}

	// Resolves final logical-device extension and feature enables with strict
	// Vulkan spec consistency:
	// - No pNext feature struct is enabled unless both the extension (or core
	//   Vulkan version) and the queried VkBool32 feature bit are supported.
	// - VK_KHR_present_wait / VK_KHR_present_id are gated on both extension
	//   presence and presentId && presentWait feature bits.
	// - VK_EXT_pipeline_creation_cache_control enables the extension name on
	//   Vulkan 1.1/1.2 devices and uses core 1.3 on Vulkan 1.3+ devices.
	// - VK_EXT_custom_border_color requires both customBorderColors and
	//   customBorderColorWithoutFormat.
	// - VK_EXT_depth_clip_enable requires depthClipEnable feature support.
	// - Unused extensions (synchronization2, dynamic_rendering) and
	//   physical-device-only query extensions (driver_properties, tooling_info)
	//   are omitted from logical device creation.
	inline ResolvedDeviceConfig ResolveDeviceConfig(
		const ExtensionAvailability& ext,
		const QueriedFeatureSupport& q) noexcept
	{
		ResolvedDeviceConfig out{};

		out.depth_range_unrestricted = ext.depth_range_unrestricted;
		out.nv_fill_rectangle = ext.nv_fill_rectangle;
		out.pipeline_feedback = ext.pipeline_feedback;
		out.cubic_filter = ext.cubic_filter;
		out.external_memory_host = ext.external_memory_host;
		out.synchronization2 = false;
		out.dynamic_rendering = false;

		const bool pccCore = IsPipelineCreationCacheControlCore(q.instanceApiVersion, q.deviceApiVersion);
		const bool pccQueryable = CanQueryPipelineCreationCacheControl(ext, q.instanceApiVersion, q.deviceApiVersion);
		out.pipeline_creation_cache_control = pccQueryable && q.pipelineCreationCacheControlFeature;
		out.enable_pipeline_creation_cache_control_ext =
			out.pipeline_creation_cache_control && ext.pipeline_creation_cache_control && !pccCore;

		out.custom_border_color_without_format =
			ext.custom_border_color &&
			q.customBorderColorsFeature &&
			q.customBorderColorWithoutFormatFeature;
		out.custom_border_color = out.custom_border_color_without_format;

		out.shader_rounding_mode_rte_float32 =
			ext.shader_float_controls && q.shaderRoundingModeRTEFloat32Prop;
		out.shader_float_controls = out.shader_rounding_mode_rte_float32;

		out.present_wait = ext.present_wait && q.presentIdFeature && q.presentWaitFeature;

		out.depth_clip_enable = ext.depth_clip_enable && q.depthClipEnableFeature;

		out.pipeline_robustness = ext.pipeline_robustness && q.pipelineRobustnessFeature;

		out.vertex_attribute_divisor =
			ext.vertex_attribute_divisor &&
			q.vertexAttributeInstanceRateDivisorFeature &&
			q.vertexAttributeSupportsNonZeroFirstInstance &&
			(q.maxVertexAttribDivisor >= 0xFFFFu);

		out.attachment_feedback_loop_layout =
			ext.attachment_feedback_loop_layout && q.attachmentFeedbackLoopLayoutFeature;
		out.attachment_feedback_loop_dynamic_state =
			out.attachment_feedback_loop_layout &&
			ext.attachment_feedback_loop_dynamic_state &&
			q.attachmentFeedbackLoopDynamicStateFeature;
		if (!out.attachment_feedback_loop_dynamic_state)
			out.attachment_feedback_loop_layout = false;

		return out;
	}

	// Returns a minimal safe fallback config with all optional extensions and
	// optional pNext feature structs disabled. Only required swapchain /
	// sampler_mirror_clamp_to_edge extensions remain enabled.
	inline ResolvedDeviceConfig StripOptionalFeaturesForSafeFallback(const ResolvedDeviceConfig&) noexcept
	{
		return ResolvedDeviceConfig{};
	}

	// Builds core Vulkan 1.0 VkPhysicalDeviceFeatures strictly gated by what
	// the physical device actually reports as supported.
	inline VkPhysicalDeviceFeatures BuildCoreDeviceFeatures(
		const VkPhysicalDeviceFeatures& supported,
		bool usePipelineRobustness) noexcept
	{
		VkPhysicalDeviceFeatures enabled{};
		enabled.independentBlend = supported.independentBlend;
		enabled.samplerAnisotropy = supported.samplerAnisotropy;
		enabled.imageCubeArray = supported.imageCubeArray;
		enabled.logicOp = supported.logicOp;
		enabled.geometryShader = supported.geometryShader;
		enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
		enabled.depthClamp = supported.depthClamp;
		enabled.depthBiasClamp = supported.depthBiasClamp;
		enabled.robustBufferAccess = usePipelineRobustness ? VK_FALSE : supported.robustBufferAccess;
		enabled.vertexPipelineStoresAndAtomics = supported.vertexPipelineStoresAndAtomics;
		return enabled;
	}

	inline std::vector<const char*> BuildDeviceExtensionNames(const ResolvedDeviceConfig& cfg)
	{
		std::vector<const char*> extensions;
		extensions.reserve(18);
		extensions.emplace_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
		extensions.emplace_back(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);

		if (cfg.depth_range_unrestricted)
			extensions.emplace_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
		if (cfg.nv_fill_rectangle)
			extensions.emplace_back(VK_NV_FILL_RECTANGLE_EXTENSION_NAME);
		if (cfg.pipeline_feedback)
			extensions.emplace_back(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
		if (cfg.enable_pipeline_creation_cache_control_ext)
			extensions.emplace_back(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
		if (cfg.cubic_filter)
			extensions.emplace_back(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
		if (cfg.custom_border_color)
			extensions.emplace_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
		if (cfg.external_memory_host)
			extensions.emplace_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
		if (cfg.shader_float_controls)
			extensions.emplace_back(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
		if (cfg.depth_clip_enable)
			extensions.emplace_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
		if (cfg.present_wait)
		{
			extensions.emplace_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
			extensions.emplace_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
		}
		if (cfg.pipeline_robustness)
			extensions.emplace_back(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
		if (cfg.vertex_attribute_divisor)
			extensions.emplace_back(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
		if (cfg.UseAttachmentFeedbackLoop())
		{
			extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
			extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
		}
		return extensions;
	}

	inline std::vector<const char*> DescribeEnabledFeatureChain(const ResolvedDeviceConfig& cfg)
	{
		std::vector<const char*> names;
		if (cfg.pipeline_creation_cache_control)
			names.emplace_back("pipelineCreationCacheControl");
		if (cfg.custom_border_color_without_format)
			names.emplace_back("customBorderColorWithoutFormat");
		if (cfg.present_wait)
		{
			names.emplace_back("presentId");
			names.emplace_back("presentWait");
		}
		if (cfg.pipeline_robustness)
			names.emplace_back("pipelineRobustness");
		if (cfg.depth_clip_enable)
			names.emplace_back("depthClipEnable");
		if (cfg.UseAttachmentFeedbackLoop())
		{
			names.emplace_back("attachmentFeedbackLoopLayout");
			names.emplace_back("attachmentFeedbackLoopDynamicState");
		}
		if (cfg.vertex_attribute_divisor)
			names.emplace_back("vertexAttributeInstanceRateDivisor");
		return names;
	}

	// Non-movable owner for stack-allocated VkDeviceCreateInfo::pNext feature
	// structs so every creation stage uses identical, leak-free pNext wiring.
	struct DeviceFeatureChain
	{
		VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cacheControlFeature{};
		VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderColorFeature{};
		VkPhysicalDevicePresentIdFeaturesKHR presentIdFeature{};
		VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeature{};
		VkPhysicalDevicePipelineRobustnessFeaturesEXT pipelineRobustnessFeature{};
		VkPhysicalDeviceDepthClipEnableFeaturesEXT depthClipEnableFeature{};
		VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT attachmentFeedbackLoopLayoutFeature{};
		VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT attachmentFeedbackLoopDynamicStateFeature{};
		VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vertexAttributeDivisorFeature{};

		DeviceFeatureChain() = default;
		DeviceFeatureChain(const DeviceFeatureChain&) = delete;
		DeviceFeatureChain& operator=(const DeviceFeatureChain&) = delete;
		DeviceFeatureChain(DeviceFeatureChain&&) = delete;
		DeviceFeatureChain& operator=(DeviceFeatureChain&&) = delete;

		const void* Build(const ResolvedDeviceConfig& cfg) noexcept
		{
			cacheControlFeature = {};
			customBorderColorFeature = {};
			presentIdFeature = {};
			presentWaitFeature = {};
			pipelineRobustnessFeature = {};
			depthClipEnableFeature = {};
			attachmentFeedbackLoopLayoutFeature = {};
			attachmentFeedbackLoopDynamicStateFeature = {};
			vertexAttributeDivisorFeature = {};

			void* head = nullptr;

			if (cfg.pipeline_creation_cache_control)
			{
				cacheControlFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
				cacheControlFeature.pNext = head;
				cacheControlFeature.pipelineCreationCacheControl = VK_TRUE;
				head = &cacheControlFeature;
			}
			if (cfg.custom_border_color_without_format)
			{
				customBorderColorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
				customBorderColorFeature.pNext = head;
				customBorderColorFeature.customBorderColors = VK_TRUE;
				customBorderColorFeature.customBorderColorWithoutFormat = VK_TRUE;
				head = &customBorderColorFeature;
			}
			if (cfg.present_wait)
			{
				presentIdFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
				presentIdFeature.pNext = head;
				presentIdFeature.presentId = VK_TRUE;
				head = &presentIdFeature;

				presentWaitFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
				presentWaitFeature.pNext = head;
				presentWaitFeature.presentWait = VK_TRUE;
				head = &presentWaitFeature;
			}
			if (cfg.pipeline_robustness)
			{
				pipelineRobustnessFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT;
				pipelineRobustnessFeature.pNext = head;
				pipelineRobustnessFeature.pipelineRobustness = VK_TRUE;
				head = &pipelineRobustnessFeature;
			}
			if (cfg.depth_clip_enable)
			{
				depthClipEnableFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT;
				depthClipEnableFeature.pNext = head;
				depthClipEnableFeature.depthClipEnable = VK_TRUE;
				head = &depthClipEnableFeature;
			}
			if (cfg.UseAttachmentFeedbackLoop())
			{
				attachmentFeedbackLoopLayoutFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT;
				attachmentFeedbackLoopLayoutFeature.pNext = head;
				attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout = VK_TRUE;
				head = &attachmentFeedbackLoopLayoutFeature;

				attachmentFeedbackLoopDynamicStateFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT;
				attachmentFeedbackLoopDynamicStateFeature.pNext = head;
				attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState = VK_TRUE;
				head = &attachmentFeedbackLoopDynamicStateFeature;
			}
			if (cfg.vertex_attribute_divisor)
			{
				vertexAttributeDivisorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;
				vertexAttributeDivisorFeature.pNext = head;
				vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor = VK_TRUE;
				head = &vertexAttributeDivisorFeature;
			}

			return head;
		}
	};

	enum class DeviceCreationStage : uint8_t
	{
		Stage1_Full = 0,
		Stage2_MinimalExtensions = 1,
		Stage3a_NoImplicitLayers_Full = 2,
		Stage3b_NoImplicitLayers_Minimal = 3,
		Failed = 4,
	};

	inline const char* StageName(DeviceCreationStage stage) noexcept
	{
		switch (stage)
		{
		case DeviceCreationStage::Stage1_Full:
			return "Stage1_Full";
		case DeviceCreationStage::Stage2_MinimalExtensions:
			return "Stage2_MinimalExtensions";
		case DeviceCreationStage::Stage3a_NoImplicitLayers_Full:
			return "Stage3a_NoImplicitLayers_Full";
		case DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal:
			return "Stage3b_NoImplicitLayers_Minimal";
		case DeviceCreationStage::Failed:
			return "Failed";
		default:
			return "Unknown";
		}
	}

	inline bool IsMinimalStage(DeviceCreationStage stage) noexcept
	{
		return stage == DeviceCreationStage::Stage2_MinimalExtensions ||
			stage == DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal;
	}

	inline bool RequiresInstanceRebuild(DeviceCreationStage stage) noexcept
	{
		return stage == DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
	}

	// Returns updated VK_LOADER_LAYERS_DISABLE value that appends "~implicit~",
	// or std::nullopt if implicit layers are already disabled by "~implicit~"
	// or "~all~".
	inline std::optional<std::string> BuildImplicitLayerDisableEnvValue(const char* existingValue)
	{
		if (existingValue == nullptr)
			return std::string("~implicit~");

		const std::string_view raw = TrimAsciiWhitespace(std::string_view(existingValue));
		if (raw.empty())
			return std::string("~implicit~");

		size_t pos = 0;
		while (pos <= raw.size())
		{
			const size_t comma = raw.find(',', pos);
			const std::string_view token = TrimAsciiWhitespace(
				comma == std::string_view::npos ? raw.substr(pos) : raw.substr(pos, comma - pos));
			if (token == "~implicit~" || token == "~all~")
				return std::nullopt;
			if (comma == std::string_view::npos)
				break;
			pos = comma + 1;
		}

		std::string combined(raw);
		if (!combined.empty() && combined.back() != ',')
			combined.push_back(',');
		combined.append("~implicit~");
		return combined;
	}

	// Clamps fallback VkInstance apiVersion to Vulkan 1.3 (minimum 1.1),
	// avoiding Vulkan 1.4 loader/layer mismatches while preserving Vulkan 1.3
	// core support (including pipelineCreationCacheControl).
	inline uint32_t ComputeSafeFallbackInstanceApiVersion(uint32_t originalApiVersion) noexcept
	{
		if (originalApiVersion < VK_API_VERSION_1_1)
			return VK_API_VERSION_1_1;
		return std::min(originalApiVersion, static_cast<uint32_t>(VK_API_VERSION_1_3));
	}

	// Strictly monotonic staged recovery transitions for vkCreateDevice failure.
	inline DeviceCreationStage NextCreationStage(
		DeviceCreationStage current,
		bool hasOptionalExtensionsEnabled,
		bool canRetryWithLayerIsolation) noexcept
	{
		switch (current)
		{
		case DeviceCreationStage::Stage1_Full:
			if (hasOptionalExtensionsEnabled)
				return DeviceCreationStage::Stage2_MinimalExtensions;
			if (canRetryWithLayerIsolation)
				return DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage2_MinimalExtensions:
			if (canRetryWithLayerIsolation)
				return DeviceCreationStage::Stage3a_NoImplicitLayers_Full;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage3a_NoImplicitLayers_Full:
			if (hasOptionalExtensionsEnabled)
				return DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal;
			return DeviceCreationStage::Failed;
		case DeviceCreationStage::Stage3b_NoImplicitLayers_Minimal:
		case DeviceCreationStage::Failed:
		default:
			return DeviceCreationStage::Failed;
		}
	}
}
