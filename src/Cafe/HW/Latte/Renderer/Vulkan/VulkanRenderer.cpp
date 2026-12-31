#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanTextureReadback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/CocoaSurface.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanDeviceConfig.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanFormatFeatures.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGpuSelectionPolicy.h"

#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"
#if BOOST_OS_WINDOWS
#include "util/DXGIWrapper/DXGIWrapper.h"
#endif

#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"

#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"

#include "Cafe/CafeSystem.h"

#include "util/helpers/helpers.h"
#include "util/helpers/StringHelpers.h"

#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "WindowSystem.h"

#include "imgui/imgui_extension.h"
#include "imgui/imgui_impl_vulkan.h"

#include "Cafe/TitleList/GameInfo.h"

#include "Cafe/HW/Latte/Core/LatteTiming.h" // vsync control
#include "Cafe/Rollback/Rollback.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <cmath>
#include <optional>
#include <thread>
#include <glslang/Public/ShaderLang.h>

namespace
{
	std::optional<std::string> ReadProcessEnvVar(const char* name)
	{
		if (name == nullptr)
			return std::nullopt;
#ifdef _WIN32
		char* rawEnv = nullptr;
		size_t rawLen = 0;
		if (_dupenv_s(&rawEnv, &rawLen, name) == 0 && rawEnv != nullptr)
		{
			std::string val(rawEnv);
			std::free(rawEnv);
			return val;
		}
		return std::nullopt;
#else
		const char* rawEnv = std::getenv(name);
		if (rawEnv == nullptr)
			return std::nullopt;
		return std::string(rawEnv);
#endif
	}

	void SetProcessEnvVar(const char* name, const char* value)
	{
		if (name == nullptr || value == nullptr)
			return;
#ifdef _WIN32
		SetEnvironmentVariableA(name, value);
		_putenv_s(name, value);
#else
		setenv(name, value, 1);
#endif
	}

	std::string JoinCStringList(const std::vector<const char*>& items)
	{
		if (items.empty())
			return "(none)";
		std::string out;
		for (size_t i = 0; i < items.size(); ++i)
		{
			if (i > 0)
				out.append(", ");
			out.append(items[i] ? items[i] : "(null)");
		}
		return out;
	}

	std::string JoinStringList(const std::vector<std::string>& items)
	{
		if (items.empty())
			return "(none)";
		std::string out;
		for (size_t i = 0; i < items.size(); ++i)
		{
			if (i > 0)
				out.append(", ");
			out.append(items[i]);
		}
		return out;
	}

	std::vector<std::string> QueryVisibleVulkanInstanceLayers()
	{
		std::vector<std::string> names;
		if (!vkGetInstanceProcAddr)
			return names;
		auto pEnumLayers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
			vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceLayerProperties"));
		if (!pEnumLayers)
			return names;
		uint32_t layerCount = 0;
		if (pEnumLayers(&layerCount, nullptr) != VK_SUCCESS || layerCount == 0)
			return names;
		std::vector<VkLayerProperties> props(layerCount);
		if (pEnumLayers(&layerCount, props.data()) != VK_SUCCESS)
			return names;
		names.reserve(layerCount);
		for (uint32_t i = 0; i < layerCount; ++i)
			names.emplace_back(props[i].layerName);
		return names;
	}

#if BOOST_OS_WINDOWS
	// Logs only manifest file basenames (never directory paths) for enabled
	// Windows Vulkan implicit layers so diagnostics contain zero user paths.
	std::vector<std::string> QueryWindowsEnabledImplicitLayerManifestBasenames()
	{
		std::vector<std::string> basenames;
		auto scanHive = [&basenames](HKEY hive, const char* hiveTag) {
			HKEY key = nullptr;
			if (RegOpenKeyExA(hive, "SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers", 0, KEY_READ, &key) != ERROR_SUCCESS)
				return;
			for (DWORD idx = 0;; ++idx)
			{
				char valueName[512]{};
				DWORD valueNameLen = static_cast<DWORD>(sizeof(valueName));
				DWORD type = 0;
				DWORD data = 0;
				DWORD dataLen = sizeof(data);
				const LONG rc = RegEnumValueA(
					key, idx, valueName, &valueNameLen, nullptr, &type,
					reinterpret_cast<LPBYTE>(&data), &dataLen);
				if (rc == ERROR_NO_MORE_ITEMS)
					break;
				if (rc != ERROR_SUCCESS || type != REG_DWORD || data != 0)
					continue;
				std::string_view full(valueName, valueNameLen);
				const size_t slash = full.find_last_of("\\/");
				std::string_view base = (slash == std::string_view::npos) ? full : full.substr(slash + 1);
				if (!base.empty())
					basenames.emplace_back(fmt::format("{}:{}", hiveTag, base));
			}
			RegCloseKey(key);
		};
		scanHive(HKEY_LOCAL_MACHINE, "HKLM");
		scanHive(HKEY_CURRENT_USER, "HKCU");
		return basenames;
	}
#endif
}

#ifndef VK_API_VERSION_MAJOR
#define VK_API_VERSION_MAJOR(version) (((uint32_t)(version) >> 22) & 0x7FU)
#define VK_API_VERSION_MINOR(version) (((uint32_t)(version) >> 12) & 0x3FFU)
#endif

extern std::atomic_int g_compiling_pipelines;

const  std::vector<const char*> kOptionalDeviceExtensions =
{
	VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME,
	VK_NV_FILL_RECTANGLE_EXTENSION_NAME,
	VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME,
	VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME,
	VK_EXT_FILTER_CUBIC_EXTENSION_NAME, // not supported by any device yet
	VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
	VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
	VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME,
	VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
	VK_KHR_PRESENT_ID_EXTENSION_NAME,
	VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
	VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME,
	VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
	VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
	VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME
};

const std::vector<const char*> kRequiredDeviceExtensions =
{
	VK_KHR_SWAPCHAIN_EXTENSION_NAME,
	VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME
}; // Intel doesnt support VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME

VKAPI_ATTR VkBool32 VKAPI_CALL DebugUtilsCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity, VkDebugUtilsMessageTypeFlagsEXT messageTypes, const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData, void* pUserData)
{
#ifdef CEMU_DEBUG_ASSERT

	if (strstr(pCallbackData->pMessage, "consumes input location"))
		return VK_FALSE; // false means we dont care
	if (strstr(pCallbackData->pMessage, "blend"))
		return VK_FALSE; //

	// note: Check if previously used location in VK_EXT_debug_report callback is the same as messageIdNumber under the new extension
	// validation errors which are difficult to fix
	if (pCallbackData->messageIdNumber == 0x6c3b517c || pCallbackData->messageIdNumber == 0xffffffffa6b17cdf || pCallbackData->messageIdNumber == 0xffffffffc406fcb7)
		return VK_FALSE; // its illegal to render to and sample from same texture
	if (pCallbackData->messageIdNumber == 0xffffffffb408bc0b)
		return VK_FALSE; // too many samplers

	if (pCallbackData->messageIdNumber == 0x6bbb14)
		return VK_FALSE; // SPIR-V inconsistency

	if (strstr(pCallbackData->pMessage, "Number of currently valid sampler objects is not less than the maximum allowed"))
		return VK_FALSE;

#endif

	cemuLog_log(LogType::Force, (char*)pCallbackData->pMessage);

	return VK_FALSE;
}

template <typename IsSuitableFn>
static std::vector<VulkanGpuSelectionPolicy::DeviceCandidate> CollectVulkanDeviceCandidates(
	VkSurfaceKHR surface,
	const std::vector<VkPhysicalDevice>& devices,
	bool queryUnsuitableMetadata,
	IsSuitableFn&& isSuitable)
{
	std::vector<VulkanGpuSelectionPolicy::DeviceCandidate> candidates;
	candidates.reserve(devices.size());
	for (const auto& device : devices)
	{
		VulkanGpuSelectionPolicy::DeviceCandidate candidate{};
		candidate.suitable = isSuitable(surface, device);
		if (candidate.suitable)
		{
			VkPhysicalDeviceIDProperties physDeviceIDProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
			VkPhysicalDeviceProperties2 physDeviceProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
			physDeviceProps.pNext = &physDeviceIDProps;
			vkGetPhysicalDeviceProperties2(device, &physDeviceProps);
			candidate.name = physDeviceProps.properties.deviceName;
			candidate.deviceType = physDeviceProps.properties.deviceType;
			candidate.vendorId = physDeviceProps.properties.vendorID;
			candidate.deviceId = physDeviceProps.properties.deviceID;
			std::memcpy(candidate.uuid.data(), physDeviceIDProps.deviceUUID, VK_UUID_SIZE);
		}
		else if (queryUnsuitableMetadata)
		{
			VkPhysicalDeviceProperties physDeviceProps{};
			vkGetPhysicalDeviceProperties(device, &physDeviceProps);
			candidate.name = physDeviceProps.deviceName;
			candidate.deviceType = physDeviceProps.deviceType;
			candidate.vendorId = physDeviceProps.vendorID;
			candidate.deviceId = physDeviceProps.deviceID;
		}
		candidates.emplace_back(std::move(candidate));
	}
	return candidates;
}

std::vector<VulkanRenderer::DeviceInfo> VulkanRenderer::GetDevices()
{
    if(!vkEnumerateInstanceVersion)
    {
        cemuLog_log(LogType::Force, "Vulkan cant list devices because Vulkan loader failed");
        return {};
    }
	uint32 apiVersion = VK_API_VERSION_1_1;
	if (vkEnumerateInstanceVersion(&apiVersion) != VK_SUCCESS)
	{
		if (VK_API_VERSION_MAJOR(apiVersion) < 1 || VK_API_VERSION_MINOR(apiVersion) < 2)
			apiVersion = VK_API_VERSION_1_1;
	}

	std::vector<DeviceInfo> result;

	std::vector<const char*> requiredExtensions;
	requiredExtensions.clear();
	requiredExtensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
	#if BOOST_OS_WINDOWS
	requiredExtensions.emplace_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
	#elif BOOST_OS_LINUX || BOOST_OS_BSD
	auto backend = WindowSystem::GetWindowInfo().window_main.backend;
	if(backend == WindowSystem::WindowHandleInfo::Backend::X11)
		requiredExtensions.emplace_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
	#ifdef HAS_WAYLAND
	else if (backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		requiredExtensions.emplace_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
	#endif
	#elif BOOST_OS_MACOS
	requiredExtensions.emplace_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
	#endif

	VkApplicationInfo app_info{};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = EMULATOR_NAME;
	app_info.applicationVersion = VK_MAKE_VERSION(EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH);
	app_info.pEngineName = EMULATOR_NAME;
	app_info.engineVersion = app_info.applicationVersion;
	app_info.apiVersion = apiVersion;

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	create_info.pApplicationInfo = &app_info;
	create_info.ppEnabledExtensionNames = requiredExtensions.data();
	create_info.enabledExtensionCount = requiredExtensions.size();
	create_info.ppEnabledLayerNames = nullptr;
	create_info.enabledLayerCount = 0;

	VkInstance instance = nullptr;
	try
	{
		VkResult err;
		if ((err = vkCreateInstance(&create_info, nullptr, &instance)) != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Unable to create a Vulkan instance: {}", err));

		if (!InitializeInstanceVulkan(instance))
			throw std::runtime_error("can't initialize instanced vulkan functions");

		uint32_t device_count = 0;
		vkEnumeratePhysicalDevices(instance, &device_count, nullptr);
		if (device_count == 0)
			throw std::runtime_error("Failed to find a GPU with Vulkan support.");

		// create tmp surface to create a logical device
		auto surface = CreateFramebufferSurface(instance, WindowSystem::GetWindowInfo().window_main);
		std::vector<VkPhysicalDevice> devices(device_count);
		vkEnumeratePhysicalDevices(instance, &device_count, devices.data());
		auto candidates = CollectVulkanDeviceCandidates(surface, devices, false, IsDeviceSuitable);
		const auto ranked = VulkanGpuSelectionPolicy::RankSuitableCandidateIndices(candidates);
		result.reserve(ranked.size());
		for (size_t idx : ranked)
		{
			result.emplace_back(candidates[idx].name, candidates[idx].uuid);
		}
		vkDestroySurfaceKHR(instance, surface, nullptr);
	}
	catch (...)
	{
	}

	if (instance)
		vkDestroyInstance(instance, nullptr);

	return result;

}

void VulkanRenderer::DetermineVendor()
{
	VkPhysicalDeviceProperties2 properties{};
	VkPhysicalDeviceDriverProperties driverProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	if (m_featureControl.deviceExtensions.driver_properties)
		properties.pNext = &driverProperties;

	vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
	m_featureControl.deviceApiVersion = properties.properties.apiVersion;
	m_featureControl.vendorId = properties.properties.vendorID;
	m_featureControl.deviceId = properties.properties.deviceID;
	switch (properties.properties.vendorID)
	{
	case 0x10DE:
		m_vendor = GfxVendor::Nvidia;
		break;
	case 0x8086: // iGPU
		m_vendor = GfxVendor::Intel;
		break;
	case 0x1002:
		m_vendor = GfxVendor::AMD;
		break;
	case 0x106B:
		m_vendor = GfxVendor::Apple;
		break;
	}

	const VkDriverId driverId = m_featureControl.deviceExtensions.driver_properties
		? driverProperties.driverID
		: static_cast<VkDriverId>(0);
	m_featureControl.driverId = driverId;

	if(driverId == VK_DRIVER_ID_MESA_RADV || driverId == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA)
		m_vendor = GfxVendor::Mesa;

	cemuLog_log(LogType::Force, "Using GPU: {}", properties.properties.deviceName);

	if (m_featureControl.deviceExtensions.driver_properties)
	{
		cemuLog_log(LogType::Force, "Driver version: {}", driverProperties.driverInfo);

		if(m_vendor == GfxVendor::Nvidia)
		{
			// multithreaded pipelines on nvidia (requires 515 or higher)
			m_featureControl.disableMultithreadedCompilation = (StringHelpers::ToInt(std::string(driverProperties.driverInfo)) < 515);
		}
	}

	else
	{
		cemuLog_log(LogType::Force, "Driver version (as stored in device info): {:08}", properties.properties.driverVersion);

		if(m_vendor == GfxVendor::Nvidia)
		{
			// if the driver does not support the extension,
			// it is assumed the driver is under version 515
			m_featureControl.disableMultithreadedCompilation = true;
		}
	}
}

void VulkanRenderer::GetDeviceFeatures()
{
	VulkanDeviceConfig::ExtensionAvailability extAvail{};
	extAvail.tooling_info = m_featureControl.deviceExtensions.tooling_info;
	extAvail.depth_range_unrestricted = m_featureControl.deviceExtensions.depth_range_unrestricted;
	extAvail.nv_fill_rectangle = m_featureControl.deviceExtensions.nv_fill_rectangle;
	extAvail.pipeline_feedback = m_featureControl.deviceExtensions.pipeline_feedback;
	extAvail.pipeline_creation_cache_control = m_featureControl.deviceExtensions.pipeline_creation_cache_control_ext;
	extAvail.custom_border_color = m_featureControl.deviceExtensions.custom_border_color;
	extAvail.cubic_filter = m_featureControl.deviceExtensions.cubic_filter;
	extAvail.driver_properties = m_featureControl.deviceExtensions.driver_properties;
	extAvail.external_memory_host = m_featureControl.deviceExtensions.external_memory_host;
	extAvail.synchronization2 = m_featureControl.deviceExtensions.synchronization2;
	extAvail.shader_float_controls = m_featureControl.deviceExtensions.shader_float_controls;
	extAvail.present_wait = m_featureControl.deviceExtensions.present_wait;
	extAvail.depth_clip_enable = m_featureControl.deviceExtensions.depth_clip_enable;
	extAvail.pipeline_robustness = m_featureControl.deviceExtensions.pipeline_robustness;
	extAvail.vertex_attribute_divisor = m_featureControl.deviceExtensions.vertex_attribute_divisor;
	extAvail.attachment_feedback_loop_layout = m_featureControl.deviceExtensions.attachment_feedback_loop_layout;
	extAvail.attachment_feedback_loop_dynamic_state = m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state;

	const bool canQueryPcc = VulkanDeviceConfig::CanQueryPipelineCreationCacheControl(
		extAvail, m_featureControl.instanceApiVersion, m_featureControl.deviceApiVersion);

	/* Get Vulkan features via GetPhysicalDeviceFeatures2 (chain only supported structs) */
	void* prevStruct = nullptr;
	VkPhysicalDeviceCustomBorderColorFeaturesEXT bcf{};
	if (extAvail.custom_border_color)
	{
		bcf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
		bcf.pNext = prevStruct;
		prevStruct = &bcf;
	}

	VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT pcc{};
	if (canQueryPcc)
	{
		pcc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
		pcc.pNext = prevStruct;
		prevStruct = &pcc;
	}

	VkPhysicalDevicePresentIdFeaturesKHR pidf{};
	VkPhysicalDevicePresentWaitFeaturesKHR pwf{};
	if (extAvail.present_wait)
	{
		pidf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
		pidf.pNext = prevStruct;
		prevStruct = &pidf;

		pwf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
		pwf.pNext = prevStruct;
		prevStruct = &pwf;
	}

	VkPhysicalDevicePipelineRobustnessFeaturesEXT pprf{};
	if (extAvail.pipeline_robustness)
	{
		pprf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT;
		pprf.pNext = prevStruct;
		prevStruct = &pprf;
	}

	VkPhysicalDeviceDepthClipEnableFeaturesEXT dcef{};
	if (extAvail.depth_clip_enable)
	{
		dcef.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT;
		dcef.pNext = prevStruct;
		prevStruct = &dcef;
	}

	VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT attachmentFeedbackLoopDynamicStateFeature{};
	if (extAvail.attachment_feedback_loop_dynamic_state)
	{
		attachmentFeedbackLoopDynamicStateFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT;
		attachmentFeedbackLoopDynamicStateFeature.pNext = prevStruct;
		prevStruct = &attachmentFeedbackLoopDynamicStateFeature;
	}

	VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT attachmentFeedbackLoopLayoutFeature{};
	if (extAvail.attachment_feedback_loop_layout)
	{
		attachmentFeedbackLoopLayoutFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT;
		attachmentFeedbackLoopLayoutFeature.pNext = prevStruct;
		prevStruct = &attachmentFeedbackLoopLayoutFeature;
	}

	VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vertexAttributeDivisorFeature{};
	if (extAvail.vertex_attribute_divisor)
	{
		vertexAttributeDivisorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;
		vertexAttributeDivisorFeature.pNext = prevStruct;
		prevStruct = &vertexAttributeDivisorFeature;
	}

	VkPhysicalDeviceFeatures2 physicalDeviceFeatures2{};
	physicalDeviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	physicalDeviceFeatures2.pNext = prevStruct;

	vkGetPhysicalDeviceFeatures2(m_physicalDevice, &physicalDeviceFeatures2);

	/* Get Vulkan device properties and limits */
	VkPhysicalDeviceFloatControlsPropertiesKHR pfcp{};
	prevStruct = nullptr;
	if (extAvail.shader_float_controls)
	{
		pfcp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES_KHR;
		pfcp.pNext = prevStruct;
		prevStruct = &pfcp;
	}

	VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR vertexAttributeDivisorProperties{};
	if (extAvail.vertex_attribute_divisor)
	{
		vertexAttributeDivisorProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR;
		vertexAttributeDivisorProperties.pNext = prevStruct;
		prevStruct = &vertexAttributeDivisorProperties;
	}

	VkPhysicalDeviceProperties2 prop2{};
	prop2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	prop2.pNext = prevStruct;

	vkGetPhysicalDeviceProperties2(m_physicalDevice, &prop2);

	VulkanDeviceConfig::QueriedFeatureSupport queried{};
	queried.instanceApiVersion = m_featureControl.instanceApiVersion;
	queried.deviceApiVersion = m_featureControl.deviceApiVersion;
	queried.driverId = m_featureControl.driverId;
	queried.pipelineCreationCacheControlFeature = canQueryPcc && (pcc.pipelineCreationCacheControl == VK_TRUE);
	queried.customBorderColorsFeature = extAvail.custom_border_color && (bcf.customBorderColors == VK_TRUE);
	queried.customBorderColorWithoutFormatFeature = extAvail.custom_border_color && (bcf.customBorderColorWithoutFormat == VK_TRUE);
	queried.presentIdFeature = extAvail.present_wait && (pidf.presentId == VK_TRUE);
	queried.presentWaitFeature = extAvail.present_wait && (pwf.presentWait == VK_TRUE);
	queried.pipelineRobustnessFeature = extAvail.pipeline_robustness && (pprf.pipelineRobustness == VK_TRUE);
	queried.depthClipEnableFeature = extAvail.depth_clip_enable && (dcef.depthClipEnable == VK_TRUE);
	queried.vertexAttributeInstanceRateDivisorFeature = extAvail.vertex_attribute_divisor && (vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor == VK_TRUE);
	queried.vertexAttributeSupportsNonZeroFirstInstance = extAvail.vertex_attribute_divisor && (vertexAttributeDivisorProperties.supportsNonZeroFirstInstance == VK_TRUE);
	queried.maxVertexAttribDivisor = extAvail.vertex_attribute_divisor ? vertexAttributeDivisorProperties.maxVertexAttribDivisor : 0u;
	queried.attachmentFeedbackLoopLayoutFeature = extAvail.attachment_feedback_loop_layout && (attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout == VK_TRUE);
	queried.attachmentFeedbackLoopDynamicStateFeature = extAvail.attachment_feedback_loop_dynamic_state && (attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState == VK_TRUE);
	queried.shaderRoundingModeRTEFloat32Prop = extAvail.shader_float_controls && (pfcp.shaderRoundingModeRTEFloat32 == VK_TRUE);

	const VulkanDeviceConfig::ResolvedDeviceConfig resolved = VulkanDeviceConfig::ResolveDeviceConfig(extAvail, queried);

	/* Apply resolved subfeatures consistently */
	m_featureControl.deviceExtensions.depth_range_unrestricted = resolved.depth_range_unrestricted;
	m_featureControl.deviceExtensions.nv_fill_rectangle = resolved.nv_fill_rectangle;
	m_featureControl.deviceExtensions.pipeline_feedback = resolved.pipeline_feedback;
	m_featureControl.deviceExtensions.pipeline_creation_cache_control = resolved.pipeline_creation_cache_control;
	m_featureControl.deviceExtensions.enable_pipeline_creation_cache_control_ext = resolved.enable_pipeline_creation_cache_control_ext;
	m_featureControl.deviceExtensions.custom_border_color = resolved.custom_border_color;
	m_featureControl.deviceExtensions.custom_border_color_without_format = resolved.custom_border_color_without_format;
	m_featureControl.deviceExtensions.cubic_filter = resolved.cubic_filter;
	m_featureControl.deviceExtensions.external_memory_host = resolved.external_memory_host;
	m_featureControl.deviceExtensions.synchronization2 = resolved.synchronization2;
	m_featureControl.deviceExtensions.dynamic_rendering = resolved.dynamic_rendering;
	m_featureControl.deviceExtensions.shader_float_controls = resolved.shader_float_controls;
	m_featureControl.deviceExtensions.present_wait = resolved.present_wait;
	m_featureControl.deviceExtensions.depth_clip_enable = resolved.depth_clip_enable;
	m_featureControl.deviceExtensions.pipeline_robustness = resolved.pipeline_robustness;
	m_featureControl.deviceExtensions.vertex_attribute_divisor = resolved.vertex_attribute_divisor;
	m_featureControl.deviceExtensions.attachment_feedback_loop_layout = resolved.attachment_feedback_loop_layout;
	m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state = resolved.attachment_feedback_loop_dynamic_state;
	m_featureControl.shaderFloatControls.shaderRoundingModeRTEFloat32 = resolved.shader_rounding_mode_rte_float32;

	if (resolved.present_wait)
	{
		cemuLog_log(LogType::Force, "Vulkan: present_wait extension: supported");
	}
	else if (extAvail.present_wait)
	{
		cemuLog_log(LogType::Force, "Vulkan: present_wait extension: unsupported (ext=1, presentId={}, presentWait={})",
			queried.presentIdFeature ? 1 : 0, queried.presentWaitFeature ? 1 : 0);
	}
	else
	{
		cemuLog_log(LogType::Force, "Vulkan: present_wait extension: unsupported");
	}

	if (!m_featureControl.shaderFloatControls.shaderRoundingModeRTEFloat32)
		cemuLog_log(LogType::Force, "Shader round mode control not available on this device or driver. Some rendering issues might occur.");

	if (!m_featureControl.deviceExtensions.pipeline_creation_cache_control)
	{
		cemuLog_log(LogType::Force, "VK_EXT_pipeline_creation_cache_control not supported. Cannot use asynchronous shader and pipeline compilation");
		// if async shader compilation is enabled show warning message
		if (GetConfig().async_compile)
			LatteOverlay_pushNotification(_tr("Async shader compile is enabled but not supported by the graphics driver\nCemu will use synchronous compilation which can cause additional stutter"), 10000);
	}
	if (!m_featureControl.deviceExtensions.custom_border_color_without_format)
	{
		if (extAvail.custom_border_color)
		{
			cemuLog_log(LogType::Force, "VK_EXT_custom_border_color is present but only with limited support. Cannot emulate arbitrary border color");
		}
		else
		{
			cemuLog_log(LogType::Force, "VK_EXT_custom_border_color not supported. Cannot emulate arbitrary border color");
		}
	}
	if (!m_featureControl.deviceExtensions.depth_clip_enable)
	{
		cemuLog_log(LogType::Force, "VK_EXT_depth_clip_enable not supported");
	}
	if (!UseAttachmentFeedbackLoop())
		cemuLog_log(LogType::Force, "VK_EXT_attachment_feedback_loop_layout(_dynamic_state) not supported");
	// get limits
	m_featureControl.limits.minUniformBufferOffsetAlignment = std::max(prop2.properties.limits.minUniformBufferOffsetAlignment, (VkDeviceSize)4);
	m_featureControl.limits.nonCoherentAtomSize = std::max(prop2.properties.limits.nonCoherentAtomSize, (VkDeviceSize)4);
	cemuLog_log(LogType::Force, fmt::format("VulkanLimits: UBAlignment {0} nonCoherentAtomSize {1}", prop2.properties.limits.minUniformBufferOffsetAlignment, prop2.properties.limits.nonCoherentAtomSize));
	// calculate used limits
	m_featureControl.limits.calcUniformBufferAlignmentM1 = std::max(m_featureControl.limits.minUniformBufferOffsetAlignment, m_featureControl.limits.nonCoherentAtomSize) - 1;
}

#if BOOST_OS_LINUX
#include <sys/wait.h>
#include "resource/IconsFontAwesome5.h"

int BreathOfTheWildChildProcessMain()
{
	InitializeGlobalVulkan();
	struct sigaction sa{};
	sa.sa_handler = [](int unused) { _exit(1); };

	int ret = sigaction(SIGABRT, &sa, nullptr);

	freopen("/dev/null", "w", stderr);

	setenv("RADV_DEBUG", "llvm", 1);

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	VkInstance instance = VK_NULL_HANDLE;
	if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
		return 1;
	InitializeInstanceVulkan(instance);

	// this function will abort() when LLVM is absent
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);

	vkDestroyInstance(instance, nullptr);
	return 0;
}

static void LinuxBreathOfTheWildWorkaround(VkInstance& instance, const VkInstanceCreateInfo* create_info)
{

	// if the user specified either shader backend, do nothing.
	// should parse the flag list but there are currently no other flags containing llvm or aco as a substring
	const char* debugEnvC = getenv("RADV_DEBUG");
	std::string_view debugEnv = debugEnvC != nullptr ? debugEnvC : "";
	if (debugEnv.find("aco") != std::string_view::npos || debugEnv.find("llvm") != std::string_view::npos)
		return;

	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);

	std::vector<VkPhysicalDevice> physicalDevices{count};
	vkEnumeratePhysicalDevices(instance, &count, physicalDevices.data());

	// Find the first AMD device using a RADV driver and store its version
	int version = 0;
	for (auto& i : physicalDevices)
	{
		VkPhysicalDeviceDriverProperties driverProps{};
		driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
		VkPhysicalDeviceProperties2 prop{};
		prop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		prop.pNext = &driverProps;
		vkGetPhysicalDeviceProperties2(i, &prop);
		if (prop.properties.vendorID != 0x1002 || driverProps.driverID != VK_DRIVER_ID_MESA_RADV)
			continue;

		version = prop.properties.driverVersion;
		break;
	}

	if (version == 0)
		return;


	int major = VK_API_VERSION_MAJOR(version);
	int minor = VK_API_VERSION_MINOR(version);
	int patch = VK_API_VERSION_PATCH(version);

	// If the driver is unaffected skip the workaround.
	// affected drivers:
	// 25.3.0 - 26.0.4
	if ((major <= 25 && minor < 3) || (major == 26 && (minor > 0 || patch >= 5)) || major > 26)
		return;

	// check if running with LLVM would crash because mesa is LLVM-less.
	int childID = fork();
	if (childID == 0) // inside this if statement runs in child
	{
		setenv("CEMU_DETECT_RADV","1", 1);
		execl("/proc/self/exe", "/proc/self/exe", nullptr);
		_exit(2); // exec failed so err on the safe side and signal failure
	}

	int childStatus = 0;
	waitpid(childID,  &childStatus, 0);

	// if the process didn't exit cleanly or failed to determine LLVM status
	if (!WIFEXITED(childStatus) || WEXITSTATUS(childStatus) == 2)
	{
		cemuLog_log(LogType::Force, "BOTW/RADV workaround not applied because detecting LLVM presence failed unexpectedly");
		return;
	}

	if (WEXITSTATUS(childStatus) == 1)
		cemuLog_log(LogType::Force, "BOTW/RADV workaround not applied because mesa was built without LLVM");

	// only continue if the process exits with code zero, which means it didn't crash
	if (WEXITSTATUS(childStatus) != 0)
		return;

	cemuLog_log(LogType::Force, "BOTW/RADV workaround active. Adding \"llvm\" to RADV_DEBUG environment variable");
	if (debugEnv.empty())
	{
		setenv("RADV_DEBUG", "llvm", 1);
	}
	else
	{
		std::string appendedDebugEnv{debugEnv};
		appendedDebugEnv.append(",llvm");
		setenv("RADV_DEBUG", appendedDebugEnv.c_str(), 1);
	}

	// recreate the vulkan instance to update debug setting
	vkDestroyInstance(instance, nullptr);
	VkResult err = vkCreateInstance(create_info, nullptr, &instance);
	// re-check for errors just in case.
	if (err != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Unable to re-create a Vulkan instance after RADV/LLVM workaround: {}", err));
	InitializeInstanceVulkan(instance);

	LatteOverlay_pushNotification(std::string{(const char*)ICON_FA_EXCLAMATION_TRIANGLE} + "RADV_DEBUG=llvm set automatically to avoid crashing due to a driver bug. If possible update mesa to 26.0.5 or newer", 10'000);

}

#endif

VulkanRenderer::VulkanRenderer() : Renderer(RendererAPI::Vulkan)
{
	glslang::InitializeProcess();

	cemuLog_log(LogType::Force, "------- Init Vulkan graphics backend -------");

	const bool useValidationLayer = cemuLog_isLoggingEnabled(LogType::VulkanValidation);
	if (useValidationLayer)
		cemuLog_log(LogType::Force, "Validation layer is enabled");

	VkResult err;

	// build list of layers
	m_layerNames.clear();
	if (useValidationLayer)
		m_layerNames.emplace_back("VK_LAYER_KHRONOS_validation");

	// check available instance extensions
	uint32 apiVersion = VK_API_VERSION_1_1;
	if (vkEnumerateInstanceVersion(&apiVersion) != VK_SUCCESS)
	{
		if (VK_API_VERSION_MAJOR(apiVersion) < 1 || VK_API_VERSION_MINOR(apiVersion) < 2)
			apiVersion = VK_API_VERSION_1_1;
	}

	cemuLog_log(LogType::Force, fmt::format("Vulkan instance version: {}.{}", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion)));

	auto extractResolvedConfig = [](const FeatureControl& fc) -> VulkanDeviceConfig::ResolvedDeviceConfig {
		VulkanDeviceConfig::ResolvedDeviceConfig cfg{};
		cfg.depth_range_unrestricted = fc.deviceExtensions.depth_range_unrestricted;
		cfg.nv_fill_rectangle = fc.deviceExtensions.nv_fill_rectangle;
		cfg.pipeline_feedback = fc.deviceExtensions.pipeline_feedback;
		cfg.pipeline_creation_cache_control = fc.deviceExtensions.pipeline_creation_cache_control;
		cfg.enable_pipeline_creation_cache_control_ext = fc.deviceExtensions.enable_pipeline_creation_cache_control_ext;
		cfg.custom_border_color = fc.deviceExtensions.custom_border_color;
		cfg.custom_border_color_without_format = fc.deviceExtensions.custom_border_color_without_format;
		cfg.cubic_filter = fc.deviceExtensions.cubic_filter;
		cfg.external_memory_host = fc.deviceExtensions.external_memory_host;
		cfg.synchronization2 = fc.deviceExtensions.synchronization2;
		cfg.dynamic_rendering = fc.deviceExtensions.dynamic_rendering;
		cfg.shader_float_controls = fc.deviceExtensions.shader_float_controls;
		cfg.shader_rounding_mode_rte_float32 = fc.shaderFloatControls.shaderRoundingModeRTEFloat32;
		cfg.present_wait = fc.deviceExtensions.present_wait;
		cfg.depth_clip_enable = fc.deviceExtensions.depth_clip_enable;
		cfg.pipeline_robustness = fc.deviceExtensions.pipeline_robustness;
		cfg.vertex_attribute_divisor = fc.deviceExtensions.vertex_attribute_divisor;
		cfg.attachment_feedback_loop_layout = fc.deviceExtensions.attachment_feedback_loop_layout;
		cfg.attachment_feedback_loop_dynamic_state = fc.deviceExtensions.attachment_feedback_loop_dynamic_state;
		return cfg;
	};

	auto applyResolvedConfig = [](const VulkanDeviceConfig::ResolvedDeviceConfig& cfg, FeatureControl& fc) {
		fc.deviceExtensions.depth_range_unrestricted = cfg.depth_range_unrestricted;
		fc.deviceExtensions.nv_fill_rectangle = cfg.nv_fill_rectangle;
		fc.deviceExtensions.pipeline_feedback = cfg.pipeline_feedback;
		fc.deviceExtensions.pipeline_creation_cache_control = cfg.pipeline_creation_cache_control;
		fc.deviceExtensions.enable_pipeline_creation_cache_control_ext = cfg.enable_pipeline_creation_cache_control_ext;
		fc.deviceExtensions.custom_border_color = cfg.custom_border_color;
		fc.deviceExtensions.custom_border_color_without_format = cfg.custom_border_color_without_format;
		fc.deviceExtensions.cubic_filter = cfg.cubic_filter;
		fc.deviceExtensions.external_memory_host = cfg.external_memory_host;
		fc.deviceExtensions.synchronization2 = cfg.synchronization2;
		fc.deviceExtensions.dynamic_rendering = cfg.dynamic_rendering;
		fc.deviceExtensions.shader_float_controls = cfg.shader_float_controls;
		fc.shaderFloatControls.shaderRoundingModeRTEFloat32 = cfg.shader_rounding_mode_rte_float32;
		fc.deviceExtensions.present_wait = cfg.present_wait;
		fc.deviceExtensions.depth_clip_enable = cfg.depth_clip_enable;
		fc.deviceExtensions.pipeline_robustness = cfg.pipeline_robustness;
		fc.deviceExtensions.vertex_attribute_divisor = cfg.vertex_attribute_divisor;
		fc.deviceExtensions.attachment_feedback_loop_layout = cfg.attachment_feedback_loop_layout;
		fc.deviceExtensions.attachment_feedback_loop_dynamic_state = cfg.attachment_feedback_loop_dynamic_state;
	};

	VkSurfaceKHR surface = VK_NULL_HANDLE;
	bool ctorCleanupArmed = true;
	struct CtorCleanupGuard
	{
		VulkanRenderer* self;
		VkSurfaceKHR* surfacePtr;
		bool* armed;
		~CtorCleanupGuard()
		{
			if (!(*armed))
				return;
			if (*surfacePtr != VK_NULL_HANDLE && self->m_instance != VK_NULL_HANDLE)
			{
				vkDestroySurfaceKHR(self->m_instance, *surfacePtr, nullptr);
				*surfacePtr = VK_NULL_HANDLE;
			}
#if BOOST_OS_WINDOWS
			self->m_dxgi_wrapper.reset();
#endif
			self->memoryManager.reset();
			if (self->m_logicalDevice != VK_NULL_HANDLE)
			{
				vkDestroyDevice(self->m_logicalDevice, nullptr);
				self->m_logicalDevice = VK_NULL_HANDLE;
			}
			if (self->m_instance != VK_NULL_HANDLE)
			{
				vkDestroyInstance(self->m_instance, nullptr);
				self->m_instance = VK_NULL_HANDLE;
			}
		}
	} ctorCleanupGuard{ this, &surface, &ctorCleanupArmed };

	std::optional<std::array<uint8, VK_UUID_SIZE>> selectedDeviceUuid;
	std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
	VkPhysicalDeviceFeatures supportedCoreFeatures{};

	auto initInstanceAndPhysicalDevice = [&](uint32 targetApiVersion, const std::optional<std::array<uint8, VK_UUID_SIZE>>& preferredUuid, bool allowLinuxBotwWorkaround) {
		m_featureControl = {};
		m_featureControl.instanceApiVersion = targetApiVersion;
		std::vector<const char*> enabledInstanceExtensions = CheckInstanceExtensionSupport(m_featureControl);

		VkApplicationInfo app_info{};
		app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		app_info.pApplicationName = EMULATOR_NAME;
		app_info.applicationVersion = VK_MAKE_VERSION(EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH);
		app_info.pEngineName = EMULATOR_NAME;
		app_info.engineVersion = app_info.applicationVersion;
		app_info.apiVersion = targetApiVersion;

		VkInstanceCreateInfo create_info{};
		create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		create_info.pApplicationInfo = &app_info;
		create_info.ppEnabledExtensionNames = enabledInstanceExtensions.data();
		create_info.enabledExtensionCount = enabledInstanceExtensions.size();
		create_info.ppEnabledLayerNames = m_layerNames.data();
		create_info.enabledLayerCount = m_layerNames.size();

		err = vkCreateInstance(&create_info, nullptr, &m_instance);

		if (err == VK_ERROR_LAYER_NOT_PRESENT)
		{
			cemuLog_log(LogType::Force, "Failed to enable vulkan validation (VK_LAYER_KHRONOS_validation)");
			create_info.enabledLayerCount = 0;
			err = vkCreateInstance(&create_info, nullptr, &m_instance);
		}

		if (err != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Unable to create a Vulkan instance: {}", err));

		if (!InitializeInstanceVulkan(m_instance))
			throw std::runtime_error("Unable to load instanced Vulkan functions");

		// Workaround for BOTW + RADV. Runes like Magnesis and the camera cause GPU crashes.
#if BOOST_OS_LINUX
		if (allowLinuxBotwWorkaround)
		{
			uint64 currentTitleId = CafeSystem::GetForegroundTitleId();
			if (currentTitleId == 0x00050000101c9500 || currentTitleId == 0x00050000101c9400 || currentTitleId == 0x00050000101c9300)
			{
				LinuxBreathOfTheWildWorkaround(m_instance, &create_info);
			}
		}
#else
		(void)allowLinuxBotwWorkaround;
#endif

		uint32_t device_count = 0;
		vkEnumeratePhysicalDevices(m_instance, &device_count, nullptr);
		if (device_count == 0)
			throw std::runtime_error("Failed to find a GPU with Vulkan support.");

		// create tmp surface to create a logical device
		surface = CreateFramebufferSurface(m_instance, WindowSystem::GetWindowInfo().window_main);

		auto& config = GetConfig();

		m_physicalDevice = VK_NULL_HANDLE;
		std::vector<VkPhysicalDevice> devices(device_count);
		vkEnumeratePhysicalDevices(m_instance, &device_count, devices.data());
		const auto candidates = CollectVulkanDeviceCandidates(surface, devices, true, IsDeviceSuitable);
		const auto selection = VulkanGpuSelectionPolicy::SelectPhysicalDevice(
			candidates, preferredUuid, config.vk_graphic_device_uuid);

		if (candidates.size() > 1 || !selection.selectedIndex.has_value())
		{
			for (size_t i = 0; i < candidates.size(); ++i)
			{
				const auto& c = candidates[i];
				cemuLog_log(LogType::Force, "Vulkan GPU[{}]: {} (type={}, vendor=0x{:04x}, device=0x{:04x}, suitable={})",
					i, c.name, VulkanGpuSelectionPolicy::GetDeviceTypeName(c.deviceType),
					c.vendorId, c.deviceId, c.suitable ? 1 : 0);
			}
		}

		if (!selection.selectedIndex.has_value())
		{
			cemuLog_log(LogType::Force, "No physical GPU could be found with the required extensions and swap chain support.");
			throw std::runtime_error("No physical GPU could be found with the required extensions and swap chain support.");
		}

		const size_t selectedIdx = *selection.selectedIndex;
		const auto& chosen = candidates[selectedIdx];
		if (selection.reason == VulkanGpuSelectionPolicy::SelectionReason::ConfiguredUuidNotFoundFallback &&
			!preferredUuid.has_value())
		{
			cemuLog_log(LogType::Force, "The selected GPU could not be found or is not suitable. Falling back to preferred GPU: {} ({})",
				chosen.name, VulkanGpuSelectionPolicy::GetDeviceTypeName(chosen.deviceType));
			config.vk_graphic_device_uuid = {}; // resetting device selection
		}
		else if (candidates.size() > 1)
		{
			cemuLog_log(LogType::Force, "Vulkan GPU selection: GPU[{}] {} (type={}, reason={})",
				selectedIdx, chosen.name,
				VulkanGpuSelectionPolicy::GetDeviceTypeName(chosen.deviceType),
				VulkanGpuSelectionPolicy::GetSelectionReasonName(selection.reason));
		}

		m_physicalDevice = devices[selectedIdx];
		m_selectedDeviceName = chosen.name;
		if (VulkanGpuSelectionPolicy::HasExplicitDeviceUuid(chosen.uuid))
			selectedDeviceUuid = chosen.uuid;
		else
			selectedDeviceUuid.reset();

		CheckDeviceExtensionSupport(m_physicalDevice, m_featureControl); // todo - merge this with GetDeviceFeatures and separate from IsDeviceSuitable?

		DetermineVendor();
		GetDeviceFeatures();

		// init memory manager
		memoryManager.reset(new VKRMemoryManager(this));

		try
		{
			VkPhysicalDeviceIDProperties physDeviceIDProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
			VkPhysicalDeviceProperties2 physDeviceProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
			physDeviceProps.pNext = &physDeviceIDProps;
			vkGetPhysicalDeviceProperties2(m_physicalDevice, &physDeviceProps);

			#if BOOST_OS_WINDOWS
			m_dxgi_wrapper = std::make_unique<DXGIWrapper>(physDeviceIDProps.deviceLUID);
			#endif
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "can't create dxgi wrapper: {}", ex.what());
		}

		m_indices = FindQueueFamilies(surface, m_physicalDevice);
		std::set<int> uniqueQueueFamilies = { m_indices.graphicsFamily, m_indices.presentFamily };
		queueCreateInfos = CreateQueueCreateInfos(uniqueQueueFamilies);

		VkPhysicalDeviceFeatures2 deviceFeatures2 = {};
		deviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
		vkGetPhysicalDeviceFeatures2(m_physicalDevice, &deviceFeatures2);
		supportedCoreFeatures = deviceFeatures2.features;
	};

	initInstanceAndPhysicalDevice(apiVersion, std::nullopt, /*allowLinuxBotwWorkaround=*/true);

	if (!supportedCoreFeatures.logicOp)
	{
		cemuLog_log(LogType::Force, "LogicOp not supported by the driver, some rendering issues might occur");
#if BOOST_OS_MACOS
		cemuLog_log(LogType::Force, "Install the privateapi variant of MoltenVK to get logicOp support on macOS");
#endif
	}
	if (!m_featureControl.deviceExtensions.pipeline_robustness)
		cemuLog_log(LogType::Force, "VK_EXT_pipeline_robustness not supported. Falling back to robustBufferAccess");
	if (!supportedCoreFeatures.vertexPipelineStoresAndAtomics)
		cemuLog_log(LogType::Force, "vertexPipelineStoresAndAtomics not supported by the driver. Games which use the streamout feature will not render correctly");
	if (!supportedCoreFeatures.geometryShader)
		cemuLog_log(LogType::Force, "Geometry shaders are not supported by the driver. Games which use geometry shaders will not render correctly");

	// Staged logical device creation:
	//   Stage1_Full                    -> spec-compliant full optional feature set
	//   Stage2_MinimalExtensions       -> required extensions only, pNext=nullptr
	//   Stage3a_NoImplicitLayers_Full  -> clean VkInstance (VK_LOADER_LAYERS_DISABLE=~implicit~, api<=1.3), full extensions
	//   Stage3b_NoImplicitLayers_Minimal -> clean VkInstance, required extensions only
	auto currentFullConfig = extractResolvedConfig(m_featureControl);
	auto stage = VulkanDeviceConfig::DeviceCreationStage::Stage1_Full;
	bool implicitLayersIsolated = false;
	VkResult result = VK_ERROR_INITIALIZATION_FAILED;

	while (stage != VulkanDeviceConfig::DeviceCreationStage::Failed)
	{
		const auto attemptConfig = VulkanDeviceConfig::IsMinimalStage(stage)
			? VulkanDeviceConfig::StripOptionalFeaturesForSafeFallback(currentFullConfig)
			: currentFullConfig;
		applyResolvedConfig(attemptConfig, m_featureControl);

		const VkPhysicalDeviceFeatures deviceFeatures =
			VulkanDeviceConfig::BuildCoreDeviceFeatures(supportedCoreFeatures, attemptConfig.pipeline_robustness);
		m_featureControl.geometryShader = deviceFeatures.geometryShader == VK_TRUE;
		m_graphicsShaderStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		if (m_featureControl.geometryShader)
			m_graphicsShaderStageMask |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;

		VulkanDeviceConfig::DeviceFeatureChain featureChain;
		const void* deviceExtensionFeatures = featureChain.Build(attemptConfig);

		std::vector<const char*> used_extensions;
		VkDeviceCreateInfo createInfo = CreateDeviceCreateInfo(queueCreateInfos, deviceFeatures, deviceExtensionFeatures, used_extensions);

		result = vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_logicalDevice);
		if (result == VK_SUCCESS)
		{
			if (stage != VulkanDeviceConfig::DeviceCreationStage::Stage1_Full)
			{
				cemuLog_log(LogType::Force, "Vulkan: Logical device created via recovery stage {} (extensions={}, pNextFeatures={})",
					VulkanDeviceConfig::StageName(stage),
					used_extensions.size(),
					JoinCStringList(VulkanDeviceConfig::DescribeEnabledFeatureChain(attemptConfig)));
			}
			break;
		}

		cemuLog_log(LogType::Force,
			"Vulkan: vkCreateDevice failed at {} (error={}, gpu={}, vendor=0x{:04x}, device=0x{:04x}, driverId={}, instanceApi={}.{}, deviceApi={}.{})",
			VulkanDeviceConfig::StageName(stage),
			static_cast<sint32>(result),
			m_selectedDeviceName,
			m_featureControl.vendorId,
			m_featureControl.deviceId,
			static_cast<uint32_t>(m_featureControl.driverId),
			VK_API_VERSION_MAJOR(m_featureControl.instanceApiVersion),
			VK_API_VERSION_MINOR(m_featureControl.instanceApiVersion),
			VK_API_VERSION_MAJOR(m_featureControl.deviceApiVersion),
			VK_API_VERSION_MINOR(m_featureControl.deviceApiVersion));
		cemuLog_log(LogType::Force, "Vulkan: {} requested extensions ({}): {}",
			VulkanDeviceConfig::StageName(stage),
			used_extensions.size(),
			JoinCStringList(used_extensions));
		cemuLog_log(LogType::Force, "Vulkan: {} pNext features: {}",
			VulkanDeviceConfig::StageName(stage),
			JoinCStringList(VulkanDeviceConfig::DescribeEnabledFeatureChain(attemptConfig)));
		if (stage == VulkanDeviceConfig::DeviceCreationStage::Stage1_Full)
		{
			const auto visibleLayers = QueryVisibleVulkanInstanceLayers();
			cemuLog_log(LogType::Force, "Vulkan: Visible instance layers ({}): {}",
				visibleLayers.size(), JoinStringList(visibleLayers));
#if BOOST_OS_WINDOWS
			const auto implicitManifests = QueryWindowsEnabledImplicitLayerManifestBasenames();
			cemuLog_log(LogType::Force, "Vulkan: Enabled Windows implicit layer manifests ({}): {}",
				implicitManifests.size(), JoinStringList(implicitManifests));
#endif
		}

		const auto existingLayersDisable = ReadProcessEnvVar("VK_LOADER_LAYERS_DISABLE");
		const auto nextLayersDisable = VulkanDeviceConfig::BuildImplicitLayerDisableEnvValue(
			existingLayersDisable ? existingLayersDisable->c_str() : nullptr);
		const uint32 safeApiVersion = VulkanDeviceConfig::ComputeSafeFallbackInstanceApiVersion(apiVersion);
		const bool canIsolateLayersOrApi = !implicitLayersIsolated &&
			(nextLayersDisable.has_value() || safeApiVersion < m_featureControl.instanceApiVersion);

		const auto nextStage = VulkanDeviceConfig::NextCreationStage(
			stage,
			currentFullConfig.HasAnyOptionalExtensionsOrFeatures(),
			canIsolateLayersOrApi);
		if (nextStage == VulkanDeviceConfig::DeviceCreationStage::Failed)
			break;

		if (VulkanDeviceConfig::RequiresInstanceRebuild(nextStage))
		{
			implicitLayersIsolated = true;
			if (surface != VK_NULL_HANDLE)
			{
				vkDestroySurfaceKHR(m_instance, surface, nullptr);
				surface = VK_NULL_HANDLE;
			}
#if BOOST_OS_WINDOWS
			m_dxgi_wrapper.reset();
#endif
			memoryManager.reset();
			if (m_instance != VK_NULL_HANDLE)
			{
				vkDestroyInstance(m_instance, nullptr);
				m_instance = VK_NULL_HANDLE;
			}
			m_physicalDevice = VK_NULL_HANDLE;

			if (nextLayersDisable.has_value())
			{
				cemuLog_log(LogType::Force, "Vulkan: Retrying instance creation with VK_LOADER_LAYERS_DISABLE={}", *nextLayersDisable);
				SetProcessEnvVar("VK_LOADER_LAYERS_DISABLE", nextLayersDisable->c_str());
			}
			if (safeApiVersion < apiVersion)
			{
				cemuLog_log(LogType::Force, "Vulkan: Clamping fallback instance API version from {}.{} to {}.{}",
					VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion),
					VK_API_VERSION_MAJOR(safeApiVersion), VK_API_VERSION_MINOR(safeApiVersion));
			}

			try
			{
				initInstanceAndPhysicalDevice(safeApiVersion, selectedDeviceUuid, /*allowLinuxBotwWorkaround=*/false);
				currentFullConfig = extractResolvedConfig(m_featureControl);
			}
			catch (const std::exception& ex)
			{
				cemuLog_log(LogType::Force, "Vulkan: Stage 3 layer-isolated instance rebuild failed: {}", ex.what());
				break;
			}
		}

		stage = nextStage;
	}

	if (m_logicalDevice == VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "Vulkan: Unable to create a logical device. Error {}", (sint32)result);
		throw std::runtime_error(fmt::format("Unable to create a logical device: {}", result));
	}

	InitializeDeviceVulkan(m_logicalDevice);

	vkGetDeviceQueue(m_logicalDevice, m_indices.graphicsFamily, 0, &m_graphicsQueue);
	vkGetDeviceQueue(m_logicalDevice, m_indices.graphicsFamily, 0, &m_presentQueue);

	vkDestroySurfaceKHR(m_instance, surface, nullptr);
	surface = VK_NULL_HANDLE;
	ctorCleanupArmed = false;

	if (useValidationLayer && m_featureControl.instanceExtensions.debug_utils)
	{
		PFN_vkCreateDebugUtilsMessengerEXT vkCreateDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT"));

		VkDebugUtilsMessengerCreateInfoEXT debugCallback{};
		debugCallback.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
		debugCallback.pNext = nullptr;
		debugCallback.flags = 0;
		debugCallback.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT;
		debugCallback.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
		debugCallback.pfnUserCallback = &DebugUtilsCallback;

		vkCreateDebugUtilsMessengerEXT(m_instance, &debugCallback, nullptr, &m_debugCallback);

		cemuLog_log(LogType::Force, "Debug: Vulkan validation layer enabled, vkCreateDebugUtilsMessengerEXT will be used to log validation errors");
	}

	if (this->IsTracingToolEnabled())
		cemuLog_log(LogType::Force, "Debug: Tracing tool detected, will recompile all shaders with debug info enabled. This disables the SPIR-V cache.");
	if (this->IsDebugMarkersEnabled())
		cemuLog_log(LogType::Force, "Debug: Detected tool capable of using debug markers, will use vkDebugMarkerSetObjectNameEXT to identify Vulkan objects");

	// set initial viewport and scissor box size
	m_state.currentViewport.width = 4;
	m_state.currentViewport.height = 4;
	m_state.currentScissorRect.extent.width = 4;
	m_state.currentScissorRect.extent.height = 4;

	QueryMemoryInfo();
	QueryAvailableFormats();
	CreateCommandPool();
	CreateCommandBuffers();
	CreateDescriptorPool();
	swapchain_createDescriptorSetLayout();

	// extension info
	// cemuLog_log(LogType::Force, "VK_KHR_dynamic_rendering: {}", m_featureControl.deviceExtensions.dynamic_rendering?"supported":"not supported");

	void* bufferPtr;
	// init ringbuffer for uniform vars
	m_uniformVarBufferMemoryIsCoherent = false;
	if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true; // unified memory
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else
	{
		memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory);
	}

	if (!m_uniformVarBufferMemoryIsCoherent)
		cemuLog_log(LogType::Force, "[Vulkan-Info] Using non-coherent memory for uniform data");
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_uniformVarBufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_uniformVarBufferPtr = (uint8*)bufferPtr;

	// texture readback buffer
	if (!memoryManager->CreateBuffer(TEXTURE_READBACK_SIZE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_textureReadbackBuffer, m_textureReadbackBufferMemory))
	{
		memoryManager->CreateBuffer(TEXTURE_READBACK_SIZE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_textureReadbackBuffer, m_textureReadbackBufferMemory);
	}
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_textureReadbackBufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_textureReadbackBufferPtr = (uint8*)bufferPtr;

	// transform feedback ringbuffer
	VkBufferUsageFlags xfbRingBufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	memoryManager->CreateBuffer(LatteStreamout_GetRingBufferSize(), xfbRingBufferUsage, 0, m_xfbRingBuffer, m_xfbRingBufferMemory);

	// occlusion query result buffer
	if (!memoryManager->CreateBuffer(OCCLUSION_QUERY_POOL_SIZE * sizeof(uint64), VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults))
	{
		memoryManager->CreateBuffer(OCCLUSION_QUERY_POOL_SIZE * sizeof(uint64), VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults);
	}
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_occlusionQueries.memoryQueryResults, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_occlusionQueries.ptrQueryResults = (uint64*)bufferPtr;

	for (sint32 i = 0; i < OCCLUSION_QUERY_POOL_SIZE; i++)
		m_occlusionQueries.list_availableQueryIndices.emplace_back(i);

	// start compilation threads
	RendererShaderVk::Init(); // shaders
	PipelineCompiler::CompileThreadPool_Start(); // pipelines
}

VulkanRenderer::~VulkanRenderer()
{
	auto waitDeviceIdleNoexcept = [this]() noexcept {
		if (m_logicalDevice == VK_NULL_HANDLE)
			return;
		try
		{
			WaitDeviceIdle();
		}
		catch (...)
		{
		}
	};

	try
	{
		ShutdownDecoupledPresent();
	}
	catch (const std::exception& ex)
	{
		try
		{
			cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring ShutdownDecoupledPresent error during shutdown: {}", ex.what());
		}
		catch (...)
		{
		}
	}
	catch (...)
	{
		try
		{
			cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring unknown ShutdownDecoupledPresent error during shutdown");
		}
		catch (...)
		{
		}
	}

	if (m_logicalDevice != VK_NULL_HANDLE)
	{
		if (m_state.currentCommandBuffer != VK_NULL_HANDLE &&
			m_cmdBufferRecording &&
			!m_deviceLost.load(std::memory_order_acquire))
		{
			try
			{
				SubmitCommandBuffer();
				WaitDeviceIdle();
				WaitCommandBufferFinished(GetCurrentCommandBufferId());
			}
			catch (const std::exception& ex)
			{
				m_deviceLost.store(true, std::memory_order_release);
				try
				{
					cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring Vulkan submit/wait error during shutdown: {}", ex.what());
				}
				catch (...)
				{
				}
				waitDeviceIdleNoexcept();
			}
			catch (...)
			{
				m_deviceLost.store(true, std::memory_order_release);
				try
				{
					cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring unknown Vulkan submit/wait error during shutdown");
				}
				catch (...)
				{
				}
				waitDeviceIdleNoexcept();
			}
		}
		else
		{
			waitDeviceIdleNoexcept();
		}
	}

	// shut down pipeline save thread
	m_destructionRequested.store(true, std::memory_order_release);
	m_pipeline_cache_semaphore.notify();
	if (m_pipeline_cache_save_thread.joinable())
	{
		try
		{
			m_pipeline_cache_save_thread.join();
		}
		catch (const std::exception& ex)
		{
			try
			{
				cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring pipeline cache save thread join error: {}", ex.what());
			}
			catch (...)
			{
			}
		}
		catch (...)
		{
			try
			{
				cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring unknown pipeline cache save thread join error");
			}
			catch (...)
			{
			}
		}
	}

	if (m_logicalDevice == VK_NULL_HANDLE)
	{
		m_padSwapchainInfo = nullptr;
		m_mainSwapchainInfo = nullptr;
		delete defaultShaders.copySurface_vs;
		defaultShaders.copySurface_vs = nullptr;
		delete defaultShaders.copySurface_psColor2Depth;
		defaultShaders.copySurface_psColor2Depth = nullptr;
		delete defaultShaders.copySurface_psDepth2Color;
		defaultShaders.copySurface_psDepth2Color = nullptr;
		if (m_instance != VK_NULL_HANDLE && m_debugCallback)
		{
			PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(m_instance, "vkDestroyDebugUtilsMessengerEXT"));
			if (vkDestroyDebugUtilsMessengerEXT)
				vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugCallback, nullptr);
			m_debugCallback = nullptr;
		}
		memoryManager.reset();
		if (m_instance != VK_NULL_HANDLE)
		{
			vkDestroyInstance(m_instance, nullptr);
			m_instance = VK_NULL_HANDLE;
		}
		return;
	}

	// After best-effort GPU idle / device-lost drain, mark all submitted command buffers
	// as finished so queued Vulkan objects can be destroyed without spinning forever.
	// Drain before destroying m_descriptorPool so queued VKRObjectDescriptorSet entries
	// free from a live pool.
	if (m_countCommandBufferFinished <= m_numSubmittedCmdBuffers)
	{
		m_countCommandBufferFinished = m_numSubmittedCmdBuffers + 1;
		if (memoryManager)
		{
			try
			{
				memoryManager->cleanupBuffers(m_countCommandBufferFinished);
			}
			catch (...)
			{
			}
		}
	}
	DrainDestructionQueueForShutdown();

	if (m_pipeline_cache != VK_NULL_HANDLE)
	{
		vkDestroyPipelineCache(m_logicalDevice, m_pipeline_cache, nullptr);
		m_pipeline_cache = VK_NULL_HANDLE;
	}

	if (m_descriptorPool != VK_NULL_HANDLE)
	{
		if (!m_backbufferBlitDescriptorSetCache.empty())
		{
			try
			{
				std::vector<VkDescriptorSet> freeVector;
				freeVector.reserve(m_backbufferBlitDescriptorSetCache.size());
				std::transform(m_backbufferBlitDescriptorSetCache.begin(), m_backbufferBlitDescriptorSetCache.end(), std::back_inserter(freeVector), [](auto& i) {
					return i.second;
				});
				vkFreeDescriptorSets(m_logicalDevice, m_descriptorPool, static_cast<uint32>(freeVector.size()), freeVector.data());
			}
			catch (...)
			{
			}
		}
		vkDestroyDescriptorPool(m_logicalDevice, m_descriptorPool, nullptr);
		m_descriptorPool = VK_NULL_HANDLE;
	}
	m_backbufferBlitDescriptorSetCache.clear();

	for (auto& i : m_backbufferBlitPipelineCache)
	{
		vkDestroyPipeline(m_logicalDevice, i.second, nullptr);
	}
	m_backbufferBlitPipelineCache = {};

	if (m_occlusionQueries.queryPool != VK_NULL_HANDLE)
	{
		vkDestroyQueryPool(m_logicalDevice, m_occlusionQueries.queryPool, nullptr);
		m_occlusionQueries.queryPool = VK_NULL_HANDLE;
	}

	if (m_swapchainDescriptorSetLayout != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorSetLayout(m_logicalDevice, m_swapchainDescriptorSetLayout, nullptr);
		m_swapchainDescriptorSetLayout = VK_NULL_HANDLE;
	}

	// shut down imgui
	ImGui_ImplVulkan_Shutdown();

	// delete null objects
	DeleteNullObjects();

	// delete buffers
	if (memoryManager)
	{
		memoryManager->DeleteBuffer(m_uniformVarBuffer, m_uniformVarBufferMemory);
		memoryManager->DeleteBuffer(m_textureReadbackBuffer, m_textureReadbackBufferMemory);
		memoryManager->DeleteBuffer(m_xfbRingBuffer, m_xfbRingBufferMemory);
		memoryManager->DeleteBuffer(m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults);
		memoryManager->DeleteBuffer(m_bufferCache, m_bufferCacheMemory);
	}

	m_padSwapchainInfo = nullptr;
	m_mainSwapchainInfo = nullptr;

	// clean up resources used for surface copy
	surfaceCopy_cleanup();

	// clean up default shaders
	delete defaultShaders.copySurface_vs;
	defaultShaders.copySurface_vs = nullptr;
	delete defaultShaders.copySurface_psColor2Depth;
	defaultShaders.copySurface_psColor2Depth = nullptr;
	delete defaultShaders.copySurface_psDepth2Color;
	defaultShaders.copySurface_psDepth2Color = nullptr;

	// destroy misc
	for (auto& it : m_cmdBufferFences)
	{
		if (it != VK_NULL_HANDLE)
		{
			vkDestroyFence(m_logicalDevice, it, nullptr);
			it = VK_NULL_HANDLE;
		}
	}

	for (auto& sem : m_commandBufferSemaphores)
	{
		if (sem != VK_NULL_HANDLE)
		{
			vkDestroySemaphore(m_logicalDevice, sem, nullptr);
			sem = VK_NULL_HANDLE;
		}
	}

	if (m_pipelineLayout != VK_NULL_HANDLE)
	{
		vkDestroyPipelineLayout(m_logicalDevice, m_pipelineLayout, nullptr);
		m_pipelineLayout = VK_NULL_HANDLE;
	}

	if (m_commandPool != VK_NULL_HANDLE)
	{
		vkDestroyCommandPool(m_logicalDevice, m_commandPool, nullptr);
		m_commandPool = VK_NULL_HANDLE;
	}

	VKRObjectSampler::DestroyCache();

	// destroy debug callback
	if (m_instance != VK_NULL_HANDLE && m_debugCallback)
	{
		PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(m_instance, "vkDestroyDebugUtilsMessengerEXT"));
		if (vkDestroyDebugUtilsMessengerEXT)
			vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugCallback, nullptr);
		m_debugCallback = nullptr;
	}

	// Drain any objects released by surfaceCopy_cleanup() / DestroyCache()
	DrainDestructionQueueForShutdown();

	// destroy memory manager
	memoryManager.reset();

	// destroy instance, devices
	if (m_instance != VK_NULL_HANDLE)
	{
		if (m_logicalDevice != VK_NULL_HANDLE)
		{
			vkDestroyDevice(m_logicalDevice, nullptr);
			m_logicalDevice = VK_NULL_HANDLE;
		}

		vkDestroyInstance(m_instance, nullptr);
		m_instance = VK_NULL_HANDLE;
	}

	// crashes?
	//glslang::FinalizeProcess();
}

VulkanRenderer* VulkanRenderer::GetInstance()
{
	cemu_assert_debug(g_renderer->GetType() == RendererAPI::Vulkan);
	return static_cast<VulkanRenderer*>(g_renderer.get());
}

void VulkanRenderer::InitializeSurface(const Vector2i& size, bool mainWindow)
{
	if (mainWindow)
	{
		m_mainSwapchainInfo = std::make_unique<SwapchainInfoVk>(mainWindow, size);
		m_mainSwapchainInfo->Create();
	}
	else
	{
		m_padSwapchainInfo = std::make_unique<SwapchainInfoVk>(mainWindow, size);
		// todo: figure out a way to exclusively create swapchain on main LatteThread
		m_padSwapchainInfo->Create();
	}
}

const std::unique_ptr<SwapchainInfoVk>& VulkanRenderer::GetChainInfoPtr(bool mainWindow) const
{
	return mainWindow ? m_mainSwapchainInfo : m_padSwapchainInfo;
}

SwapchainInfoVk& VulkanRenderer::GetChainInfo(bool mainWindow) const
{
	return *GetChainInfoPtr(mainWindow);
}

void VulkanRenderer::StopUsingPadAndWait()
{
	m_destroyPadSwapchainNextAcquire.test_and_set();
	m_destroyPadSwapchainNextAcquire.wait(true);
}

bool VulkanRenderer::IsPadWindowActive()
{
	return IsSwapchainInfoValid(false);
}

void VulkanRenderer::HandleScreenshotRequest(LatteTextureView* texView, bool padView)
{
	if (m_screenshot_include_overlay)
		return;
	if (!m_screenshot_requested && m_screenshot_state == ScreenshotState::None)
		return;

	if (IsSwapchainInfoValid(false))
	{
		// we already took a pad view screenshow and want a main window screenshot
		if (m_screenshot_state == ScreenshotState::Main && padView)
			return;

		if (m_screenshot_state == ScreenshotState::Pad && !padView)
			return;

		// remember which screenshot is left to take
		if (m_screenshot_state == ScreenshotState::None)
			m_screenshot_state = padView ? ScreenshotState::Main : ScreenshotState::Pad;
		else
			m_screenshot_state = ScreenshotState::None;
	}
	else
		m_screenshot_state = ScreenshotState::None;

	auto texViewVk = (LatteTextureViewVk*)texView;
	auto baseImageTex = texViewVk->GetBaseImage();

	auto textureVk = baseImageTex->GetImageObj();
	textureVk->flagForCurrentCommandBuffer();

	auto dumpImage = textureVk->m_image;
	auto baseImage = dumpImage;

	int width, height;
	baseImageTex->GetEffectiveSize(width, height, 0);

	VkImage image = nullptr;
	VkDeviceMemory imageMemory = nullptr;

	if (texViewVk->firstMip != 0)
	{
		cemuLog_log(LogType::Force, "Failed to capture screenshot: capturing non-zero mip is not supported");
		return;
	}

	auto format = baseImageTex->GetFormat();
	if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB && format != VK_FORMAT_R8G8B8_UNORM && format != VK_FORMAT_R8G8B8_SNORM)
	{
		VkFormatProperties formatProps;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &formatProps);
		bool supportsBlit = (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;

		const bool dstUsesSRGB = (!padView && LatteGPUState.tvBufferUsesSRGB) || (padView && LatteGPUState.drcBufferUsesSRGB);
		const auto blitFormat = dstUsesSRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;

		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, blitFormat, &formatProps);
		supportsBlit &= (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;

		if (!supportsBlit)
		{
			cemuLog_log(LogType::Force, "Screenshot failed: Framebuffer is not in RGB8 format and blitting is unsupported");
			return;
		}

		// convert texture using blitting
		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.format = blitFormat;
		imageInfo.extent = {(uint32)width, (uint32)height, 1};
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.arrayLayers = 1;
		imageInfo.mipLevels = 1;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;

		if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &image) != VK_SUCCESS)
			return;

		VkMemoryRequirements memRequirements;
		vkGetImageMemoryRequirements(m_logicalDevice, image, &memRequirements);

		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memRequirements.size;
		uint32 memIndex;
		bool foundMemory = memoryManager->FindMemoryType(memRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex);
		if (!foundMemory)
		{
			vkDestroyImage(m_logicalDevice, image, nullptr);
			cemuLog_log(LogType::Force, "Screenshot request failed due to incompatible vulkan memory types.");
			return;
		}
		allocInfo.memoryTypeIndex = memIndex;

		if (vkAllocateMemory(m_logicalDevice, &allocInfo, nullptr, &imageMemory) != VK_SUCCESS)
		{
			vkDestroyImage(m_logicalDevice, image, nullptr);
			cemuLog_log(LogType::Force, "Screenshot request failed due to failed memory allocation.");
			return;
		}

		vkBindImageMemory(m_logicalDevice, image, imageMemory, 0);

		// prepare dst image for blitting
		{
			VkImageSubresourceRange range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.baseMipLevel = 0;
			range.levelCount = 1;
			range.baseArrayLayer = 0;
			range.layerCount = 1;
			// TRANSFER_READ is here only to silence validation as srcStageMask = 0 is only supported when using synchronization2
			barrier_image<TRANSFER_READ, TRANSFER_WRITE>(image, range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		}
		// prepare src image for blitting
		{
			VkImageSubresourceLayers range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.mipLevel = 0;
			range.baseArrayLayer = texViewVk->firstSlice;
			range.layerCount = 1;
			barrier_image<IMAGE_WRITE | TRANSFER_WRITE, SYNC_OP::TRANSFER_READ>(baseImageTex, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		}

		VkOffset3D blitSize{width, height, 1};
		VkImageBlit imageBlitRegion{};
		imageBlitRegion.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imageBlitRegion.srcSubresource.mipLevel = 0;
		imageBlitRegion.srcSubresource.baseArrayLayer = texViewVk->firstSlice;
		imageBlitRegion.srcSubresource.layerCount = 1;
		imageBlitRegion.srcOffsets[1] = blitSize;

		imageBlitRegion.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imageBlitRegion.dstSubresource.mipLevel = 0;
		imageBlitRegion.dstSubresource.baseArrayLayer = 0;
		imageBlitRegion.dstSubresource.layerCount = 1;
		imageBlitRegion.dstOffsets[1] = blitSize;

		// Issue the blit command
		vkCmdBlitImage(m_state.currentCommandBuffer, dumpImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &imageBlitRegion, VK_FILTER_NEAREST);

		// dest image to general layout
		{
			VkImageSubresourceRange range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.baseMipLevel = 0;
			range.levelCount = 1;
			range.baseArrayLayer = 0;
			range.layerCount = 1;
			barrier_image<TRANSFER_WRITE, TRANSFER_READ>(image, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
		}
		// transition image back
		{
			VkImageSubresourceLayers range;
			range.aspectMask = baseImageTex->GetImageAspect();
			range.mipLevel = 0;
			range.baseArrayLayer = texViewVk->firstSlice;
			range.layerCount = 1;
			barrier_image<TRANSFER_READ, TRANSFER_WRITE | IMAGE_WRITE>(baseImageTex, range, baseImageTex->GetDefaultLayout());
		}

		format = VK_FORMAT_R8G8B8A8_UNORM;
		dumpImage = image;
	}

	uint32 size;
	switch (format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
		size = 4 * width * height;
		break;
	case VK_FORMAT_R8G8B8_UNORM:
	case VK_FORMAT_R8G8B8_SRGB:
		size = 3 * width * height;
		break;
	default:
		size = 0;
	}

	if (size == 0)
	{
		cemu_assert_debug(false);
		return;
	}

	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.bufferRowLength = width;
	region.bufferImageHeight = height;

	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.baseArrayLayer = 0;
	region.imageSubresource.layerCount = 1;
	region.imageSubresource.mipLevel = 0;

	region.imageOffset = { 0,0,0 };
	region.imageExtent = { (uint32)width,(uint32)height,1 };

	void* bufferPtr = nullptr;

	VkBuffer buffer = nullptr;
	VkDeviceMemory bufferMemory = nullptr;
	memoryManager->CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, buffer, bufferMemory);
	vkMapMemory(m_logicalDevice, bufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);

	// if no blit was necessary a barrier still needs to be inserted and slice may not be zero
	if (dumpImage == baseImage)
	{
		region.imageSubresource.baseArrayLayer = texViewVk->firstSlice;
		barrier_image<IMAGE_WRITE | TRANSFER_WRITE, TRANSFER_READ>(baseImageTex, region.imageSubresource, VK_IMAGE_LAYOUT_GENERAL);
	}

	vkCmdCopyImageToBuffer(m_state.currentCommandBuffer, dumpImage, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
	if (dumpImage == baseImage)
	{
		barrier_image<TRANSFER_READ, TRANSFER_WRITE | IMAGE_WRITE>(baseImageTex, region.imageSubresource, baseImageTex->GetDefaultLayout());
	}

	SubmitCommandBuffer();
	WaitCommandBufferFinished(GetCurrentCommandBufferId());

	bool formatValid = true;

	std::vector<uint8> rgb_data;
	rgb_data.reserve(3 * width * height);

	switch (format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
		for (auto ptr = (uint8*)bufferPtr; ptr < (uint8*)bufferPtr + size; ptr += 4)
		{
			rgb_data.emplace_back(*ptr);
			rgb_data.emplace_back(*(ptr + 1));
			rgb_data.emplace_back(*(ptr + 2));
		}
		break;
	case VK_FORMAT_R8G8B8A8_SRGB:
		for (auto ptr = (uint8*)bufferPtr; ptr < (uint8*)bufferPtr + size; ptr += 4)
		{
			rgb_data.emplace_back(SRGBComponentToRGB(*ptr));
			rgb_data.emplace_back(SRGBComponentToRGB(*(ptr + 1)));
			rgb_data.emplace_back(SRGBComponentToRGB(*(ptr + 2)));
		}
		break;
	case VK_FORMAT_R8G8B8_UNORM:
		std::copy((uint8*)bufferPtr, (uint8*)bufferPtr + size, rgb_data.begin());
		break;
	case VK_FORMAT_R8G8B8_SRGB:
		std::transform((uint8*)bufferPtr, (uint8*)bufferPtr + size, rgb_data.begin(), SRGBComponentToRGB);
		break;
	default:
		formatValid = false;
		cemu_assert_debug(false);
	}

	vkUnmapMemory(m_logicalDevice, bufferMemory);
	vkFreeMemory(m_logicalDevice, bufferMemory, nullptr);
	vkDestroyBuffer(m_logicalDevice, buffer, nullptr);

	if (image)
		vkDestroyImage(m_logicalDevice, image, nullptr);
	if (imageMemory)
		vkFreeMemory(m_logicalDevice, imageMemory, nullptr);

	if (formatValid)
		SaveScreenshot(rgb_data, width, height, !padView);
}

void VulkanRenderer::HandleOverlayScreenshotRequest(bool padView)
{
	if (!m_screenshot_requested || !m_screenshot_include_overlay || padView)
		return;
	if (!m_mainSwapchainInfo)
		return;

	const VkImage rtImage = GetRenderTargetImage(true);
	const VkExtent2D extent = GetRenderTargetExtent(true);
	const int width = static_cast<int>(extent.width);
	const int height = static_cast<int>(extent.height);
	if (rtImage == VK_NULL_HANDLE || width <= 0 || height <= 0)
		return;

	const VkFormat fmt = m_mainSwapchainInfo->m_surfaceFormat.format;
	const bool isBgra = (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB);
	const bool isRgba = (fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB);
	if (!isBgra && !isRgba)
	{
		cemuLog_log(LogType::Force, "Overlay screenshot unsupported swapchain format {}", static_cast<int>(fmt));
		return;
	}

	const uint32 size = static_cast<uint32>(4 * width * height);
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
	void* bufferPtr = nullptr;
	memoryManager->CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
		buffer, bufferMemory);
	vkMapMemory(m_logicalDevice, bufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);

	const VkImageLayout origLayout = m_mainDecoupledPresent
		? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
		: VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

	VkImageSubresourceRange range{};
	range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	range.baseMipLevel = 0;
	range.levelCount = 1;
	range.baseArrayLayer = 0;
	range.layerCount = 1;

	if (origLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
	{
		barrier_image<IMAGE_WRITE | TRANSFER_WRITE, TRANSFER_READ>(rtImage, range, origLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	}
	else
	{
		barrier_image<IMAGE_WRITE, TRANSFER_READ>(rtImage, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	}

	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.bufferRowLength = static_cast<uint32>(width);
	region.bufferImageHeight = static_cast<uint32>(height);
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.mipLevel = 0;
	region.imageSubresource.baseArrayLayer = 0;
	region.imageSubresource.layerCount = 1;
	region.imageOffset = { 0, 0, 0 };
	region.imageExtent = { static_cast<uint32>(width), static_cast<uint32>(height), 1 };

	vkCmdCopyImageToBuffer(m_state.currentCommandBuffer, rtImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);

	if (origLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
	{
		barrier_image<TRANSFER_READ, IMAGE_WRITE | TRANSFER_WRITE>(rtImage, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, origLayout);
	}

	SubmitCommandBuffer();
	WaitCommandBufferFinished(GetCurrentCommandBufferId());

	std::vector<uint8> rgb_data;
	rgb_data.reserve(static_cast<size_t>(3) * width * height);
	const uint8* src = static_cast<const uint8*>(bufferPtr);
	if (isBgra)
	{
		for (uint32 i = 0; i < size; i += 4)
		{
			rgb_data.emplace_back(src[i + 2]);
			rgb_data.emplace_back(src[i + 1]);
			rgb_data.emplace_back(src[i + 0]);
		}
	}
	else
	{
		for (uint32 i = 0; i < size; i += 4)
		{
			rgb_data.emplace_back(src[i + 0]);
			rgb_data.emplace_back(src[i + 1]);
			rgb_data.emplace_back(src[i + 2]);
		}
	}

	vkUnmapMemory(m_logicalDevice, bufferMemory);
	vkFreeMemory(m_logicalDevice, bufferMemory, nullptr);
	vkDestroyBuffer(m_logicalDevice, buffer, nullptr);

	SaveScreenshot(rgb_data, width, height, true);
}

static const float kQueuePriority = 1.0f;

std::vector<VkDeviceQueueCreateInfo> VulkanRenderer::CreateQueueCreateInfos(const std::set<sint32>& uniqueQueueFamilies) const
{
	std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;

	for (int queueFamily : uniqueQueueFamilies)
	{
		VkDeviceQueueCreateInfo queueCreateInfo{};
		queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueCreateInfo.queueFamilyIndex = queueFamily;
		queueCreateInfo.queueCount = 1;
		queueCreateInfo.pQueuePriorities = &kQueuePriority;
		queueCreateInfos.emplace_back(queueCreateInfo);
	}

	return queueCreateInfos;
}

VkDeviceCreateInfo VulkanRenderer::CreateDeviceCreateInfo(const std::vector<VkDeviceQueueCreateInfo>& queueCreateInfos, const VkPhysicalDeviceFeatures& deviceFeatures, const void* deviceExtensionStructs, std::vector<const char*>& used_extensions) const
{
	VulkanDeviceConfig::ResolvedDeviceConfig cfg{};
	cfg.depth_range_unrestricted = m_featureControl.deviceExtensions.depth_range_unrestricted;
	cfg.nv_fill_rectangle = m_featureControl.deviceExtensions.nv_fill_rectangle;
	cfg.pipeline_feedback = m_featureControl.deviceExtensions.pipeline_feedback;
	cfg.pipeline_creation_cache_control = m_featureControl.deviceExtensions.pipeline_creation_cache_control;
	cfg.enable_pipeline_creation_cache_control_ext = m_featureControl.deviceExtensions.enable_pipeline_creation_cache_control_ext;
	cfg.custom_border_color = m_featureControl.deviceExtensions.custom_border_color;
	cfg.custom_border_color_without_format = m_featureControl.deviceExtensions.custom_border_color_without_format;
	cfg.cubic_filter = m_featureControl.deviceExtensions.cubic_filter;
	cfg.external_memory_host = m_featureControl.deviceExtensions.external_memory_host;
	cfg.synchronization2 = m_featureControl.deviceExtensions.synchronization2;
	cfg.dynamic_rendering = m_featureControl.deviceExtensions.dynamic_rendering;
	cfg.shader_float_controls = m_featureControl.deviceExtensions.shader_float_controls;
	cfg.present_wait = m_featureControl.deviceExtensions.present_wait;
	cfg.depth_clip_enable = m_featureControl.deviceExtensions.depth_clip_enable;
	cfg.pipeline_robustness = m_featureControl.deviceExtensions.pipeline_robustness;
	cfg.vertex_attribute_divisor = m_featureControl.deviceExtensions.vertex_attribute_divisor;
	cfg.attachment_feedback_loop_layout = m_featureControl.deviceExtensions.attachment_feedback_loop_layout;
	cfg.attachment_feedback_loop_dynamic_state = m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state;
	used_extensions = VulkanDeviceConfig::BuildDeviceExtensionNames(cfg);

	VkDeviceCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	createInfo.pQueueCreateInfos = queueCreateInfos.data();
	createInfo.queueCreateInfoCount = (uint32_t)queueCreateInfos.size();
	createInfo.pEnabledFeatures = &deviceFeatures;
	createInfo.enabledExtensionCount = used_extensions.size();
	createInfo.ppEnabledExtensionNames = used_extensions.data();

	createInfo.pNext = deviceExtensionStructs;

	if (!m_layerNames.empty())
	{
		createInfo.enabledLayerCount = m_layerNames.size();
		createInfo.ppEnabledLayerNames = m_layerNames.data();
	}

	return createInfo;
}

RendererShader* VulkanRenderer::shader_create(RendererShader::ShaderType type, uint64 baseHash, uint64 auxHash, const std::string& source, bool isGameShader, bool isGfxPackShader)
{
	return new RendererShaderVk(type, baseHash, auxHash, isGameShader, isGfxPackShader, source);
}

VulkanRenderer::QueueFamilyIndices VulkanRenderer::FindQueueFamilies(VkSurfaceKHR surface, VkPhysicalDevice device)
{
	uint32_t queueFamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

	std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

	QueueFamilyIndices indices;
	for (int i = 0; i < (int)queueFamilies.size(); ++i)
	{
		const auto& queueFamily = queueFamilies[i];
		if (queueFamily.queueCount > 0 && queueFamily.queueFlags & VK_QUEUE_GRAPHICS_BIT)
			indices.graphicsFamily = i;

		VkBool32 presentSupport = false;
		const VkResult result = vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);
		if (result != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Error while attempting to check if a surface supports presentation: {}", result));

		if (queueFamily.queueCount > 0 && presentSupport)
			indices.presentFamily = i;

		if (indices.IsComplete())
			break;
	}

	return indices;
}

bool VulkanRenderer::CheckDeviceExtensionSupport(const VkPhysicalDevice device, FeatureControl& info)
{
	std::vector<VkExtensionProperties> availableDeviceExtensions;

	auto isExtensionAvailable = [&availableDeviceExtensions](const char* extensionName) -> bool
	{
		return std::find_if(availableDeviceExtensions.begin(), availableDeviceExtensions.end(),
			[&extensionName](const VkExtensionProperties& prop) -> bool
		{
			return strcmp(prop.extensionName, extensionName) == 0;
		}) != availableDeviceExtensions.cend();
	};

	uint32_t extensionCount;
	VkResult result = vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Cannot retrieve count of properties for a physical device: {}", result));

	availableDeviceExtensions.resize(extensionCount);
	result = vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableDeviceExtensions.data());
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Cannot retrieve properties for a physical device: {}", result));

	std::set<std::string> requiredExtensions(kRequiredDeviceExtensions.begin(), kRequiredDeviceExtensions.end());
	for (const auto& extension : availableDeviceExtensions)
	{
		requiredExtensions.erase(extension.extensionName);
	}

	info.deviceExtensions.tooling_info = isExtensionAvailable(VK_EXT_TOOLING_INFO_EXTENSION_NAME);
	info.deviceExtensions.depth_range_unrestricted = isExtensionAvailable(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
	info.deviceExtensions.nv_fill_rectangle = isExtensionAvailable(VK_NV_FILL_RECTANGLE_EXTENSION_NAME);
	info.deviceExtensions.pipeline_feedback = isExtensionAvailable(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
	info.deviceExtensions.pipeline_creation_cache_control_ext = isExtensionAvailable(VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
	info.deviceExtensions.cubic_filter = isExtensionAvailable(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
	info.deviceExtensions.custom_border_color = isExtensionAvailable(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
	info.deviceExtensions.driver_properties = isExtensionAvailable(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
	info.deviceExtensions.external_memory_host = isExtensionAvailable(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
	info.deviceExtensions.synchronization2 = false; // unused by Cemu renderer
	info.deviceExtensions.shader_float_controls = isExtensionAvailable(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
	info.deviceExtensions.dynamic_rendering = false; // isExtensionAvailable(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
	info.deviceExtensions.depth_clip_enable = isExtensionAvailable(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
	info.deviceExtensions.pipeline_robustness = isExtensionAvailable(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
	info.deviceExtensions.vertex_attribute_divisor = isExtensionAvailable(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
	info.deviceExtensions.attachment_feedback_loop_layout = isExtensionAvailable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
	info.deviceExtensions.attachment_feedback_loop_dynamic_state = isExtensionAvailable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
	// dynamic rendering doesn't provide any benefits for us right now. Driver implementations are very unoptimized as of Feb 2022
	info.deviceExtensions.present_wait = isExtensionAvailable(VK_KHR_PRESENT_WAIT_EXTENSION_NAME) && isExtensionAvailable(VK_KHR_PRESENT_ID_EXTENSION_NAME);

	// check for validation layers and frame debuggers
	info.usingDebugMarkerTool = false;
	info.usingTracingTool = false;
	if (info.deviceExtensions.tooling_info && vkGetPhysicalDeviceToolPropertiesEXT)
	{
		uint32_t toolCount = 0;
		if (vkGetPhysicalDeviceToolPropertiesEXT(device, &toolCount, nullptr) == VK_SUCCESS)
		{
			std::vector<VkPhysicalDeviceToolPropertiesEXT> toolProperties(toolCount);
			if (toolCount > 0 && vkGetPhysicalDeviceToolPropertiesEXT(device, &toolCount, toolProperties.data()) == VK_SUCCESS)
			{
				for (auto& itr : toolProperties)
				{
					if ((itr.purposes & VK_TOOL_PURPOSE_DEBUG_MARKERS_BIT_EXT) != 0 && info.instanceExtensions.debug_utils && vkSetDebugUtilsObjectNameEXT)
						info.usingDebugMarkerTool = true;
					if ((itr.purposes & VK_TOOL_PURPOSE_TRACING_BIT) != 0)
						info.usingTracingTool = true;
				}
			}
		}
	}

	return requiredExtensions.empty();
}

std::vector<const char*> VulkanRenderer::CheckInstanceExtensionSupport(FeatureControl& info)
{
	std::vector<VkExtensionProperties> availableInstanceExtensions;
	std::vector<const char*> enabledInstanceExtensions;
	VkResult err;

	auto isExtensionAvailable = [&availableInstanceExtensions](const char* extensionName) -> bool
	{
		return std::find_if(availableInstanceExtensions.begin(), availableInstanceExtensions.end(),
			[&extensionName](const VkExtensionProperties& prop) -> bool
		{
			return strcmp(prop.extensionName, extensionName) == 0;
		}) != availableInstanceExtensions.cend();
	};

	// get list of available instance extensions
	uint32_t count;
	if ((err = vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr)) != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to retrieve the instance extension properties : {}", err));

	availableInstanceExtensions.resize(count);
	if ((err = vkEnumerateInstanceExtensionProperties(nullptr, &count, availableInstanceExtensions.data())) != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to retrieve the instance extension properties: {}", err));

	// build list of required extensions
	std::vector<const char*> requiredInstanceExtensions;
	requiredInstanceExtensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
	#if BOOST_OS_WINDOWS
	requiredInstanceExtensions.emplace_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
	#elif BOOST_OS_LINUX || BOOST_OS_BSD
	auto backend = WindowSystem::GetWindowInfo().window_main.backend;
	if(backend == WindowSystem::WindowHandleInfo::Backend::X11)
		requiredInstanceExtensions.emplace_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
	#if HAS_WAYLAND
	else if (backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		requiredInstanceExtensions.emplace_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
	#endif
	#elif BOOST_OS_MACOS
	requiredInstanceExtensions.emplace_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
	#endif
	if (cemuLog_isLoggingEnabled(LogType::VulkanValidation))
		requiredInstanceExtensions.emplace_back(VK_EXT_DEBUG_REPORT_EXTENSION_NAME);

	// make sure all required extensions are supported
	for (const auto& extension : availableInstanceExtensions)
	{
		for (auto it = requiredInstanceExtensions.begin(); it < requiredInstanceExtensions.end(); ++it)
		{
			if (strcmp(*it, extension.extensionName) == 0)
			{
				enabledInstanceExtensions.emplace_back(*it);
				requiredInstanceExtensions.erase(it);
				break;
			}
		}
	}
	if (!requiredInstanceExtensions.empty())
	{
		cemuLog_log(LogType::Force, "The following required Vulkan instance extensions are not supported:");

		std::stringstream ss;
		for (const auto& extension : requiredInstanceExtensions)
			cemuLog_log(LogType::Force, "{}", extension);
		cemuLog_waitForFlush();
		throw std::runtime_error(ss.str());
	}

	// check for optional extensions
	info.instanceExtensions.debug_utils = isExtensionAvailable(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	if (info.instanceExtensions.debug_utils)
		enabledInstanceExtensions.emplace_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	return enabledInstanceExtensions;
}

bool VulkanRenderer::IsDeviceSuitable(VkSurfaceKHR surface, const VkPhysicalDevice& device)
{
	if (!FindQueueFamilies(surface, device).IsComplete())
		return false;

	// check API version (using Vulkan 1.0 way of querying properties)
	VkPhysicalDeviceProperties properties{};
	vkGetPhysicalDeviceProperties(device, &properties);
	uint32 vkVersionMajor = VK_API_VERSION_MAJOR(properties.apiVersion);
	uint32 vkVersionMinor = VK_API_VERSION_MINOR(properties.apiVersion);
	if (vkVersionMajor < 1 || (vkVersionMajor == 1 && vkVersionMinor < 1))
		return false; // minimum required version is Vulkan 1.1

	FeatureControl info;
	if (!CheckDeviceExtensionSupport(device, info))
		return false;

	const auto swapchainSupport = SwapchainInfoVk::QuerySwapchainSupport(surface, device);

	return !swapchainSupport.formats.empty() && !swapchainSupport.presentModes.empty();
}

#if BOOST_OS_WINDOWS
VkSurfaceKHR VulkanRenderer::CreateWinSurface(VkInstance instance, HWND hwindow)
{
	VkWin32SurfaceCreateInfoKHR sci{};
	sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	sci.hwnd = hwindow;
	sci.hinstance = GetModuleHandle(nullptr);

	VkSurfaceKHR result;
	VkResult err;
	if ((err = vkCreateWin32SurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Cannot create a Win32 Vulkan surface: {}", (sint32)err);
		throw std::runtime_error(fmt::format("Cannot create a Win32 Vulkan surface: {}", err));
	}

	return result;
}
#endif

#if BOOST_OS_LINUX || BOOST_OS_BSD
VkSurfaceKHR VulkanRenderer::CreateXlibSurface(VkInstance instance, Display* dpy, Window window)
{
    VkXlibSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
	sci.dpy = dpy;
    sci.window = window;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateXlibSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
		cemuLog_log(LogType::Force, "Cannot create a X11 Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a X11 Vulkan surface: {}", err));
    }

    return result;
}

VkSurfaceKHR VulkanRenderer::CreateXcbSurface(VkInstance instance, xcb_connection_t* connection, xcb_window_t window)
{
    VkXcbSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
    sci.connection = connection;
    sci.window = window;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateXcbSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
        cemuLog_log(LogType::Force, "Cannot create a XCB Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a XCB Vulkan surface: {}", err));
    }

    return result;
}
#ifdef HAS_WAYLAND
VkSurfaceKHR VulkanRenderer::CreateWaylandSurface(VkInstance instance, wl_display* display, wl_surface* surface)
{
    VkWaylandSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
	sci.display = display;
	sci.surface = surface;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateWaylandSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
        cemuLog_log(LogType::Force, "Cannot create a Wayland Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a Wayland Vulkan surface: {}", err));
    }

    return result;
}
#endif // HAS_WAYLAND
#endif // BOOST_OS_LINUX

VkSurfaceKHR VulkanRenderer::CreateFramebufferSurface(VkInstance instance, WindowSystem::WindowHandleInfo& windowInfo)
{
#if BOOST_OS_WINDOWS
	return CreateWinSurface(instance, static_cast<HWND>(windowInfo.surface));
#elif BOOST_OS_LINUX || BOOST_OS_BSD
	if(windowInfo.backend == WindowSystem::WindowHandleInfo::Backend::X11)
		return CreateXlibSurface(instance, static_cast<Display*>(windowInfo.display), reinterpret_cast<Window>(windowInfo.surface));
	#ifdef HAS_WAYLAND
	if(windowInfo.backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		return CreateWaylandSurface(instance, static_cast<wl_display*>(windowInfo.display), static_cast<wl_surface*>(windowInfo.surface));
	#endif
	return {};
#elif BOOST_OS_MACOS
	return CreateCocoaSurface(instance, windowInfo.surface);
#endif
}

void VulkanRenderer::CreateCommandPool()
{
	VkCommandPoolCreateInfo poolInfo{};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.queueFamilyIndex = m_indices.graphicsFamily;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

	VkResult result = vkCreateCommandPool(m_logicalDevice, &poolInfo, nullptr, &m_commandPool);
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to create command pool: {}", result));
}

void VulkanRenderer::CreateCommandBuffers()
{
	auto it = m_cmdBufferFences.begin();
	VkFenceCreateInfo fenceInfo{};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	vkCreateFence(m_logicalDevice, &fenceInfo, nullptr, &*it);

	++it;
	fenceInfo.flags = 0;
	for (; it != m_cmdBufferFences.end(); ++it)
	{
		vkCreateFence(m_logicalDevice, &fenceInfo, nullptr, &*it);
	}

	VkCommandBufferAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocInfo.commandPool = m_commandPool;
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandBufferCount = (uint32_t)m_commandBuffers.size();

	const VkResult result = vkAllocateCommandBuffers(m_logicalDevice, &allocInfo, m_commandBuffers.data());
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to allocate command buffers: {}", result);
		throw std::runtime_error(fmt::format("Failed to allocate command buffers: {}", result));
	}

	for (auto& semItr : m_commandBufferSemaphores)
	{
		VkSemaphoreCreateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		if (vkCreateSemaphore(m_logicalDevice, &info, nullptr, &semItr) != VK_SUCCESS)
			UnrecoverableError("Failed to create semaphore for command buffer");
	}
}

bool VulkanRenderer::IsSwapchainInfoValid(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return true;
	auto& chainInfo = GetChainInfoPtr(mainWindow);
	return chainInfo && chainInfo->IsValid();
}

struct VulkanRenderer::DecoupledPresentState
{
	static constexpr int kRingSize = 3;
	static constexpr int kPresentInFlight = 3;

	struct Slot
	{
		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkFramebuffer framebuffer = VK_NULL_HANDLE;
		VkExtent2D extent{};
		bool hasDefinedImage = false;
	};

	VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
	VkRenderPass renderPass = VK_NULL_HANDLE;
	Slot slots[kRingSize]{};

	std::mutex stateMutex;
	std::condition_variable stateCv;
	int drawingSlot = -1;
	int latestSlot = -1;
	int presentingSlot = -1;
	uint64_t publishedSeq = 0;
	uint64_t presentedSeq = 0;
	bool stopRequested = false;
	bool nullPresent = false;

	VkCommandPool presentCmdPool = VK_NULL_HANDLE;
	VkCommandBuffer presentCmdBufs[kPresentInFlight]{};
	VkFence presentFences[kPresentInFlight]{};
	int presentIdx = 0;
	std::thread presentThread;

	void DestroySlot(VkDevice device, Slot& s)
	{
		if (s.framebuffer != VK_NULL_HANDLE)
		{
			vkDestroyFramebuffer(device, s.framebuffer, nullptr);
			s.framebuffer = VK_NULL_HANDLE;
		}
		if (s.view != VK_NULL_HANDLE)
		{
			vkDestroyImageView(device, s.view, nullptr);
			s.view = VK_NULL_HANDLE;
		}
		if (s.image != VK_NULL_HANDLE)
		{
			vkDestroyImage(device, s.image, nullptr);
			s.image = VK_NULL_HANDLE;
		}
		if (s.memory != VK_NULL_HANDLE)
		{
			vkFreeMemory(device, s.memory, nullptr);
			s.memory = VK_NULL_HANDLE;
		}
		s.extent = { 0, 0 };
		s.hasDefinedImage = false;
	}

	bool CreateSlot(VulkanRenderer& renderer, Slot& s, VkExtent2D ext)
	{
		VkDevice device = renderer.GetLogicalDevice();
		DestroySlot(device, s);
		if (ext.width == 0 || ext.height == 0)
			return false;

		VkImageCreateInfo imgInfo{};
		imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imgInfo.imageType = VK_IMAGE_TYPE_2D;
		imgInfo.format = format;
		imgInfo.extent = { ext.width, ext.height, 1 };
		imgInfo.mipLevels = 1;
		imgInfo.arrayLayers = 1;
		imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (vkCreateImage(device, &imgInfo, nullptr, &s.image) != VK_SUCCESS)
			return false;

		VkMemoryRequirements memReq{};
		vkGetImageMemoryRequirements(device, s.image, &memReq);
		uint32 memIndex = 0;
		if (!renderer.memoryManager->FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex))
		{
			DestroySlot(device, s);
			return false;
		}

		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memReq.size;
		allocInfo.memoryTypeIndex = memIndex;
		if (vkAllocateMemory(device, &allocInfo, nullptr, &s.memory) != VK_SUCCESS)
		{
			DestroySlot(device, s);
			return false;
		}
		if (vkBindImageMemory(device, s.image, s.memory, 0) != VK_SUCCESS)
		{
			DestroySlot(device, s);
			return false;
		}

		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = s.image;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = format;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		viewInfo.subresourceRange.baseMipLevel = 0;
		viewInfo.subresourceRange.levelCount = 1;
		viewInfo.subresourceRange.baseArrayLayer = 0;
		viewInfo.subresourceRange.layerCount = 1;
		if (vkCreateImageView(device, &viewInfo, nullptr, &s.view) != VK_SUCCESS)
		{
			DestroySlot(device, s);
			return false;
		}

		VkFramebufferCreateInfo fbInfo{};
		fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbInfo.renderPass = renderPass;
		fbInfo.attachmentCount = 1;
		fbInfo.pAttachments = &s.view;
		fbInfo.width = ext.width;
		fbInfo.height = ext.height;
		fbInfo.layers = 1;
		if (vkCreateFramebuffer(device, &fbInfo, nullptr, &s.framebuffer) != VK_SUCCESS)
		{
			DestroySlot(device, s);
			return false;
		}

		s.extent = ext;
		s.hasDefinedImage = false;
		return true;
	}
};

bool VulkanRenderer::ShouldUseDecoupledPresent() const
{
	if (!m_mainSwapchainInfo || !m_mainSwapchainInfo->IsValid())
		return false;
	if (const char* env = std::getenv("CEMU_VK_PRESENT_THREAD"); env && env[0])
		return env[0] != '0';
	return Rollback::IsEnabled();
}

void VulkanRenderer::InitDecoupledPresent()
{
	if (!ShouldUseDecoupledPresent())
		return;

	auto state = std::make_unique<DecoupledPresentState>();
	state->format = m_mainSwapchainInfo->m_surfaceFormat.format;
	if (const char* np = std::getenv("CEMU_VK_NULL_PRESENT"); np && np[0] && np[0] != '0')
		state->nullPresent = true;

	VkAttachmentDescription colorAttachment{};
	colorAttachment.format = state->format;
	colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
	colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	colorAttachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

	VkAttachmentReference colorRef{};
	colorRef.attachment = 0;
	colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorRef;

	// Ensure any prior PresentThread copy/blit reading this slot completes before LatteThread overwrites it
	VkSubpassDependency depIn{};
	depIn.srcSubpass = VK_SUBPASS_EXTERNAL;
	depIn.dstSubpass = 0;
	depIn.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	depIn.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	depIn.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	depIn.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkSubpassDependency depOut{};
	depOut.srcSubpass = 0;
	depOut.dstSubpass = VK_SUBPASS_EXTERNAL;
	depOut.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	depOut.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	depOut.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	depOut.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkSubpassDependency deps[2] = { depIn, depOut };

	VkRenderPassCreateInfo rpInfo{};
	rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpInfo.attachmentCount = 1;
	rpInfo.pAttachments = &colorAttachment;
	rpInfo.subpassCount = 1;
	rpInfo.pSubpasses = &subpass;
	rpInfo.dependencyCount = 2;
	rpInfo.pDependencies = deps;
	if (vkCreateRenderPass(m_logicalDevice, &rpInfo, nullptr, &state->renderPass) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "[Vulkan] Failed to create offscreen present renderpass; falling back to direct present");
		return;
	}

	const VkExtent2D initExt = m_mainSwapchainInfo->getExtent();
	for (int i = 0; i < DecoupledPresentState::kRingSize; ++i)
	{
		if (!state->CreateSlot(*this, state->slots[i], initExt))
		{
			for (int j = 0; j < DecoupledPresentState::kRingSize; ++j)
				state->DestroySlot(m_logicalDevice, state->slots[j]);
			vkDestroyRenderPass(m_logicalDevice, state->renderPass, nullptr);
			cemuLog_log(LogType::Force, "[Vulkan] Failed to create offscreen present ring slots; falling back to direct present");
			return;
		}
	}

	VkCommandPoolCreateInfo poolInfo{};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.queueFamilyIndex = m_indices.graphicsFamily;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	if (vkCreateCommandPool(m_logicalDevice, &poolInfo, nullptr, &state->presentCmdPool) != VK_SUCCESS)
	{
		for (int j = 0; j < DecoupledPresentState::kRingSize; ++j)
			state->DestroySlot(m_logicalDevice, state->slots[j]);
		vkDestroyRenderPass(m_logicalDevice, state->renderPass, nullptr);
		return;
	}

	VkCommandBufferAllocateInfo cbInfo{};
	cbInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	cbInfo.commandPool = state->presentCmdPool;
	cbInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cbInfo.commandBufferCount = DecoupledPresentState::kPresentInFlight;
	if (vkAllocateCommandBuffers(m_logicalDevice, &cbInfo, state->presentCmdBufs) != VK_SUCCESS)
	{
		vkDestroyCommandPool(m_logicalDevice, state->presentCmdPool, nullptr);
		for (int j = 0; j < DecoupledPresentState::kRingSize; ++j)
			state->DestroySlot(m_logicalDevice, state->slots[j]);
		vkDestroyRenderPass(m_logicalDevice, state->renderPass, nullptr);
		return;
	}

	VkFenceCreateInfo fenceInfo{};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	for (int i = 0; i < DecoupledPresentState::kPresentInFlight; ++i)
	{
		if (vkCreateFence(m_logicalDevice, &fenceInfo, nullptr, &state->presentFences[i]) != VK_SUCCESS)
			UnrecoverableError("Failed to create decoupled present fence");
	}

	m_mainDecoupledPresent = std::move(state);
	m_mainDecoupledPresent->presentThread = std::thread(&VulkanRenderer::DecoupledPresentThreadFunc, this);
	cemuLog_log(LogType::Force, "[Vulkan] Decoupled {}-slot offscreen present ring + Present thread enabled ({}x{}, nullPresent={})",
		DecoupledPresentState::kRingSize, initExt.width, initExt.height, m_mainDecoupledPresent->nullPresent ? "on" : "off");
}

void VulkanRenderer::ShutdownDecoupledPresent()
{
	if (!m_mainDecoupledPresent)
		return;

	auto& st = *m_mainDecoupledPresent;
	{
		std::lock_guard<std::mutex> lock(st.stateMutex);
		st.stopRequested = true;
	}
	st.stateCv.notify_all();
	if (st.presentThread.joinable())
		st.presentThread.join();

	// Take ownership after presentThread has exited so m_mainDecoupledPresent is
	// always cleared even if subsequent Vulkan teardown throws.
	auto ownedState = std::move(m_mainDecoupledPresent);

	if (m_logicalDevice != VK_NULL_HANDLE)
	{
		WaitDeviceIdle();
		for (int i = 0; i < DecoupledPresentState::kPresentInFlight; ++i)
		{
			if (st.presentFences[i] != VK_NULL_HANDLE)
			{
				vkDestroyFence(m_logicalDevice, st.presentFences[i], nullptr);
				st.presentFences[i] = VK_NULL_HANDLE;
			}
		}
		if (st.presentCmdPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(m_logicalDevice, st.presentCmdPool, nullptr);
			st.presentCmdPool = VK_NULL_HANDLE;
		}
		for (int i = 0; i < DecoupledPresentState::kRingSize; ++i)
			st.DestroySlot(m_logicalDevice, st.slots[i]);
		if (st.renderPass != VK_NULL_HANDLE)
		{
			vkDestroyRenderPass(m_logicalDevice, st.renderPass, nullptr);
			st.renderPass = VK_NULL_HANDLE;
		}
	}
}

bool VulkanRenderer::AcquireOffscreenSlot()
{
	auto& st = *m_mainDecoupledPresent;
	if (st.drawingSlot != -1)
		return true;

	int width = 0, height = 0;
	WindowSystem::GetWindowPhysSize(width, height);
	VkExtent2D desiredExt = st.slots[0].extent;
	if (width > 0 && height > 0)
		desiredExt = { (uint32)width, (uint32)height };

	if (desiredExt.width != st.slots[0].extent.width || desiredExt.height != st.slots[0].extent.height)
	{
		// Window resized: drain in-flight work cleanly and resize all 3 offscreen slots
		SubmitCommandBuffer();
		{
			std::unique_lock<std::mutex> lock(st.stateMutex);
			st.latestSlot = -1;
			st.stateCv.wait(lock, [&] { return st.presentingSlot == -1 || st.stopRequested; });
			WaitDeviceIdle();
			for (int i = 0; i < DecoupledPresentState::kRingSize; ++i)
				st.CreateSlot(*this, st.slots[i], desiredExt);
			st.drawingSlot = 0;
		}
		return st.slots[0].image != VK_NULL_HANDLE;
	}

	std::lock_guard<std::mutex> lock(st.stateMutex);
	for (int i = 0; i < DecoupledPresentState::kRingSize; ++i)
	{
		if (i != st.latestSlot && i != st.presentingSlot)
		{
			st.drawingSlot = i;
			st.slots[i].hasDefinedImage = false;
			return true;
		}
	}
	return false;
}

void VulkanRenderer::PublishOffscreenSlot()
{
	auto& st = *m_mainDecoupledPresent;
	if (!AcquireOffscreenSlot())
		return;

	auto& slot = st.slots[st.drawingSlot];
	if (!slot.hasDefinedImage)
	{
		VkClearColorValue clearColor{ 0, 0, 0, 0 };
		ClearColorImageRaw(slot.image, 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		slot.hasDefinedImage = true;
	}

	const size_t currentFrameCmdBufferID = GetCurrentCommandBufferId();
	SubmitCommandBuffer();

	// Bound LatteThread to <= 1 frame of GPU work ahead (pure GPU render time, never WSI VBlank)
	WaitCommandBufferFinished(m_commandBufferIDOfPrevFrame);
	m_commandBufferIDOfPrevFrame = currentFrameCmdBufferID;

	{
		std::lock_guard<std::mutex> lock(st.stateMutex);
		slot.hasDefinedImage = false;
		st.latestSlot = st.drawingSlot;
		st.drawingSlot = -1;
		++st.publishedSeq;
	}
	st.stateCv.notify_one();
}

bool VulkanRenderer::UpdatePresentSwapchain()
{
	auto& chainInfo = *m_mainSwapchainInfo;
	int width = 0, height = 0;
	WindowSystem::GetWindowPhysSize(width, height);
	if (width <= 0 || height <= 0)
		return false;

	bool stateChanged = chainInfo.m_shouldRecreate;
	const auto configValue = (SwapchainInfoVk::VSync)GetConfig().vsync.GetValue();
	if (chainInfo.m_vsyncState != configValue)
		stateChanged = true;

	const auto extent = chainInfo.getExtent();
	if ((uint32)width != extent.width || (uint32)height != extent.height)
		stateChanged = true;

	if (stateChanged)
	{
		try
		{
			WaitDeviceIdle();
			chainInfo.swapchainImageIndex = (uint32)-1;
			chainInfo.Cleanup();
			chainInfo.m_desiredExtent = { width, height };
			chainInfo.Create();
		}
		catch (const std::exception&)
		{
			return false;
		}
		chainInfo.m_shouldRecreate = false;
		chainInfo.m_vsyncState = configValue;
	}
	return chainInfo.IsValid();
}

void VulkanRenderer::DecoupledPresentThreadFunc()
{
	SetThreadName("vkPresentThread");
	auto& st = *m_mainDecoupledPresent;

	auto stopOnFatalError = [&]() noexcept {
		try
		{
			std::lock_guard<std::mutex> lock(st.stateMutex);
			st.presentingSlot = -1;
			st.stopRequested = true;
			st.stateCv.notify_all();
		}
		catch (...)
		{
		}
	};

	try
	{
		DecoupledPresentThreadLoop();
	}
	catch (const std::exception& ex)
	{
		m_deviceLost.store(true, std::memory_order_release);
		try
		{
			cemuLog_log(LogType::Force, "[Vulkan] Decoupled present thread caught exception ({}); stopping present thread", ex.what());
		}
		catch (...)
		{
		}
		stopOnFatalError();
	}
	catch (...)
	{
		m_deviceLost.store(true, std::memory_order_release);
		try
		{
			cemuLog_log(LogType::Force, "[Vulkan] Decoupled present thread caught unknown exception; stopping present thread");
		}
		catch (...)
		{
		}
		stopOnFatalError();
	}
}

void VulkanRenderer::DecoupledPresentThreadLoop()
{
	auto& st = *m_mainDecoupledPresent;

	while (true)
	{
		VkImage srcImage = VK_NULL_HANDLE;
		VkExtent2D srcExtent{};
		{
			std::unique_lock<std::mutex> lock(st.stateMutex);
			st.stateCv.wait(lock, [&] { return st.stopRequested || st.latestSlot != -1; });
			if (st.stopRequested)
				break;
			st.presentingSlot = st.latestSlot;
			st.latestSlot = -1;
			st.presentedSeq = st.publishedSeq;
			srcImage = st.slots[st.presentingSlot].image;
			srcExtent = st.slots[st.presentingSlot].extent;
		}

		auto releaseSlot = [&] {
			std::lock_guard<std::mutex> lock(st.stateMutex);
			st.presentingSlot = -1;
			st.stateCv.notify_all();
		};

		if (st.nullPresent || srcImage == VK_NULL_HANDLE || !m_mainSwapchainInfo)
		{
			releaseSlot();
			continue;
		}

		if (!UpdatePresentSwapchain())
		{
			releaseSlot();
			continue;
		}

		auto& chainInfo = *m_mainSwapchainInfo;
		bool acquired = false;
		try
		{
			acquired = chainInfo.AcquireImage();
		}
		catch (const std::exception& ex)
		{
			static std::atomic<uint64> s_lastAcquireErrLogNs{0};
			const uint64 nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			uint64 prevNs = s_lastAcquireErrLogNs.load(std::memory_order_relaxed);
			if ((prevNs == 0 || (nowNs >= prevNs && nowNs - prevNs >= 2'000'000'000ULL)) &&
				s_lastAcquireErrLogNs.compare_exchange_strong(prevNs, nowNs, std::memory_order_relaxed))
			{
				cemuLog_log(LogType::Force, "[Vulkan] DecoupledPresent AcquireImage failed ({}); marking swapchain for recreate", ex.what());
			}
			chainInfo.m_shouldRecreate = true;
			releaseSlot();
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
			continue;
		}
		if (!acquired)
		{
			releaseSlot();
			continue;
		}

		const uint32 swapIdx = chainInfo.swapchainImageIndex;
		const VkImage dstImage = chainInfo.m_swapchainImages[swapIdx];
		const VkExtent2D dstExtent = chainInfo.getExtent();

		const int pIdx = st.presentIdx;
		VkFence fence = st.presentFences[pIdx];
		VkResult waitRes = vkWaitForFences(m_logicalDevice, 1, &fence, VK_TRUE, UINT64_MAX);
		if (waitRes != VK_SUCCESS)
		{
			if (waitRes == VK_ERROR_DEVICE_LOST)
				m_deviceLost.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Vulkan] Decoupled present vkWaitForFences failed ({}); stopping present thread", (sint32)waitRes);
			releaseSlot();
			break;
		}
		vkResetFences(m_logicalDevice, 1, &fence);

		VkCommandBuffer cmd = st.presentCmdBufs[pIdx];
		vkResetCommandBuffer(cmd, 0);
		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(cmd, &beginInfo);

		VkImageMemoryBarrier preBarriers[2]{};
		preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		preBarriers[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		preBarriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		preBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		preBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		preBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		preBarriers[0].image = srcImage;
		preBarriers[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		preBarriers[1].srcAccessMask = 0;
		preBarriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		preBarriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		preBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		preBarriers[1].image = dstImage;
		preBarriers[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		vkCmdPipelineBarrier(cmd,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 2, preBarriers);

		if (srcExtent.width == dstExtent.width && srcExtent.height == dstExtent.height)
		{
			VkImageCopy copyRegion{};
			copyRegion.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			copyRegion.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			copyRegion.extent = { dstExtent.width, dstExtent.height, 1 };
			vkCmdCopyImage(cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
		}
		else
		{
			VkImageBlit blitRegion{};
			blitRegion.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			blitRegion.srcOffsets[1] = { (sint32)srcExtent.width, (sint32)srcExtent.height, 1 };
			blitRegion.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			blitRegion.dstOffsets[1] = { (sint32)dstExtent.width, (sint32)dstExtent.height, 1 };
			vkCmdBlitImage(cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blitRegion, VK_FILTER_LINEAR);
		}

		VkImageMemoryBarrier postBarrier{};
		postBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		postBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		postBarrier.dstAccessMask = 0;
		postBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		postBarrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		postBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		postBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		postBarrier.image = dstImage;
		postBarrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		vkCmdPipelineBarrier(cmd,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
			0, 0, nullptr, 0, nullptr, 1, &postBarrier);

		vkEndCommandBuffer(cmd);

		VkSemaphore acquireSem = chainInfo.ConsumeAcquireSemaphore();
		VkSemaphore presentSem = chainInfo.m_presentSemaphores[swapIdx];
		const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;

		VkSubmitInfo submitInfo{};
		submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &cmd;
		if (acquireSem != VK_NULL_HANDLE)
		{
			submitInfo.waitSemaphoreCount = 1;
			submitInfo.pWaitSemaphores = &acquireSem;
			submitInfo.pWaitDstStageMask = &waitStage;
		}
		submitInfo.signalSemaphoreCount = 1;
		submitInfo.pSignalSemaphores = &presentSem;

		VkPresentIdKHR presentId{};
		VkPresentInfoKHR presentInfo{};
		presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		presentInfo.swapchainCount = 1;
		presentInfo.pSwapchains = &chainInfo.m_swapchain;
		presentInfo.pImageIndices = &swapIdx;
		presentInfo.waitSemaphoreCount = 1;
		presentInfo.pWaitSemaphores = &presentSem;

		// Any blocking vkWaitForPresentKHR happens outside m_queueSubmitMutex so LatteThread is never stalled
		if (m_featureControl.deviceExtensions.present_wait && chainInfo.m_maxQueued > 0)
		{
			presentId.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
			presentId.swapchainCount = 1;
			presentId.pPresentIds = &chainInfo.m_presentId;
			presentInfo.pNext = &presentId;

			if (chainInfo.m_queueDepth >= chainInfo.m_maxQueued)
			{
				uint64 waitFrameId = chainInfo.m_presentId - chainInfo.m_queueDepth;
				vkWaitForPresentKHR(m_logicalDevice, chainInfo.m_swapchain, waitFrameId, 40'000'000);
				chainInfo.m_queueDepth--;
			}
		}

		VkResult submitRes = VK_SUCCESS;
		VkResult presentRes = VK_SUCCESS;
		{
			std::lock_guard<std::mutex> queueLock(m_queueSubmitMutex);
			submitRes = vkQueueSubmit(m_graphicsQueue, 1, &submitInfo, fence);
			if (submitRes == VK_SUCCESS)
				presentRes = vkQueuePresentKHR(m_presentQueue, &presentInfo);
		}

		if (submitRes != VK_SUCCESS)
		{
			if (submitRes == VK_ERROR_DEVICE_LOST)
				m_deviceLost.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Vulkan] Decoupled present vkQueueSubmit failed ({}); stopping present thread", (sint32)submitRes);
			releaseSlot();
			break;
		}
		if (presentRes == VK_ERROR_DEVICE_LOST)
		{
			m_deviceLost.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Vulkan] Decoupled present vkQueuePresentKHR returned VK_ERROR_DEVICE_LOST; stopping present thread");
			releaseSlot();
			break;
		}

		if (presentRes == VK_ERROR_OUT_OF_DATE_KHR || presentRes == VK_SUBOPTIMAL_KHR)
			chainInfo.m_shouldRecreate = true;
		if (presentRes >= 0)
		{
			chainInfo.m_queueDepth++;
			chainInfo.m_presentId++;
		}
		chainInfo.swapchainImageIndex = (uint32)-1;
		st.presentIdx = (pIdx + 1) % DecoupledPresentState::kPresentInFlight;

		releaseSlot();
	}
}

VkRenderPass VulkanRenderer::GetRenderTargetRenderPass(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return m_mainDecoupledPresent->renderPass;
	return GetChainInfo(mainWindow).m_swapchainRenderPass;
}

VkFramebuffer VulkanRenderer::GetRenderTargetFramebuffer(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return m_mainDecoupledPresent->slots[m_mainDecoupledPresent->drawingSlot].framebuffer;
	auto& chainInfo = GetChainInfo(mainWindow);
	return chainInfo.m_swapchainFramebuffers[chainInfo.swapchainImageIndex];
}

VkImage VulkanRenderer::GetRenderTargetImage(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return m_mainDecoupledPresent->slots[m_mainDecoupledPresent->drawingSlot].image;
	auto& chainInfo = GetChainInfo(mainWindow);
	return chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex];
}

VkExtent2D VulkanRenderer::GetRenderTargetExtent(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return m_mainDecoupledPresent->slots[m_mainDecoupledPresent->drawingSlot].extent;
	return GetChainInfo(mainWindow).getExtent();
}

bool VulkanRenderer::HasDefinedRenderTargetImage(bool mainWindow) const
{
	if (mainWindow && m_mainDecoupledPresent)
		return m_mainDecoupledPresent->slots[m_mainDecoupledPresent->drawingSlot].hasDefinedImage;
	return GetChainInfo(mainWindow).hasDefinedSwapchainImage;
}

void VulkanRenderer::SetHasDefinedRenderTargetImage(bool mainWindow, bool defined)
{
	if (mainWindow && m_mainDecoupledPresent)
		m_mainDecoupledPresent->slots[m_mainDecoupledPresent->drawingSlot].hasDefinedImage = defined;
	else
		GetChainInfo(mainWindow).hasDefinedSwapchainImage = defined;
}


void VulkanRenderer::CreateNullTexture(NullTexture& nullTex, VkImageType imageType)
{
	// these are used when the game requests NULL ptr textures
	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	if (imageType == VK_IMAGE_TYPE_1D)
	{
		imageInfo.extent.width = 4;
		imageInfo.extent.height = 1;
	}
	else if (imageType == VK_IMAGE_TYPE_2D)
	{
		imageInfo.extent.width = 4;
		imageInfo.extent.height = 1;
	}
	else
	{
		cemu_assert(false);
	}
	imageInfo.mipLevels = 1;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.extent.depth = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.imageType = imageType;
	imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &nullTex.image) != VK_SUCCESS)
		UnrecoverableError("Failed to create nullTex image");
	nullTex.allocation = memoryManager->imageMemoryAllocate(nullTex.image);

	VkClearColorValue clrColor{};
	ClearColorImageRaw(nullTex.image, 0, 0, clrColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
	// texture view
	VkImageViewCreateInfo viewInfo{};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = nullTex.image;
	if (imageType == VK_IMAGE_TYPE_1D)
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_1D;
	else if (imageType == VK_IMAGE_TYPE_2D)
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	else
	{
		cemu_assert(false);
	}
	viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewInfo.subresourceRange.baseMipLevel = 0;
	viewInfo.subresourceRange.levelCount = 1;
	viewInfo.subresourceRange.baseArrayLayer = 0;
	viewInfo.subresourceRange.layerCount = 1;
	if (vkCreateImageView(m_logicalDevice, &viewInfo, nullptr, &nullTex.view) != VK_SUCCESS)
		UnrecoverableError("Failed to create nullTex image view");
	// sampler
	VkSamplerCreateInfo samplerInfo{};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.mipLodBias = 0.0f;
	samplerInfo.compareOp = VK_COMPARE_OP_NEVER;
	samplerInfo.minLod = 0.0f;
	samplerInfo.maxLod = 0.0f;
	samplerInfo.maxAnisotropy = 1.0;
	samplerInfo.anisotropyEnable = VK_FALSE;
	samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
	vkCreateSampler(m_logicalDevice, &samplerInfo, nullptr, &nullTex.sampler);
}

void VulkanRenderer::CreateNullObjects()
{
	CreateNullTexture(nullTexture1D, VK_IMAGE_TYPE_1D);
	CreateNullTexture(nullTexture2D, VK_IMAGE_TYPE_2D);
}

void VulkanRenderer::DeleteNullTexture(NullTexture& nullTex)
{
	if (m_logicalDevice != VK_NULL_HANDLE)
	{
		if (nullTex.sampler != VK_NULL_HANDLE)
			vkDestroySampler(m_logicalDevice, nullTex.sampler, nullptr);
		if (nullTex.view != VK_NULL_HANDLE)
			vkDestroyImageView(m_logicalDevice, nullTex.view, nullptr);
		if (nullTex.image != VK_NULL_HANDLE)
			vkDestroyImage(m_logicalDevice, nullTex.image, nullptr);
	}
	nullTex.sampler = VK_NULL_HANDLE;
	nullTex.view = VK_NULL_HANDLE;
	nullTex.image = VK_NULL_HANDLE;
	if (nullTex.allocation && memoryManager)
		memoryManager->imageMemoryFree(nullTex.allocation);
	nullTex.allocation = nullptr;
}

void VulkanRenderer::DeleteNullObjects()
{
	DeleteNullTexture(nullTexture1D);
	DeleteNullTexture(nullTexture2D);
}

void VulkanRenderer::ImguiInit()
{
	VkRenderPass prevRenderPass = m_imguiRenderPass;

	VkAttachmentDescription colorAttachment = {};
	colorAttachment.format = m_mainDecoupledPresent ? m_mainDecoupledPresent->format : m_mainSwapchainInfo->m_surfaceFormat.format;
	colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
	colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	const VkImageLayout imguiLayout = m_mainDecoupledPresent ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	colorAttachment.initialLayout = imguiLayout;
	colorAttachment.finalLayout = imguiLayout;

	VkAttachmentReference colorAttachmentRef = {};
	colorAttachmentRef.attachment = 0;
	colorAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorAttachmentRef;

	VkRenderPassCreateInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.attachmentCount = 1;
	renderPassInfo.pAttachments = &colorAttachment;
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;
	const auto result = vkCreateRenderPass(m_logicalDevice, &renderPassInfo, nullptr, &m_imguiRenderPass);
	if (result != VK_SUCCESS)
		throw VkException(result, "can't create imgui renderpass");

	ImGui_ImplVulkan_InitInfo info{};
	info.Instance = m_instance;
	info.PhysicalDevice = m_physicalDevice;
	info.Device = m_logicalDevice;
	info.QueueFamily = m_indices.presentFamily;
	info.Queue = m_presentQueue;
	info.PipelineCache = m_pipeline_cache;
	info.DescriptorPool = m_descriptorPool;
	info.MinImageCount = m_mainDecoupledPresent ? DecoupledPresentState::kRingSize : m_mainSwapchainInfo->m_swapchainImages.size();
	info.ImageCount = info.MinImageCount;

	ImGui_ImplVulkan_Init(&info, m_imguiRenderPass);

	if (prevRenderPass != VK_NULL_HANDLE)
		vkDestroyRenderPass(GetLogicalDevice(), prevRenderPass, nullptr);
}

void VulkanRenderer::Initialize()
{
	Renderer::Initialize();
	InitFirstCommandBuffer();
	CreatePipelineCache();
	InitDecoupledPresent();
	ImguiInit();
	CreateNullObjects();
}

void VulkanRenderer::Shutdown()
{
	try
	{
		ShutdownDecoupledPresent();
	}
	catch (const std::exception& ex)
	{
		cemuLog_log(LogType::Force, "VulkanRenderer::Shutdown: ignoring ShutdownDecoupledPresent error during shutdown: {}", ex.what());
	}
	catch (...)
	{
		cemuLog_log(LogType::Force, "VulkanRenderer::Shutdown: ignoring unknown ShutdownDecoupledPresent error during shutdown");
	}

	if (m_logicalDevice != VK_NULL_HANDLE)
	{
		if (m_state.currentCommandBuffer != VK_NULL_HANDLE &&
			m_cmdBufferRecording &&
			!m_deviceLost.load(std::memory_order_acquire))
		{
			try
			{
				SubmitCommandBuffer();
				WaitDeviceIdle();
			}
			catch (const std::exception& ex)
			{
				m_deviceLost.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force, "VulkanRenderer::Shutdown: ignoring Vulkan submit/wait error during shutdown: {}", ex.what());
				WaitDeviceIdle();
			}
			catch (...)
			{
				m_deviceLost.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force, "VulkanRenderer::Shutdown: ignoring unknown Vulkan submit/wait error during shutdown");
				WaitDeviceIdle();
			}
		}
		else
		{
			WaitDeviceIdle();
		}
	}
	// stop compilation threads
	RendererShaderVk::Shutdown();
	PipelineCompiler::CompileThreadPool_Stop();

	if (m_logicalDevice != VK_NULL_HANDLE)
		DeleteFontTextures();
	Renderer::Shutdown();
	if (m_logicalDevice != VK_NULL_HANDLE && m_imguiRenderPass != VK_NULL_HANDLE)
	{
		vkDestroyRenderPass(m_logicalDevice, m_imguiRenderPass, nullptr);
		m_imguiRenderPass = VK_NULL_HANDLE;
	}
	RendererShaderVk::Shutdown();
}

void VulkanRenderer::UnrecoverableError(const char* errMsg) const
{
	cemuLog_log(LogType::Force, "Unrecoverable error in Vulkan renderer");
	cemuLog_log(LogType::Force, "Msg: {}", errMsg);
	throw std::runtime_error(errMsg);
}

struct VulkanRequestedFormat_t
{
	VkFormat fmt;
	const char* name;
	bool isDepth;
	bool mustSupportAttachment;
	bool mustSupportBlending;
};

#define reqColorFormat(__name, __reqAttachment, __reqBlend) {__name, ""#__name, false, __reqAttachment, __reqBlend}
#define reqDepthFormat(__name) {__name, ""#__name, true, true, false}

VulkanRequestedFormat_t requestedFormatList[] =
{
	reqDepthFormat(VK_FORMAT_D32_SFLOAT_S8_UINT),
	reqDepthFormat(VK_FORMAT_D24_UNORM_S8_UINT),
	reqDepthFormat(VK_FORMAT_D32_SFLOAT),
	reqDepthFormat(VK_FORMAT_D16_UNORM),
	reqColorFormat(VK_FORMAT_R32G32B32A32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32G32B32A32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16B16A16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SRGB, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_UINT, true, false),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SINT, true, false),
	reqColorFormat(VK_FORMAT_R4G4B4A4_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_R32G32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32G32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16G16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R8G8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R4G4_UNORM_PACK8, true, true),
	reqColorFormat(VK_FORMAT_R32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R5G6B5_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_R5G5B5A1_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_B10G11R11_UFLOAT_PACK32, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_BC1_RGBA_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC2_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC2_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC3_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC3_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC4_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC4_SNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC5_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC5_SNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_A2B10G10R10_UNORM_PACK32, true, true),
	reqColorFormat(VK_FORMAT_R32_SFLOAT, true, true)
};

void VulkanRenderer::QueryMemoryInfo()
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memProperties);
	cemuLog_log(LogType::Force, "Vulkan device memory info:");
	for (uint32 i = 0; i < memProperties.memoryHeapCount; i++)
	{
		cemuLog_log(LogType::Force, "Heap {} - Size {}MB Flags 0x{:08x}", i, (sint32)(memProperties.memoryHeaps[i].size / 1024ll / 1024ll), (uint32)memProperties.memoryHeaps[i].flags);
	}
	for (uint32 i = 0; i < memProperties.memoryTypeCount; i++)
	{
		cemuLog_log(LogType::Force, "Memory {} - HeapIndex {} Flags 0x{:08x}", i, (sint32)memProperties.memoryTypes[i].heapIndex, (uint32)memProperties.memoryTypes[i].propertyFlags);
	}
}

void VulkanRenderer::QueryAvailableFormats()
{
	VkFormatProperties fmtProp{};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_D24_UNORM_S8_UINT, &fmtProp);
	// D24S8
	if (VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			fmtProp.optimalTilingFeatures,
			VulkanFormatFeatures::kRequiredDepthStencilAttachmentFeatures))
	{
		m_supportedFormatInfo.fmt_d24_unorm_s8_uint = true;
	}
	// R4G4
	fmtProp = {};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R4G4_UNORM_PACK8, &fmtProp);
	if (VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			fmtProp.optimalTilingFeatures,
			VulkanFormatFeatures::kRequiredSampledOnlyFeatures))
	{
		m_supportedFormatInfo.fmt_r4g4_unorm_pack = true;
	}
	// R5G6B5
	fmtProp = {};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R5G6B5_UNORM_PACK16, &fmtProp);
	if (VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			fmtProp.optimalTilingFeatures,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures))
	{
		m_supportedFormatInfo.fmt_r5g6b5_unorm_pack = true;
	}
	// R4G4B4A4
	fmtProp = {};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R4G4B4A4_UNORM_PACK16, &fmtProp);
	if (VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			fmtProp.optimalTilingFeatures,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures))
	{
		m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack = true;
	}
	// A1R5G5B5
	fmtProp = {};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_A1R5G5B5_UNORM_PACK16, &fmtProp);
	if (VulkanFormatFeatures::HasRequiredOptimalTilingFeatures(
			fmtProp.optimalTilingFeatures,
			VulkanFormatFeatures::kRequiredColorAttachmentFeatures))
	{
		m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack = true;
	}
	// print info about unsupported formats to log
	for (auto& it : requestedFormatList)
	{
		fmtProp = {};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, it.fmt, &fmtProp);
		VkFormatFeatureFlags requestedBits = 0;
		if (it.mustSupportAttachment)
		{
			if (it.isDepth)
				requestedBits |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
			else
				requestedBits |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
			if (!it.isDepth && it.mustSupportBlending)
				requestedBits |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
		}
		requestedBits |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		requestedBits |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

		if (fmtProp.optimalTilingFeatures == 0)
		{
			cemuLog_log(LogType::Force, "{} not supported", it.name);
		}
		else if ((fmtProp.optimalTilingFeatures & requestedBits) != requestedBits)
		{
			//std::string missingStr;
			//missingStr.assign(fmt::format("{} missing features:", it.name));
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !it.isDepth && it.mustSupportAttachment)
			//	missingStr.append(" COLOR_ATTACHMENT");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) && !it.isDepth && it.mustSupportBlending)
			//	missingStr.append(" COLOR_ATTACHMENT_BLEND");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) && it.isDepth && it.mustSupportAttachment)
			//	missingStr.append(" DEPTH_ATTACHMENT");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
			//	missingStr.append(" TRANSFER_DST");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
			//	missingStr.append(" SAMPLED_IMAGE");
			//cemuLog_log(LogType::Force, "{}", missingStr.c_str());
		}
	}
}

bool VulkanRenderer::ImguiBegin(bool mainWindow)
{
	if (!Renderer::ImguiBegin(mainWindow))
		return false;

	if (!AcquireNextSwapchainImage(mainWindow))
		return false;

	draw_endRenderPass();
	m_state.currentPipeline = VK_NULL_HANDLE;

	ImGui_ImplVulkan_CreateFontsTexture(m_state.currentCommandBuffer);
	ImGui_ImplVulkan_NewFrame(m_state.currentCommandBuffer, GetRenderTargetFramebuffer(mainWindow), GetRenderTargetExtent(mainWindow));
	ImGui_UpdateWindowInformation(mainWindow);
	ImGui::NewFrame();
	return true;
}

void VulkanRenderer::ImguiEnd()
{
	ImGui::Render();
	{
		// ImGui_ImplVulkan_RenderDrawData may call vkDeviceWaitIdle() when resizing dynamic vertex buffers
		std::lock_guard<std::mutex> queueLock(m_queueSubmitMutex);
		ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), m_state.currentCommandBuffer);
	}
	vkCmdEndRenderPass(m_state.currentCommandBuffer);

	// restore viewport and scissor box
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
}

ImTextureID VulkanRenderer::GenerateTexture(const std::vector<uint8>& data, const Vector2i& size)
{
	try
	{
		std::vector <uint8> tmp(size.x * size.y * 4);
		for (size_t i = 0; i < data.size() / 3; ++i)
		{
			tmp[(i * 4) + 0] = data[(i * 3) + 0];
			tmp[(i * 4) + 1] = data[(i * 3) + 1];
			tmp[(i * 4) + 2] = data[(i * 3) + 2];
			tmp[(i * 4) + 3] = 0xFF;
		}
		return (ImTextureID)ImGui_ImplVulkan_GenerateTexture(m_state.currentCommandBuffer, tmp, size);
	}
	catch (const std::exception& ex)
	{
		cemuLog_log(LogType::Force, "can't generate imgui texture: {}", ex.what());
		return nullptr;
	}
}

void VulkanRenderer::DeleteTexture(ImTextureID id)
{
	WaitDeviceIdle();
	ImGui_ImplVulkan_DeleteTexture(id);
}

void VulkanRenderer::DeleteFontTextures()
{
	WaitDeviceIdle();
	ImGui_ImplVulkan_DestroyFontsTexture();
}


bool VulkanRenderer::BeginFrame(bool mainWindow)
{
	if (!AcquireNextSwapchainImage(mainWindow))
		return false;

	VkClearColorValue clearColor{ 0, 0, 0, 0 };
	const VkImageLayout targetLayout = (mainWindow && m_mainDecoupledPresent) ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	ClearColorImageRaw(GetRenderTargetImage(mainWindow), 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, targetLayout);

	// mark current target image as well defined
	SetHasDefinedRenderTargetImage(mainWindow, true);

	return true;
}

void VulkanRenderer::DrawEmptyFrame(bool mainWindow)
{
	if (!BeginFrame(mainWindow))
		return;
	SwapBuffers(mainWindow, !mainWindow);
}

void VulkanRenderer::InitFirstCommandBuffer()
{
	cemu_assert_debug(m_state.currentCommandBuffer == nullptr);
	// m_commandBufferIndex always points to the currently used command buffer, so we set it to 0
	m_commandBufferIndex = 0;
	m_commandBufferSyncIndex = 0;

	m_state.currentCommandBuffer = m_commandBuffers[m_commandBufferIndex];
	vkResetFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferIndex]);
	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VkResult beginRes = vkBeginCommandBuffer(m_state.currentCommandBuffer, &beginInfo);
	m_cmdBufferRecording = (beginRes == VK_SUCCESS);

	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);

	m_state.resetCommandBufferState();
}

void VulkanRenderer::ProcessFinishedCommandBuffers()
{
	bool finishedCmdBuffers = false;
	while (m_commandBufferSyncIndex != m_commandBufferIndex)
	{
		VkResult fenceStatus = vkGetFenceStatus(m_logicalDevice, m_cmdBufferFences[m_commandBufferSyncIndex]);
		if (fenceStatus == VK_SUCCESS)
		{
			ProcessDestructionQueue();
			m_uniformVarBufferReadIndex = m_cmdBufferUniformRingbufIndices[m_commandBufferSyncIndex];
			m_commandBufferSyncIndex = (m_commandBufferSyncIndex + 1) % m_commandBuffers.size();
			memoryManager->cleanupBuffers(m_countCommandBufferFinished);
			m_countCommandBufferFinished++;
			finishedCmdBuffers = true;
			continue;
		}
		else if (fenceStatus == VK_NOT_READY)
		{
			// not signaled
			break;
		}
		if (fenceStatus == VK_ERROR_DEVICE_LOST)
			m_deviceLost.store(true, std::memory_order_release);
		UnrecoverableError(fmt::format("vkGetFenceStatus returned unexpected error {}", (sint32)fenceStatus).c_str());
	}
	if (finishedCmdBuffers)
	{
		LatteTextureReadback_UpdateFinishedTransfers(false);
	}
}

void VulkanRenderer::WaitForNextFinishedCommandBuffer()
{
	cemu_assert_debug(m_commandBufferSyncIndex != m_commandBufferIndex);
	// wait on least recently submitted command buffer
	VkResult result = vkWaitForFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferSyncIndex], true, UINT64_MAX);
	if (result == VK_TIMEOUT)
	{
		cemuLog_log(LogType::Force, "vkWaitForFences: Returned VK_TIMEOUT on infinite fence");
	}
	else if (result != VK_SUCCESS)
	{
		if (result == VK_ERROR_DEVICE_LOST)
			m_deviceLost.store(true, std::memory_order_release);
		UnrecoverableError(fmt::format("vkWaitForFences: Returned unhandled error {}", (sint32)result).c_str());
	}
	// process
	ProcessFinishedCommandBuffers();
}

void VulkanRenderer::SubmitCommandBuffer(VkSemaphore signalSemaphore, VkSemaphore waitSemaphore)
{
	draw_endRenderPass();

	occlusionQuery_notifyEndCommandBuffer();

	m_cmdBufferRecording = false;
	vkEndCommandBuffer(m_state.currentCommandBuffer);

	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &m_state.currentCommandBuffer;

	// signal current command buffer semaphore
	VkSemaphore signalSemArray[2];
	if (signalSemaphore != VK_NULL_HANDLE)
	{
		submitInfo.signalSemaphoreCount = 2;
		signalSemArray[0] = m_commandBufferSemaphores[m_commandBufferIndex]; // signal current
		signalSemArray[1] = signalSemaphore; // signal current
		submitInfo.pSignalSemaphores = signalSemArray;
	}
	else
	{
		submitInfo.signalSemaphoreCount = 1;
		submitInfo.pSignalSemaphores = &m_commandBufferSemaphores[m_commandBufferIndex]; // signal current
	}

	// wait for previous command buffer semaphore (plus any pending direct-swapchain acquire semaphore)
	VkSemaphore prevSem = GetLastSubmittedCmdBufferSemaphore();
	const VkPipelineStageFlags semWaitStageMask[3] = {
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT
	};
	VkSemaphore waitSemArray[3];
	submitInfo.waitSemaphoreCount = 0;
	if (m_numSubmittedCmdBuffers > 0)
		waitSemArray[submitInfo.waitSemaphoreCount++] = prevSem; // wait on semaphore from previous submit
	if (waitSemaphore != VK_NULL_HANDLE)
		waitSemArray[submitInfo.waitSemaphoreCount++] = waitSemaphore;
	if (m_pendingAcquireSemaphore != VK_NULL_HANDLE)
	{
		if (m_pendingAcquireSemaphore != waitSemaphore)
			waitSemArray[submitInfo.waitSemaphoreCount++] = m_pendingAcquireSemaphore;
		m_pendingAcquireSemaphore = VK_NULL_HANDLE;
	}
	submitInfo.pWaitDstStageMask = semWaitStageMask;
	submitInfo.pWaitSemaphores = waitSemArray;

	VkResult result = VK_SUCCESS;
	{
		std::lock_guard<std::mutex> queueLock(m_queueSubmitMutex);
		result = vkQueueSubmit(m_graphicsQueue, 1, &submitInfo, m_cmdBufferFences[m_commandBufferIndex]);
	}
	if (result != VK_SUCCESS)
	{
		if (result == VK_ERROR_DEVICE_LOST)
			m_deviceLost.store(true, std::memory_order_release);
		UnrecoverableError(fmt::format("failed to submit command buffer. Error {}", result).c_str());
	}
	m_numSubmittedCmdBuffers++;

	// check if any previously submitted command buffers have finished execution
	ProcessFinishedCommandBuffers();

	// acquire next command buffer
	auto nextCmdBufferIndex = (m_commandBufferIndex + 1) % m_commandBuffers.size();
	if (nextCmdBufferIndex == m_commandBufferSyncIndex)
	{
		// force wait for the next command buffer
		cemuLog_logDebug(LogType::Force, "Vulkan: Waiting for available command buffer...");
		WaitForNextFinishedCommandBuffer();
	}
	m_cmdBufferUniformRingbufIndices[nextCmdBufferIndex] = m_cmdBufferUniformRingbufIndices[m_commandBufferIndex];
	m_commandBufferIndex = nextCmdBufferIndex;


	m_state.currentCommandBuffer = m_commandBuffers[m_commandBufferIndex];
	vkResetFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferIndex]);
	vkResetCommandBuffer(m_state.currentCommandBuffer, 0);

	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VkResult beginRes = vkBeginCommandBuffer(m_state.currentCommandBuffer, &beginInfo);
	m_cmdBufferRecording = (beginRes == VK_SUCCESS);

	// make sure some states are set for this command buffer
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);

	// DEBUG
	//debug_genericBarrier();

	// reset states which are bound to a command buffer
	m_state.resetCommandBufferState();

	occlusionQuery_notifyBeginCommandBuffer();

	m_recordedDrawcalls = 0;
	m_submitThreshold = 300;
	m_submitOnIdle = false;
}

// submit within next 10 drawcalls
void VulkanRenderer::RequestSubmitSoon()
{
	m_submitThreshold = std::min(m_submitThreshold, m_recordedDrawcalls + 10);
}

// command buffer will be submitted when GPU has no more commands to process or when threshold is reached
void VulkanRenderer::RequestSubmitOnIdle()
{
	m_submitOnIdle = true;
}

uint64 VulkanRenderer::GetCurrentCommandBufferId() const
{
	return m_numSubmittedCmdBuffers;
}

bool VulkanRenderer::HasCommandBufferFinished(uint64 commandBufferId) const
{
	return m_countCommandBufferFinished > commandBufferId;
}

void VulkanRenderer::WaitCommandBufferFinished(uint64 commandBufferId)
{
	if (commandBufferId == m_numSubmittedCmdBuffers)
		SubmitCommandBuffer();
	while (HasCommandBufferFinished(commandBufferId) == false)
		WaitForNextFinishedCommandBuffer();
}

static constexpr size_t kMaxVkPipelineCacheBytes = 1024ull * 1024ull * 1024ull;

void VulkanRenderer::PipelineCacheSaveThread(size_t cache_size)
{
	SetThreadName("vkDriverPlCache");
	const auto dir = ActiveSettings::GetCachePath("shaderCache/driver/vk");
	if (!fs::exists(dir))
	{
		try
		{
			fs::create_directories(dir);
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "can't create vulkan pipeline cache directory \"{}\": {}", _pathToUtf8(dir), ex.what());
			return;
		}
	}

	const auto filename = dir / fmt::format(L"{:016x}.bin", CafeSystem::GetForegroundTitleId());
	const auto tmpFilename = dir / fmt::format(L"{:016x}.bin.tmp", CafeSystem::GetForegroundTitleId());

	while (true)
	{
		if (!m_destructionRequested.load(std::memory_order_acquire))
			m_pipeline_cache_semaphore.wait();
		const bool shuttingDown = m_destructionRequested.load(std::memory_order_acquire);
		if (!shuttingDown)
		{
			for (sint32 i = 0; i < 15 * 4; i++)
			{
				if (m_destructionRequested.load(std::memory_order_acquire))
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
			}
		}

		// always prioritize the compiler threads over this thread
		// avoid calling stalling lock() since it will block other threads from entering even when the lock is currently held in shared mode
		while (!m_pipeline_cache_save_mutex.try_lock())
			std::this_thread::sleep_for(std::chrono::milliseconds(m_destructionRequested.load(std::memory_order_acquire) ? 10 : 250));

		size_t size = 0;
		VkResult res = vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &size, nullptr);
		if (res == VK_SUCCESS && size > kMaxVkPipelineCacheBytes)
		{
			m_pipeline_cache_semaphore.reset();
			m_pipeline_cache_save_mutex.unlock();
			std::error_code rmEc;
			fs::remove(tmpFilename, rmEc);
			cache_size = size;
			cemuLog_log(LogType::Force, "Vulkan pipeline cache exceeded {} MiB cap ({} MiB); skipping runtime save (keeping existing valid disk cache)",
				kMaxVkPipelineCacheBytes / (1024ull * 1024ull), size / (1024ull * 1024ull));
		}
		else if (res == VK_SUCCESS && size > 0 && size != cache_size)
		{
			std::vector<uint8_t> cacheData(size);
			res = vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &size, cacheData.data());
			m_pipeline_cache_semaphore.reset();
			m_pipeline_cache_save_mutex.unlock();

			if (res == VK_SUCCESS && size > 0 && size <= kMaxVkPipelineCacheBytes)
			{
				cacheData.resize(size);
				bool writeOk = false;
				{
					auto file = std::ofstream(tmpFilename, std::ios::out | std::ios::binary | std::ios::trunc);
					if (file.is_open())
					{
						file.write(reinterpret_cast<const char*>(cacheData.data()), static_cast<std::streamsize>(cacheData.size()));
						file.flush();
						writeOk = file.good();
						file.close();
					}
				}
				if (writeOk)
				{
					std::error_code renEc;
					fs::rename(tmpFilename, filename, renEc);
					if (renEc)
					{
						std::error_code rmEc;
						fs::remove(filename, rmEc);
						renEc.clear();
						fs::rename(tmpFilename, filename, renEc);
					}
					if (!renEc)
					{
						cache_size = size;
						cemuLog_logDebug(LogType::Force, "pipeline cache saved");
					}
					else
					{
						std::error_code rmEc;
						fs::remove(tmpFilename, rmEc);
						cemuLog_log(LogType::Force, "can't replace pipeline cache on disk: {}", renEc.message());
					}
				}
				else
				{
					std::error_code rmEc;
					fs::remove(tmpFilename, rmEc);
					cemuLog_log(LogType::Force, "can't write pipeline cache to disk");
				}
			}
			else if (res != VK_SUCCESS)
			{
				cemuLog_log(LogType::Force, "can't retrieve pipeline cache data: 0x{:x}", res);
			}
		}
		else
		{
			m_pipeline_cache_semaphore.reset();
			m_pipeline_cache_save_mutex.unlock();
		}
		if (shuttingDown || m_destructionRequested.load(std::memory_order_acquire))
			return;
	}
}

void VulkanRenderer::CreatePipelineCache()
{
	std::vector<uint8_t> cacheData;
	const auto dir = ActiveSettings::GetCachePath("shaderCache/driver/vk");
	if (fs::exists(dir))
	{
		const auto filename = dir / fmt::format("{:016x}.bin", CafeSystem::GetForegroundTitleId());
		const auto tmpFilename = dir / fmt::format("{:016x}.bin.tmp", CafeSystem::GetForegroundTitleId());
		std::error_code tmpEc;
		if (fs::is_regular_file(tmpFilename, tmpEc))
			fs::remove(tmpFilename, tmpEc);

		std::error_code szEc;
		const uint64 diskSize = fs::is_regular_file(filename, szEc) ? fs::file_size(filename, szEc) : 0ull;
		if (!szEc && diskSize > kMaxVkPipelineCacheBytes)
		{
			cemuLog_log(LogType::Force, "Vulkan pipeline cache \"{}\" exceeded {} MiB cap ({} MiB); starting fresh",
				_pathToUtf8(filename), kMaxVkPipelineCacheBytes / (1024ull * 1024ull), diskSize / (1024ull * 1024ull));
			std::error_code rmEc;
			fs::remove(filename, rmEc);
		}
		else if (!szEc && diskSize > 0ull)
		{
			auto file = std::ifstream(filename, std::ios::in | std::ios::binary | std::ios::ate);
			if (file.is_open())
			{
				const auto endPos = file.tellg();
				if (endPos > 0 && static_cast<size_t>(endPos) <= kMaxVkPipelineCacheBytes)
				{
					const size_t fileSize = static_cast<size_t>(endPos);
					file.seekg(0, std::ifstream::beg);
					cacheData.resize(fileSize);
					file.read(reinterpret_cast<char*>(cacheData.data()), static_cast<std::streamsize>(cacheData.size()));
					if (!file.good() || file.gcount() != static_cast<std::streamsize>(fileSize))
						cacheData.clear();
				}
				file.close();
			}
			// Validate VkPipelineCacheHeaderVersionOne against active GPU/driver UUID so stale
			// driver blobs are purged cleanly on open instead of failing or causing stutter.
			if (!cacheData.empty())
			{
				bool headerValid = false;
				if (cacheData.size() >= sizeof(VkPipelineCacheHeaderVersionOne) && m_physicalDevice != VK_NULL_HANDLE)
				{
					VkPipelineCacheHeaderVersionOne hdr{};
					std::memcpy(&hdr, cacheData.data(), sizeof(hdr));
					VkPhysicalDeviceProperties physProps{};
					vkGetPhysicalDeviceProperties(m_physicalDevice, &physProps);
					headerValid = (hdr.headerSize >= sizeof(VkPipelineCacheHeaderVersionOne)) &&
					              (hdr.headerSize <= cacheData.size()) &&
					              (hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE) &&
					              (hdr.vendorID == physProps.vendorID) &&
					              (hdr.deviceID == physProps.deviceID) &&
					              (std::memcmp(hdr.pipelineCacheUUID, physProps.pipelineCacheUUID, VK_UUID_SIZE) == 0);
				}
				if (!headerValid)
				{
					cemuLog_log(LogType::Force, "Vulkan pipeline cache \"{}\" driver/GPU header mismatch; purging stale blob",
						_pathToUtf8(filename));
					cacheData.clear();
					std::error_code rmEc;
					fs::remove(filename, rmEc);
				}
			}
		}
	}

	VkPipelineCacheCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	createInfo.initialDataSize = cacheData.size();
	createInfo.pInitialData = cacheData.data();
	VkResult result = vkCreatePipelineCache(m_logicalDevice, &createInfo, nullptr, &m_pipeline_cache);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to open Vulkan pipeline cache: {}", result);
		// unable to load the existing cache, start with an empty cache instead
		createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		createInfo.initialDataSize = 0;
		createInfo.pInitialData = nullptr;
		result = vkCreatePipelineCache(m_logicalDevice, &createInfo, nullptr, &m_pipeline_cache);
		if (result != VK_SUCCESS)
			UnrecoverableError(fmt::format("Failed to create new Vulkan pipeline cache: {}", result).c_str());
	}

	size_t cache_size = 0;
	vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &cache_size, nullptr);

	m_pipeline_cache_save_thread = std::thread(&VulkanRenderer::PipelineCacheSaveThread, this, cache_size);
}

void VulkanRenderer::swapchain_createDescriptorSetLayout()
{
	VkDescriptorSetLayoutBinding bindings[2]{};
	VkDescriptorSetLayoutBinding& samplerLayoutBinding = bindings[0];
	samplerLayoutBinding.binding = 0;
	samplerLayoutBinding.descriptorCount = 1;
	samplerLayoutBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	samplerLayoutBinding.pImmutableSamplers = nullptr;
	samplerLayoutBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutBinding& uniformBufferBinding = bindings[1];
	uniformBufferBinding.binding = 1;
	uniformBufferBinding.descriptorCount = 1;
	uniformBufferBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	uniformBufferBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = std::size(bindings);
	layoutInfo.pBindings = bindings;

	if (vkCreateDescriptorSetLayout(m_logicalDevice, &layoutInfo, nullptr, &m_swapchainDescriptorSetLayout) != VK_SUCCESS)
		UnrecoverableError("failed to create descriptor set layout for swapchain");
}

void VulkanRenderer::GetTextureFormatInfoVK(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, sint32 width, sint32 height, FormatInfoVK* formatInfoOut)
{
	formatInfoOut->texelCountX = width;
	formatInfoOut->texelCountY = height;
	formatInfoOut->isCompressed = false;
	formatInfoOut->isAlternateFormat = false;
	if (isDepth)
	{
		switch (format)
		{
		case Latte::E_GX2SURFFMT::D24_S8_UNORM:
			if (m_supportedFormatInfo.fmt_d24_unorm_s8_uint == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
				formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
				formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_D24_UNORM_S8_UINT;
				formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
				formatInfoOut->decoder = TextureDecoder_D24_S8::getInstance();
			}
			break;
		case Latte::E_GX2SURFFMT::D24_S8_FLOAT:
			// alternative format
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
			formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::D32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = TextureDecoder_R32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::D16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_D16_UNORM;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = TextureDecoder_R16_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::D32_S8_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
			formatInfoOut->decoder = TextureDecoder_D32_S8_UINT_X24::getInstance();
			break;
		default:
			cemuLog_log(LogType::Force, "Unsupported depth texture format {:04x}", (uint32)format);
			// default to placeholder format
			formatInfoOut->vkImageFormat = VK_FORMAT_D16_UNORM;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = nullptr;
			formatInfoOut->isAlternateFormat = true;
			break;
		}
	}
	else
	{
		formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_COLOR_BIT;
		if(format == (Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT | Latte::E_GX2SURFFMT::FMT_BIT_SRGB)) // Seen in Sonic Transformed level Starry Speedway. SRGB should just be ignored for native float formats?
			format = Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT;
		switch (format)
		{
			// RGBA formats
		case Latte::E_GX2SURFFMT::R32_G32_B32_A32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_B32_A32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_G32_B32_A32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32B32A32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_B32_A32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_UINT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SRGB:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SRGB;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UINT;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SINT;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
			// RG formats
		case Latte::E_GX2SURFFMT::R32_G32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_G32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R4_G4_UNORM:
			if (m_supportedFormatInfo.fmt_r4g4_unorm_pack == false)
			{
				if (m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack == false)
				{
					formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
					formatInfoOut->decoder = TextureDecoder_R4G4_UNORM_To_RGBA8::getInstance();
					formatInfoOut->isAlternateFormat = true;
				}
				else
				{
					formatInfoOut->vkImageFormat = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
					formatInfoOut->decoder = TextureDecoder_R4_G4_UNORM_To_ABGR4::getInstance();
					formatInfoOut->isAlternateFormat = true;
				}
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R4G4_UNORM_PACK8;
				formatInfoOut->decoder = TextureDecoder_R4_G4::getInstance();
				formatInfoOut->isAlternateFormat = true; // R and G swapped?
			}
			break;
			// R formats
		case Latte::E_GX2SURFFMT::R32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_SNORM;
			formatInfoOut->decoder = TextureDecoder_R16_SNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_UINT;
			formatInfoOut->decoder = TextureDecoder_R16_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_UINT;
			formatInfoOut->decoder = TextureDecoder_R8_UINT::getInstance();
			break;
			// special formats
		case Latte::E_GX2SURFFMT::R5_G6_B5_UNORM:
			if (m_supportedFormatInfo.fmt_r5g6b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R5G6B5_UNORM_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// Vulkan has R in MSB, GPU7 has it in LSB
				formatInfoOut->vkImageFormat = VK_FORMAT_R5G6B5_UNORM_PACK16;
				formatInfoOut->decoder = TextureDecoder_R5_G6_B5_swappedRB::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::R5_G5_B5_A1_UNORM:
			if (m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// used in Super Mario 3D World for the hidden Luigi sprites
				// since order of channels is reversed in Vulkan compared to GX2 the format we need is A1B5G5R5
				formatInfoOut->vkImageFormat = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
				formatInfoOut->decoder = TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::A1_B5_G5_R5_UNORM:
			if (m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_A1_B5_G5_R5_UNORM_vulkan_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// used by VC64 (e.g. Ocarina of Time)
				formatInfoOut->vkImageFormat = VK_FORMAT_A1R5G5B5_UNORM_PACK16; // A 15 R 10..14, G 5..9 B 0..4
				formatInfoOut->decoder = TextureDecoder_A1_B5_G5_R5_UNORM_vulkan::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_B10G11R11_UFLOAT_PACK32; // verify if order of channels is still the same as GX2
			formatInfoOut->decoder = TextureDecoder_R11_G11_B10_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R4_G4_B4_A4_UNORM:
			if (m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R4G4B4A4_UNORM_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
 				formatInfoOut->decoder = TextureDecoder_R4_G4_B4_A4_UNORM::getInstance();
				formatInfoOut->isAlternateFormat = true; // channel order is different?
			}
			break;
			// special formats - R10G10B10_A2
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32; // todo - verify
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM; // Vulkan has VK_FORMAT_A2R10G10B10_SNORM_PACK32 but it doesnt work?
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_SRGB:
			//formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM; // Vulkan has no uncompressed SRGB format with more than 8 bits per channel
			//formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16::getInstance();
			//break;
			formatInfoOut->vkImageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32; // todo - verify
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_UNORM::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
			// compressed formats
		case Latte::E_GX2SURFFMT::BC1_SRGB:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; // todo - verify
			formatInfoOut->decoder = TextureDecoder_BC1::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC1_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; // todo - verify
			formatInfoOut->decoder = TextureDecoder_BC1::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC2_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC2_UNORM_BLOCK; // todo - verify
			formatInfoOut->decoder = TextureDecoder_BC2::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC2_SRGB:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC2_SRGB_BLOCK; // todo - verify
			formatInfoOut->decoder = TextureDecoder_BC2::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC3_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC3_UNORM_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC3::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC3_SRGB:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC3_SRGB_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC3::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC4_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC4_UNORM_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC4::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC4_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC4_SNORM_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC4::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC5_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC5_UNORM_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC5::getInstance();
			break;
		case Latte::E_GX2SURFFMT::BC5_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_BC5_SNORM_BLOCK;
			formatInfoOut->decoder = TextureDecoder_BC5::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R24_X8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R24_X8::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::X24_G8_UINT:
			// used by Color Splash and Resident Evil
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UINT; // todo - should we use ABGR format?
			formatInfoOut->decoder = TextureDecoder_X24_G8_UINT::getInstance(); // todo - verify
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::R32_X8_FLOAT:
			// seen in Disney Infinity 3.0
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		default:
			cemuLog_log(LogType::Force, "Unsupported color texture format {:04x}", (uint32)format);
			cemu_assert_debug(false);
		}
	}
}

VkPipelineShaderStageCreateInfo VulkanRenderer::CreatePipelineShaderStageCreateInfo(VkShaderStageFlagBits stage, VkShaderModule& module, const char* entryName) const
{
	VkPipelineShaderStageCreateInfo shaderStageInfo{};
	shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	shaderStageInfo.stage = stage;
	shaderStageInfo.module = module;
	shaderStageInfo.pName = entryName;
	return shaderStageInfo;
}

VkPipeline VulkanRenderer::backbufferBlit_createGraphicsPipeline(VkDescriptorSetLayout descriptorLayout, bool padView, RendererOutputShader* shader)
{
	RendererShaderVk* vertexRendererShader = static_cast<RendererShaderVk*>(shader->GetVertexShader());
	RendererShaderVk* fragmentRendererShader = static_cast<RendererShaderVk*>(shader->GetFragmentShader());

	uint64 hash = 0;
	hash += (uint64)vertexRendererShader;
	hash += (uint64)fragmentRendererShader;
	hash += ((uint64)padView) << 1;

	const auto it = m_backbufferBlitPipelineCache.find(hash);
	if (it != m_backbufferBlitPipelineCache.cend())
		return it->second;

	std::vector<VkPipelineShaderStageCreateInfo> shaderStages;
	if (vertexRendererShader)
		shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, vertexRendererShader->GetShaderModule(), "main"));

	if (fragmentRendererShader)
		shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, fragmentRendererShader->GetShaderModule(), "main"));

	VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
	vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInputInfo.vertexBindingDescriptionCount = 0;
	vertexInputInfo.vertexAttributeDescriptionCount = 0;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	inputAssembly.primitiveRestartEnable = VK_FALSE;

	VkPipelineViewportStateCreateInfo viewportState{};
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };

	VkPipelineDynamicStateCreateInfo dynamicState = {};
	dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamicState.dynamicStateCount = std::size(dynamicStates);
	dynamicState.pDynamicStates = dynamicStates;

	VkPipelineRasterizationStateCreateInfo rasterizer{};
	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.depthClampEnable = VK_FALSE;
	rasterizer.rasterizerDiscardEnable = VK_FALSE;
	rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
	rasterizer.lineWidth = 1.0f;
	rasterizer.cullMode = VK_CULL_MODE_BACK_BIT;
	rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE;
	rasterizer.depthBiasEnable = VK_FALSE;

	VkPipelineMultisampleStateCreateInfo multisampling{};
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.sampleShadingEnable = VK_FALSE;
	multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineColorBlendAttachmentState colorBlendAttachment{};
	colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	colorBlendAttachment.blendEnable = VK_FALSE;

	VkPipelineColorBlendStateCreateInfo colorBlending{};
	colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	colorBlending.logicOpEnable = VK_FALSE;
	colorBlending.logicOp = VK_LOGIC_OP_COPY;
	colorBlending.attachmentCount = 1;
	colorBlending.pAttachments = &colorBlendAttachment;
	colorBlending.blendConstants[0] = 0.0f;
	colorBlending.blendConstants[1] = 0.0f;
	colorBlending.blendConstants[2] = 0.0f;
	colorBlending.blendConstants[3] = 0.0f;

	VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
	pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &descriptorLayout;

	VkResult result;
	if (m_pipelineLayout == VK_NULL_HANDLE)
	{
		result = vkCreatePipelineLayout(m_logicalDevice, &pipelineLayoutInfo, nullptr, &m_pipelineLayout);
		if (result != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Failed to create pipeline layout: {}", result));
	}

	VkGraphicsPipelineCreateInfo pipelineInfo = {};
	pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipelineInfo.stageCount = shaderStages.size();
	pipelineInfo.pStages = shaderStages.data();
	pipelineInfo.pVertexInputState = &vertexInputInfo;
	pipelineInfo.pInputAssemblyState = &inputAssembly;
	pipelineInfo.pViewportState = &viewportState;
	pipelineInfo.pDynamicState = &dynamicState;
	pipelineInfo.pRasterizationState = &rasterizer;
	pipelineInfo.pMultisampleState = &multisampling;
	pipelineInfo.pColorBlendState = &colorBlending;
	pipelineInfo.layout = m_pipelineLayout;
	pipelineInfo.renderPass = GetRenderTargetRenderPass(!padView);
	pipelineInfo.subpass = 0;
	pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;

	VkPipeline pipeline = nullptr;
	std::shared_lock lock(m_pipeline_cache_save_mutex);
	result = vkCreateGraphicsPipelines(m_logicalDevice, m_pipeline_cache, 1, &pipelineInfo, nullptr, &pipeline);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create graphics pipeline. Error {}", result);
		throw std::runtime_error(fmt::format("Failed to create graphics pipeline: {}", result));
	}

	m_backbufferBlitPipelineCache[hash] = pipeline;
	m_pipeline_cache_semaphore.notify();

	return pipeline;
}

bool VulkanRenderer::AcquireNextSwapchainImage(bool mainWindow)
{
	if (mainWindow && m_mainDecoupledPresent)
		return AcquireOffscreenSlot();

	if(!IsSwapchainInfoValid(mainWindow))
		return false;

	if(!mainWindow && m_destroyPadSwapchainNextAcquire.test())
	{
		RecreateSwapchain(mainWindow, true);
		m_destroyPadSwapchainNextAcquire.clear();
		m_destroyPadSwapchainNextAcquire.notify_all();
		return false;
	}

	auto& chainInfo = GetChainInfo(mainWindow);

	if (chainInfo.swapchainImageIndex != -1)
		return true; // image already reserved

	if (!UpdateSwapchainProperties(mainWindow))
		return false;

	bool result = chainInfo.AcquireImage();
	if (!result)
		return false;

	// Defer waiting on the acquire semaphore into the next SubmitCommandBuffer() (avoids an extra vkQueueSubmit per frame)
	if (m_pendingAcquireSemaphore != VK_NULL_HANDLE)
		SubmitCommandBuffer();
	m_pendingAcquireSemaphore = chainInfo.ConsumeAcquireSemaphore();
	return true;
}

void VulkanRenderer::RecreateSwapchain(bool mainWindow, bool skipCreate)
{
	SubmitCommandBuffer();
	WaitDeviceIdle();
	auto& chainInfo = GetChainInfo(mainWindow);

	Vector2i size;
	if (mainWindow)
	{
		ImGui_ImplVulkan_Shutdown();
		WindowSystem::GetWindowPhysSize(size.x, size.y);
	}
	else
	{
		WindowSystem::GetPadWindowPhysSize(size.x, size.y);
	}

	chainInfo.swapchainImageIndex = -1;
	chainInfo.Cleanup();
	chainInfo.m_desiredExtent = size;
	if(!skipCreate)
	{
		chainInfo.Create();
	}

	if (mainWindow)
		ImguiInit();
}

bool VulkanRenderer::UpdateSwapchainProperties(bool mainWindow)
{
	auto& chainInfo = GetChainInfo(mainWindow);
	bool stateChanged = chainInfo.m_shouldRecreate;

	const auto configValue =  (VSync)GetConfig().vsync.GetValue();
	if(chainInfo.m_vsyncState != configValue)
		stateChanged = true;

	int width, height;
	if (mainWindow)
		WindowSystem::GetWindowPhysSize(width, height);
	else
		WindowSystem::GetPadWindowPhysSize(width, height);
	auto extent = chainInfo.getExtent();
	if (width != extent.width || height != extent.height)
		stateChanged = true;

	if(stateChanged)
	{
		try
		{
			RecreateSwapchain(mainWindow);
		}
		catch (std::exception&)
		{
			cemu_assert_debug(false);
			return false;
		}
	}

	chainInfo.m_shouldRecreate = false;
	chainInfo.m_vsyncState = configValue;
	return true;
}

void VulkanRenderer::SwapBuffer(bool mainWindow)
{
	if (mainWindow && m_mainDecoupledPresent)
	{
		PublishOffscreenSlot();
		return;
	}

	if(!AcquireNextSwapchainImage(mainWindow))
		return;

	auto& chainInfo = GetChainInfo(mainWindow);

	if (!chainInfo.hasDefinedSwapchainImage)
	{
		// set the swapchain image to a defined state
		VkClearColorValue clearColor{ 0, 0, 0, 0 };
		ClearColorImageRaw(chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex], 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}

	const size_t currentFrameCmdBufferID = GetCurrentCommandBufferId();

	VkSemaphore presentSemaphore = chainInfo.m_presentSemaphores[chainInfo.swapchainImageIndex];
	SubmitCommandBuffer(presentSemaphore); // submit all commands (waits on m_pendingAcquireSemaphore if set) and signal presentSemaphore

	cemu_assert_debug(m_numSubmittedCmdBuffers > 0);

	// wait for the previous frame to finish rendering
	WaitCommandBufferFinished(m_commandBufferIDOfPrevFrame);
	m_commandBufferIDOfPrevFrame = currentFrameCmdBufferID;

	VkPresentIdKHR presentId = {};

	VkPresentInfoKHR presentInfo = {};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &chainInfo.m_swapchain;
	presentInfo.pImageIndices = &chainInfo.swapchainImageIndex;
	// wait on command buffer semaphore
	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = &presentSemaphore;

	// if present_wait is available and enabled, add frame markers to present requests
	// and limit the number of queued present operations
	if (m_featureControl.deviceExtensions.present_wait && chainInfo.m_maxQueued > 0)
	{
		presentId.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
		presentId.swapchainCount = 1;
		presentId.pPresentIds = &chainInfo.m_presentId;

		presentInfo.pNext = &presentId;

		if(chainInfo.m_queueDepth >= chainInfo.m_maxQueued)
		{
			uint64 waitFrameId = chainInfo.m_presentId - chainInfo.m_queueDepth;
			vkWaitForPresentKHR(m_logicalDevice, chainInfo.m_swapchain, waitFrameId, 40'000'000);
			chainInfo.m_queueDepth--;
		}
	}

	VkResult result = VK_SUCCESS;
	{
		std::lock_guard<std::mutex> queueLock(m_queueSubmitMutex);
		result = vkQueuePresentKHR(m_presentQueue, &presentInfo);
	}
	if (result < 0 && result != VK_ERROR_OUT_OF_DATE_KHR)
	{
		throw std::runtime_error(fmt::format("Failed to present image: {}", result));
	}
	if(result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
		chainInfo.m_shouldRecreate = true;

	if(result >= 0)
	{
		chainInfo.m_queueDepth++;
		chainInfo.m_presentId++;
	}

	chainInfo.hasDefinedSwapchainImage = false;

	chainInfo.swapchainImageIndex = -1;
}

void VulkanRenderer::Flush(bool waitIdle)
{
	if (m_recordedDrawcalls > 0 || m_submitOnIdle)
		SubmitCommandBuffer();
	if (waitIdle)
		WaitCommandBufferFinished(GetCurrentCommandBufferId());
}

void VulkanRenderer::NotifyLatteCommandProcessorIdle()
{
	if (m_submitOnIdle)
		SubmitCommandBuffer();
}

void VulkanBenchmarkPrintResults();

void VulkanRenderer::SwapBuffers(bool swapTV, bool swapDRC)
{
	bool swappedAny = false;
	if (swapTV && IsSwapchainInfoValid(true))
	{
		SwapBuffer(true);
		swappedAny = true;
	}

	if (swapDRC && IsSwapchainInfoValid(false))
	{
		SwapBuffer(false);
		swappedAny = true;
	}

	if (!swappedAny)
		SubmitCommandBuffer();

	if(swapTV)
		VulkanBenchmarkPrintResults();
}

void VulkanRenderer::ClearColorbuffer(bool padView)
{
	const bool mainWindow = !padView;
	if (!IsSwapchainInfoValid(mainWindow))
		return;

	if (mainWindow && m_mainDecoupledPresent)
	{
		if (m_mainDecoupledPresent->drawingSlot == -1)
			return;
		VkClearColorValue clearColor{ 0, 0, 0, 0 };
		ClearColorImageRaw(GetRenderTargetImage(true), 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		return;
	}

	auto& chainInfo = GetChainInfo(mainWindow);
	if (chainInfo.swapchainImageIndex == -1)
		return;

	VkClearColorValue clearColor{ 0, 0, 0, 0 };
	ClearColorImageRaw(chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex], 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
}

void VulkanRenderer::ClearColorImageRaw(VkImage image, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout inputLayout, VkImageLayout outputLayout)
{
	draw_endRenderPass();

	VkImageSubresourceRange subresourceRange{};
	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = mipIndex;
	subresourceRange.levelCount = 1;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;

	barrier_image<SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE, SYNC_OP::ANY_TRANSFER>(image, subresourceRange, inputLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	vkCmdClearColorImage(m_state.currentCommandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &subresourceRange);

    barrier_image<ANY_TRANSFER, SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE>(image, subresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, outputLayout);
}

void VulkanRenderer::ClearColorImage(LatteTextureVk* vkTexture, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout outputLayout)
{
	if(vkTexture->isDepth)
	{
		cemu_assert_suspicious();
		return;
	}
	if (vkTexture->IsCompressedFormat())
	{
		// vkCmdClearColorImage cannot be called on compressed formats
		// for now we ignore affected clears but still transition the image to the correct layout
		auto imageObj = vkTexture->GetImageObj();
		imageObj->flagForCurrentCommandBuffer();
		VkImageSubresourceLayers subresourceRange{};
		subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		subresourceRange.mipLevel = mipIndex;
		subresourceRange.baseArrayLayer = sliceIndex;
		subresourceRange.layerCount = 1;
		barrier_image<ANY_TRANSFER | IMAGE_READ, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, subresourceRange, outputLayout);
		if(color.float32[0] == 0.0f && color.float32[1] == 0.0f && color.float32[2] == 0.0f && color.float32[3] == 0.0f)
		{
			static bool dbgMsgPrinted = false;
			if(!dbgMsgPrinted)
			{
				cemuLog_logDebug(LogType::Force, "Unsupported compressed texture clear to zero");
				dbgMsgPrinted = true;
			}
		}
		return;
	}

	VkImageSubresourceRange subresourceRange;

	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = mipIndex;
	subresourceRange.levelCount = 1;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;

	auto imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	VkImageLayout inputLayout = vkTexture->GetImageLayout(subresourceRange);
	ClearColorImageRaw(imageObj->m_image, sliceIndex, mipIndex, color, inputLayout, outputLayout);
	vkTexture->SetImageLayout(subresourceRange, outputLayout);
}

void VulkanRenderer::ClearAllSubresourcesToZero(LatteTextureVk* vkTexture)
{
	if (!vkTexture || vkTexture->isDepth || vkTexture->IsCompressedFormat() || m_state.currentCommandBuffer == VK_NULL_HANDLE)
		return;
	const uint32 mipCount = vkTexture->GetLayoutMipCount();
	const uint32 layerCount = vkTexture->GetVkArrayLayerCount();
	if (mipCount == 0 || layerCount == 0)
		return;

	draw_endRenderPass();

	auto* imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	VkImageSubresourceRange subresourceRange{};
	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = 0;
	subresourceRange.levelCount = mipCount;
	subresourceRange.baseArrayLayer = 0;
	subresourceRange.layerCount = layerCount;

	barrier_image<SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE, SYNC_OP::ANY_TRANSFER>(
		imageObj->m_image, subresourceRange, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	static constexpr VkClearColorValue kZeroColor = { { 0.0f, 0.0f, 0.0f, 0.0f } };
	vkCmdClearColorImage(m_state.currentCommandBuffer, imageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &kZeroColor, 1, &subresourceRange);

	const VkImageLayout targetLayout = vkTexture->GetDefaultLayout();
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE>(
		imageObj->m_image, subresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, targetLayout);

	vkTexture->SetAllImageLayouts(targetLayout);
}

void VulkanRenderer::ClearColorImageMipToZero(LatteTextureVk* vkTexture, uint32 mipIndex)
{
	if (!vkTexture || vkTexture->isDepth || vkTexture->IsCompressedFormat() || m_state.currentCommandBuffer == VK_NULL_HANDLE)
		return;
	const uint32 layerCount = vkTexture->Is3DTexture()
		? 1u
		: std::min(vkTexture->GetLayoutDepthCount(), vkTexture->GetVkArrayLayerCount());
	if (mipIndex >= vkTexture->GetLayoutMipCount() || layerCount == 0)
		return;

	draw_endRenderPass();

	auto* imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	VkImageSubresourceRange subresourceRange{};
	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = mipIndex;
	subresourceRange.levelCount = 1;
	subresourceRange.baseArrayLayer = 0;
	subresourceRange.layerCount = layerCount;

	const VkImageLayout inputLayout = vkTexture->GetImageLayout(subresourceRange);
	barrier_image<SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE, SYNC_OP::ANY_TRANSFER>(
		imageObj->m_image, subresourceRange, inputLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	static constexpr VkClearColorValue kZeroColor = { { 0.0f, 0.0f, 0.0f, 0.0f } };
	vkCmdClearColorImage(m_state.currentCommandBuffer, imageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &kZeroColor, 1, &subresourceRange);

	const VkImageLayout targetLayout = vkTexture->GetDefaultLayout();
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE>(
		imageObj->m_image, subresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, targetLayout);

	vkTexture->SetImageLayout(subresourceRange, targetLayout);
}

void VulkanRenderer::DrawBackbufferQuad(LatteTextureView* texView, RendererOutputShader* shader, bool useLinearTexFilter, sint32 imageX, sint32 imageY, sint32 imageWidth, sint32 imageHeight, bool padView, bool clearBackground)
{
	const bool mainWindow = !padView;
	if(!AcquireNextSwapchainImage(mainWindow))
		return;

	const VkExtent2D targetExtent = GetRenderTargetExtent(mainWindow);
	LatteTextureViewVk* texViewVk = (LatteTextureViewVk*)texView;
	draw_endRenderPass();

	// barrier for input texture
	VkMemoryBarrier memoryBarrier{};
	memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | m_graphicsShaderStageMask;
	memoryBarrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	memoryBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

	auto pipeline = backbufferBlit_createGraphicsPipeline(m_swapchainDescriptorSetLayout, padView, shader);

	VkRenderPassBeginInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassInfo.renderPass = GetRenderTargetRenderPass(mainWindow);
	renderPassInfo.framebuffer = GetRenderTargetFramebuffer(mainWindow);
	renderPassInfo.renderArea.offset = { 0, 0 };
	renderPassInfo.renderArea.extent = targetExtent;
	renderPassInfo.clearValueCount = 0;

	VkViewport viewport{};
	viewport.x = imageX;
	viewport.y = imageY;
	viewport.width = imageWidth;
	viewport.height = imageHeight;
	viewport.minDepth = 0.0f;
	viewport.maxDepth = 1.0f;
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &viewport);

	VkRect2D scissor{};
	scissor.extent = targetExtent;
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &scissor);

	auto descriptSet = backbufferBlit_createDescriptorSet(m_swapchainDescriptorSetLayout, texViewVk, useLinearTexFilter);

	vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

	if (clearBackground)
	{
		VkClearAttachment clearAttachment{};
		clearAttachment.clearValue = {0,0,0,0};
		clearAttachment.colorAttachment = 0;
		clearAttachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		VkClearRect clearExtent = {{{0,0}, targetExtent}, 0, 1};
		vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &clearAttachment, 1, &clearExtent);
	}

	vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	m_state.currentPipeline = pipeline;

	auto outputUniforms = shader->FillUniformBlockBuffer(*texView, {imageWidth, imageHeight}, padView);

	auto outputUniformOffset = uniformData_uploadUniformDataBufferGetOffset({(uint8*)&outputUniforms, sizeof(decltype(outputUniforms))});

	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &descriptSet,
		1, &outputUniformOffset);

	vkCmdDraw(m_state.currentCommandBuffer, 6, 1, 0, 0);

	vkCmdEndRenderPass(m_state.currentCommandBuffer);

	// restore viewport
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);

	// mark current target image as well defined
	SetHasDefinedRenderTargetImage(mainWindow, true);
}

void VulkanRenderer::CreateDescriptorPool()
{
	std::array<VkDescriptorPoolSize, 4> poolSizes = {};
	poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	poolSizes[0].descriptorCount = 1024 * 128;
	poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	poolSizes[1].descriptorCount = 1024 * 1;
	poolSizes[2].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	poolSizes[2].descriptorCount = 1024 * 128;
	poolSizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	poolSizes[3].descriptorCount = 1024 * 4;

	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.poolSizeCount = poolSizes.size();
	poolInfo.pPoolSizes = poolSizes.data();
	poolInfo.maxSets = 1024 * 256;
	poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;

	if (vkCreateDescriptorPool(m_logicalDevice, &poolInfo, nullptr, &m_descriptorPool) != VK_SUCCESS)
		UnrecoverableError("Failed to create descriptor pool!");
}

VkDescriptorSet VulkanRenderer::backbufferBlit_createDescriptorSet(VkDescriptorSetLayout descriptor_set_layout, LatteTextureViewVk* texViewVk, bool useLinearTexFilter)
{
	auto* view = texViewVk->GetSamplerView(LatteTextureViewVk::LATTE_RGBA_SWIZZLE);
	VkSampler sampler = texViewVk->GetDefaultTextureSampler(useLinearTexFilter);
	uint64 hash = 0;
	hash += (uint64)view;
	hash += (uint64)sampler;

	const auto it = m_backbufferBlitDescriptorSetCache.find(hash);
	if (it != m_backbufferBlitDescriptorSetCache.cend())
		return it->second;

	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &descriptor_set_layout;

	VkDescriptorSet result;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &result) != VK_SUCCESS)
		UnrecoverableError("Failed to allocate descriptor sets for backbuffer blit");
	performanceMonitor.vk.numDescriptorSets.increment();

	VkDescriptorImageInfo imageInfo = {};
	imageInfo.imageLayout = static_cast<LatteTextureVk*>(texViewVk->baseTexture)->GetDefaultLayout();
	imageInfo.imageView = view->m_textureImageView;
	imageInfo.sampler = sampler;

	VkWriteDescriptorSet descriptorWrites[2]{};

	VkWriteDescriptorSet& samplerWrite = descriptorWrites[0];
	samplerWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	samplerWrite.dstSet = result;
	samplerWrite.dstBinding = 0;
	samplerWrite.dstArrayElement = 0;
	samplerWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	samplerWrite.descriptorCount = 1;
	samplerWrite.pImageInfo = &imageInfo;

	VkWriteDescriptorSet& uniformBufferWrite = descriptorWrites[1];
	uniformBufferWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	uniformBufferWrite.dstSet = result;
	uniformBufferWrite.dstBinding = 1;
	uniformBufferWrite.descriptorCount = 1;
	uniformBufferWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;

	VkDescriptorBufferInfo uniformBufferInfo{};
	uniformBufferInfo.buffer = m_uniformVarBuffer;
	uniformBufferInfo.offset = 0;
	uniformBufferInfo.range = sizeof(RendererOutputShader::OutputUniformVariables);
	uniformBufferWrite.pBufferInfo = &uniformBufferInfo;


	vkUpdateDescriptorSets(m_logicalDevice, std::size(descriptorWrites), descriptorWrites, 0, nullptr);
	performanceMonitor.vk.numDescriptorSamplerTextures.increment();

	m_backbufferBlitDescriptorSetCache[hash] = result;
	return result;
}

void VulkanRenderer::renderTarget_setViewport(float x, float y, float width, float height, float nearZ, float farZ, bool halfZ)
{
	// the Vulkan renderer handles halfZ in the vertex shader

	float vpNewX = x;
	float vpNewY = y + height;
	float vpNewWidth = width;
	float vpNewHeight = -height;

	if (m_state.currentViewport.x == vpNewX && m_state.currentViewport.y == vpNewY && m_state.currentViewport.width == vpNewWidth && m_state.currentViewport.height == vpNewHeight && m_state.currentViewport.minDepth == nearZ && m_state.currentViewport.maxDepth == farZ)
		return; // viewport did not change

	m_state.currentViewport.x = vpNewX;
	m_state.currentViewport.y = vpNewY;
	m_state.currentViewport.width = vpNewWidth;
	m_state.currentViewport.height = vpNewHeight;

	m_state.currentViewport.minDepth = nearZ;
	m_state.currentViewport.maxDepth = farZ;

	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
}


void VulkanRenderer::renderTarget_setScissor(sint32 scissorX, sint32 scissorY, sint32 scissorWidth, sint32 scissorHeight)
{
	m_state.currentScissorRect.offset.x = scissorX;
	m_state.currentScissorRect.offset.y = scissorY;
	m_state.currentScissorRect.extent.width = scissorWidth;
	m_state.currentScissorRect.extent.height = scissorHeight;
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
}

LatteCachedFBO* VulkanRenderer::rendertarget_createCachedFBO(uint64 key)
{
	return new CachedFBOVk(key, m_logicalDevice);
}

void VulkanRenderer::rendertarget_deleteCachedFBO(LatteCachedFBO* cfbo)
{
	if (cfbo == m_state.activeFBO)
		m_state.activeFBO = nullptr;
}

void VulkanRenderer::rendertarget_bindFramebufferObject(LatteCachedFBO* cfbo)
{
	m_state.activeFBO = (CachedFBOVk*)cfbo;
}

void* VulkanRenderer::texture_acquireTextureUploadBuffer(uint32 size)
{
	return memoryManager->TextureUploadBufferAcquire(size);
}

void VulkanRenderer::texture_releaseTextureUploadBuffer(uint8* mem)
{
	memoryManager->TextureUploadBufferRelease(mem);
}

TextureDecoder* VulkanRenderer::texture_chooseDecodedFormat(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, uint32 width, uint32 height)
{
	FormatInfoVK texFormatInfo{};
	GetTextureFormatInfoVK(format, isDepth, dim, width, height, &texFormatInfo);
	return texFormatInfo.decoder;
}

void VulkanRenderer::ReleaseDestructibleObject(VKRDestructibleObject* destructibleObject)
{
	// destroy immediately if possible
	if (destructibleObject->canDestroy())
	{
		delete destructibleObject;
		return;
	}
	// otherwise put on queue
	m_spinlockDestructionQueue.lock();
	m_destructionQueue.emplace_back(destructibleObject);
	m_spinlockDestructionQueue.unlock();
}

void VulkanRenderer::ProcessDestructionQueue()
{
	m_spinlockDestructionQueue.lock();
	for (auto it = m_destructionQueue.begin(); it != m_destructionQueue.end();)
	{
		if ((*it)->canDestroy())
		{
			delete (*it);
			it = m_destructionQueue.erase(it);
			continue;
		}
		++it;
	}
	m_spinlockDestructionQueue.unlock();
}

void VulkanRenderer::DrainDestructionQueueForShutdown() noexcept
{
	while (!m_destructionQueue.empty())
	{
		const size_t beforeSize = m_destructionQueue.size();
		try
		{
			ProcessDestructionQueue();
		}
		catch (const std::exception& ex)
		{
			try
			{
				cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring destruction queue error: {}", ex.what());
			}
			catch (...)
			{
			}
			break;
		}
		catch (...)
		{
			try
			{
				cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: ignoring unknown destruction queue error");
			}
			catch (...)
			{
			}
			break;
		}
		if (m_destructionQueue.size() == beforeSize)
		{
			try
			{
				cemuLog_log(LogType::Force, "VulkanRenderer::~VulkanRenderer: {} object(s) remained in destruction queue with active references; stopping drain", beforeSize);
			}
			catch (...)
			{
			}
			break;
		}
	}
}

VkDescriptorSetInfo::~VkDescriptorSetInfo()
{
	for (auto& it : list_referencedViews)
		it->RemoveDescriptorSetReference(this);
	// unregister
	auto r = pipeline_info->GetDescriptorSetCache(shaderType).erase(stateHash);
	cemu_assert_debug(r == 1);
	// update global stats
	performanceMonitor.vk.numDescriptorSamplerTextures.decrement(statsNumSamplerTextures);
	performanceMonitor.vk.numDescriptorDynUniformBuffers.decrement(statsNumDynUniformBuffers);
	performanceMonitor.vk.numDescriptorStorageBuffers.decrement(statsNumStorageBuffers);

	auto renderer = VulkanRenderer::GetInstance();
	renderer->ReleaseDestructibleObject(m_vkObjDescriptorSet);
	m_vkObjDescriptorSet = nullptr;
}

void VulkanRenderer::texture_clearSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex)
{
	if (mipIndex >= hostTexture->maxPossibleMipLevels)
		return;
	draw_endRenderPass();
	auto vkTexture = (LatteTextureVk*)hostTexture;
	if (vkTexture->isDepth)
		texture_clearDepthSlice(hostTexture, sliceIndex, mipIndex, true, vkTexture->hasStencil, 0.0f, 0);
	else
	{
		cemu_assert_debug(vkTexture->dim != Latte::E_DIM::DIM_3D);
		ClearColorImage(vkTexture, sliceIndex, mipIndex, { 0,0,0,0 }, vkTexture->GetDefaultLayout());
	}
}

void VulkanRenderer::texture_clearColorSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a)
{
	auto vkTexture = (LatteTextureVk*)hostTexture;
	if(vkTexture->dim == Latte::E_DIM::DIM_3D)
	{
		cemu_assert_unimplemented();
	}
	auto sanitizeClearChannel = [](float v) noexcept -> float {
		return std::isfinite(v) ? v : 0.0f;
	};
	const VkClearColorValue clearColor = { { sanitizeClearChannel(r), sanitizeClearChannel(g), sanitizeClearChannel(b), sanitizeClearChannel(a) } };
	ClearColorImage(vkTexture, sliceIndex, mipIndex, clearColor, vkTexture->GetDefaultLayout());
}

void VulkanRenderer::texture_clearDepthSlice(LatteTexture* hostTexture, uint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue)
{
	draw_endRenderPass(); // vkCmdClearDepthStencilImage must not be inside renderpass

	auto vkTexture = (LatteTextureVk*)hostTexture;

	VkImageAspectFlags imageAspect = vkTexture->GetImageAspect();

	VkImageAspectFlags aspectMask = 0;
	if (clearDepth && (imageAspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0)
		aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
	if (clearStencil && (imageAspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0)
		aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;

	auto imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	VkImageSubresourceLayers subresourceRange{};
	subresourceRange.aspectMask = vkTexture->GetImageAspect();
	subresourceRange.mipLevel = mipIndex;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;
	barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE, ANY_TRANSFER>(vkTexture, subresourceRange, VK_IMAGE_LAYOUT_GENERAL);

	VkClearDepthStencilValue depthStencilValue{};
	depthStencilValue.depth = depthValue;
	depthStencilValue.stencil = stencilValue;

	VkImageSubresourceRange range{};
	range.baseMipLevel = mipIndex;
	range.levelCount = 1;
	range.baseArrayLayer = sliceIndex;
	range.layerCount = 1;

	range.aspectMask = aspectMask;

	vkCmdClearDepthStencilImage(m_state.currentCommandBuffer, imageObj->m_image, VK_IMAGE_LAYOUT_GENERAL, &depthStencilValue, 1, &range);

	barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, subresourceRange, vkTexture->GetDefaultLayout());
}

void VulkanRenderer::texture_loadSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize)
{
	if (mipIndex >= hostTexture->maxPossibleMipLevels)
		return;
	auto vkTexture = (LatteTextureVk*)hostTexture;
	auto vkImageObj = vkTexture->GetImageObj();
	vkImageObj->flagForCurrentCommandBuffer();

	draw_endRenderPass();

	VkMemoryRequirements memRequirements;
	vkGetImageMemoryRequirements(m_logicalDevice, vkImageObj->m_image, &memRequirements);

	uint32 uploadSize = compressedImageSize;// memRequirements.size;
	uint32 uploadAlignment = memRequirements.alignment;

	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();

	auto uploadResv = vkMemAllocator.AllocateBufferMemory(uploadSize, uploadAlignment);
	memcpy(uploadResv.memPtr, pixelData, compressedImageSize);
	vkMemAllocator.FlushReservation(uploadResv);

	FormatInfoVK texFormatInfo;
	GetTextureFormatInfoVK(hostTexture->format, hostTexture->isDepth, hostTexture->dim, 0, 0, &texFormatInfo);

	bool is3DTexture = hostTexture->Is3DTexture();

	VkImageSubresourceLayers barrierSubresourceRange{};
	barrierSubresourceRange.aspectMask = texFormatInfo.vkImageAspect;
	barrierSubresourceRange.mipLevel = mipIndex;
	barrierSubresourceRange.baseArrayLayer = is3DTexture ? 0 : sliceIndex;
	barrierSubresourceRange.layerCount = 1;
	barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE | HOST_WRITE, ANY_TRANSFER>(vkTexture, barrierSubresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	VkBufferImageCopy imageRegion[2]{};
	sint32 imageRegionCount = 0;
	if (texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_COLOR_BIT || texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_DEPTH_BIT)
	{
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;
		imageRegion[0].imageOffset.z = is3DTexture ? sliceIndex : 0;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = texFormatInfo.vkImageAspect;
		imageRegion[0].imageSubresource.baseArrayLayer = is3DTexture ? 0 : sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;
		imageRegionCount = 1;
	}
	else if (texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_DEPTH_BIT)
	{
		if (is3DTexture)
			cemu_assert_debug(false);

		// depth only copy
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		imageRegion[0].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;

		imageRegionCount = 1;
	}
	else if (texFormatInfo.vkImageAspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
	{
		if (is3DTexture)
			cemu_assert_debug(false);

		// depth copy
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		imageRegion[0].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;

		// stencil copy
		imageRegion[1].bufferOffset = uploadResv.bufferOffset;
		imageRegion[1].imageExtent.width = width;
		imageRegion[1].imageExtent.height = height;
		imageRegion[1].imageExtent.depth = 1;

		imageRegion[1].imageSubresource.mipLevel = mipIndex;
		imageRegion[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
		imageRegion[1].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[1].imageSubresource.layerCount = 1;

		imageRegionCount = 2;
	}
	else
		cemu_assert_debug(false);

	vkCmdCopyBufferToImage(m_state.currentCommandBuffer, uploadResv.vkBuffer, vkImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, imageRegionCount, imageRegion);

	barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, barrierSubresourceRange, vkTexture->GetDefaultLayout());
}

LatteTexture* VulkanRenderer::texture_createTextureEx(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels,
	uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth)
{
	return new LatteTextureVk(this, dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth);
}

void VulkanRenderer::texture_setLatteTexture(LatteTextureView* textureView, uint32 textureUnit)
{
	m_state.boundTexture[textureUnit] = static_cast<LatteTextureViewVk*>(textureView);
}

void VulkanRenderer::texture_copyImageSubData(LatteTexture* src, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice, LatteTexture* dst, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth)
{
	LatteTextureVk* srcVk = static_cast<LatteTextureVk*>(src);
	LatteTextureVk* dstVk = static_cast<LatteTextureVk*>(dst);

	draw_endRenderPass(); // vkCmdCopyImage must be called outside of a renderpass

	VKRObjectTexture* srcVkObj = srcVk->GetImageObj();
	VKRObjectTexture* dstVkObj = dstVk->GetImageObj();
	srcVkObj->flagForCurrentCommandBuffer();
	dstVkObj->flagForCurrentCommandBuffer();

	VkImageCopy region{};
	region.srcOffset.x = effectiveSrcX;
	region.srcOffset.y = effectiveSrcY;
	region.dstOffset.x = effectiveDstX;
	region.dstOffset.y = effectiveDstY;
	region.extent.width = effectiveCopyWidth;
	region.extent.height = effectiveCopyHeight;
	region.extent.depth = 1;

	if (src->Is3DTexture())
	{
		region.srcOffset.z = srcSlice;
		region.extent.depth = srcDepth;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount = 1;
	}
	else
	{
		region.srcOffset.z = 0;
		region.extent.depth = 1;
		region.srcSubresource.baseArrayLayer = srcSlice;
		region.srcSubresource.layerCount = srcDepth;
	}

	if (dst->Is3DTexture())
	{
		region.dstOffset.z = dstSlice;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount = 1;
	}
	else
	{
		region.dstOffset.z = 0;
		region.dstSubresource.baseArrayLayer = dstSlice;
		region.dstSubresource.layerCount = srcDepth;
	}

	region.srcSubresource.mipLevel = srcMip;
	region.srcSubresource.aspectMask = srcVk->GetImageAspect();

	region.dstSubresource.mipLevel = dstMip;
	region.dstSubresource.aspectMask = dstVk->GetImageAspect();

	bool srcIsCompressed = Latte::IsCompressedFormat(srcVk->format);
	bool dstIsCompressed = Latte::IsCompressedFormat(dstVk->format);

	if (!srcIsCompressed && dstIsCompressed)
	{
		// handle the special case where the destination is compressed and not a multiple of the texel size (4)
		sint32 mipWidth = std::max(dst->width >> dstMip, 1);
		sint32 mipHeight = std::max(dst->height >> dstMip, 1);

		if (mipWidth < 4 || mipHeight < 4)
		{
			cemuLog_logDebug(LogType::Force, "vkCmdCopyImage - blocked copy for unsupported uncompressed->compressed copy with dst smaller than 4x4");
			return;
		}
	}

	// make sure all write operations to the src image have finished
	barrier_image<SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER>(srcVk, region.srcSubresource, VK_IMAGE_LAYOUT_GENERAL);
	// make sure all read and write operations to the dst image have finished
	barrier_image<SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER>(dstVk, region.dstSubresource, VK_IMAGE_LAYOUT_GENERAL);

	vkCmdCopyImage(m_state.currentCommandBuffer, srcVkObj->m_image, VK_IMAGE_LAYOUT_GENERAL, dstVkObj->m_image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);

	// make sure the transfer is finished before the image is read or written
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(srcVk, region.srcSubresource, srcVk->GetDefaultLayout());
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(dstVk, region.dstSubresource, dstVk->GetDefaultLayout());
}

LatteTextureReadbackInfo* VulkanRenderer::texture_createReadback(LatteTextureView* textureView)
{
	auto* result = new LatteTextureReadbackInfoVk(m_logicalDevice, textureView);
	const uint32 linearImageSize = result->GetImageSize();
	if (linearImageSize == 0)
	{
		delete result;
		return nullptr;
	}

	const uint32 uploadSize = linearImageSize;
	const uint32 uploadAlignment = 256; // todo - use Vk optimalBufferCopyOffsetAlignment
	m_textureReadbackBufferWriteIndex = (m_textureReadbackBufferWriteIndex + uploadAlignment - 1) & ~(uploadAlignment - 1);

	if ((m_textureReadbackBufferWriteIndex + uploadSize + 256) > TEXTURE_READBACK_SIZE)
	{
		m_textureReadbackBufferWriteIndex = 0;
	}

	const uint32 uploadBufferOffset = m_textureReadbackBufferWriteIndex;
	m_textureReadbackBufferWriteIndex += uploadSize;

	result->SetBuffer(m_textureReadbackBuffer, m_textureReadbackBufferPtr, uploadBufferOffset);

	return result;
}

uint32 s_vkCurrentUniqueId = 0;

uint64 VulkanRenderer::GenUniqueId()
{
	s_vkCurrentUniqueId++;
	return s_vkCurrentUniqueId;
}

void VulkanRenderer::streamout_setupXfbBuffer(uint32 bufferIndex, sint32 ringBufferOffset, uint32 rangeAddr, uint32 rangeSize)
{
	VkDeviceSize tfBufferOffset = ringBufferOffset;
	m_streamoutState.buffer[bufferIndex].enabled = true;
	m_streamoutState.buffer[bufferIndex].ringBufferOffset = ringBufferOffset;
}

void VulkanRenderer::streamout_begin()
{
}

void VulkanRenderer::streamout_rendererFinishDrawcall()
{
	m_streamoutState.buffer[0].enabled = false;
	m_streamoutState.buffer[1].enabled = false;
	m_streamoutState.buffer[2].enabled = false;
	m_streamoutState.buffer[3].enabled = false;
}

void VulkanRenderer::buffer_bindVertexBuffers(std::span<BindBufferParam> bindings)
{
	cemu_assert_debug(!m_useHostMemoryForCache);
	VkBuffer buffer = m_bufferCache;
	for (auto& binding : bindings)
	{
		if (m_state.currentVertexBinding[binding.index].offset == binding.bindOffset)
			continue;
		m_state.currentVertexBinding[binding.index].offset = binding.bindOffset;
		VkDeviceSize bindOffset = binding.bindOffset;
		vkCmdBindVertexBuffers(m_state.currentCommandBuffer, binding.index, 1, &buffer, &bindOffset);
	}
}

void VulkanRenderer::buffer_bindVertexStrideWorkaroundBuffer(VkBuffer fixedBuffer, uint32 offset, uint32 bufferIndex, uint32 size)
{
	cemu_assert_debug(bufferIndex < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS);
	m_state.currentVertexBinding[bufferIndex].offset = 0xFFFFFFFF;
	VkBuffer attrBuffer = fixedBuffer;
	VkDeviceSize attrOffset = offset;
	vkCmdBindVertexBuffers(m_state.currentCommandBuffer, bufferIndex, 1, &attrBuffer, &attrOffset);
}

std::pair<VkBuffer, uint32> VulkanRenderer::buffer_genStrideWorkaroundVertexBuffer(MPTR buffer, uint32 size, uint32 oldStride)
{
	cemu_assert_debug(oldStride % 4 != 0);

	std::span<uint8> old_buffer{memory_getPointerFromPhysicalOffset(buffer), size};

	//new stride is the nearest multiple of 4
	uint32 newStride = oldStride + (4-(oldStride % 4));
	uint32 newSize = size / oldStride * newStride;

	auto new_buffer_alloc = memoryManager->getMetalStrideWorkaroundAllocator().AllocateBufferMemory(newSize, 128);

	std::span<uint8> new_buffer{new_buffer_alloc.memPtr, new_buffer_alloc.size};

	for(size_t elem = 0; elem < size / oldStride; elem++)
	{
		memcpy(&new_buffer[elem * newStride], &old_buffer[elem * oldStride], oldStride);
	}
	return {new_buffer_alloc.vkBuffer, new_buffer_alloc.bufferOffset};
}

void VulkanRenderer::buffer_bindUniformBuffer(LatteConst::ShaderType shaderType, uint32 bufferIndex, uint32 offset, uint32 size)
{
	cemu_assert_debug(!m_useHostMemoryForCache);
	cemu_assert_debug(bufferIndex < 16);
	switch (shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferOffset[bufferIndex] = offset;
		break;
	case LatteConst::ShaderType::Geometry:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferOffset[bufferIndex] = offset;
		break;
	case LatteConst::ShaderType::Pixel:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferOffset[bufferIndex] = offset;
		break;
	default:
		cemu_assert_debug(false);
	}
}

void VulkanRenderer::bufferCache_init(const sint32 bufferSize)
{
	m_importedMemBaseAddress = 0x10000000;
	size_t hostAllocationSize = 0x40000000ull;
	// todo - get size of allocation
	/*
	bool configUseHostMemory = false; // todo - replace this with a config option
	m_useHostMemoryForCache = false;
	if (m_featureControl.deviceExtensions.external_memory_host && configUseHostMemory)
	{
		m_useHostMemoryForCache = memoryManager->CreateBufferFromHostMemory(memory_getPointerFromVirtualOffset(m_importedMemBaseAddress), hostAllocationSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, m_importedMem, m_importedMemMemory);
		if (!m_useHostMemoryForCache)
		{
			cemuLog_log(LogType::Force, "Unable to import host memory to Vulkan buffer. Use default cache system instead");
		}
	}
	*/
	if(!m_useHostMemoryForCache)
		memoryManager->CreateBuffer(bufferSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, m_bufferCache, m_bufferCacheMemory);
}

void VulkanRenderer::bufferCache_upload(uint8* buffer, sint32 size, uint32 bufferOffset)
{
	draw_endRenderPass();

	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();

	auto uploadResv = vkMemAllocator.AllocateBufferMemory(size, 256);
	memcpy(uploadResv.memPtr, buffer, size);

	vkMemAllocator.FlushReservation(uploadResv);

	barrier_bufferRange<ANY_TRANSFER | HOST_WRITE, ANY_TRANSFER,
		BUFFER_SHADER_READ, TRANSFER_WRITE>(
			uploadResv.vkBuffer, uploadResv.bufferOffset, uploadResv.size, // make sure any in-flight transfers are completed
			m_bufferCache, bufferOffset, size); // make sure all reads are completed before we overwrite the data

	VkBufferCopy region;
	region.srcOffset = uploadResv.bufferOffset;
	region.dstOffset = bufferOffset;
	region.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, uploadResv.vkBuffer, m_bufferCache, 1, &region);

	barrier_sequentializeTransfer();
}

void VulkanRenderer::bufferCache_copy(uint32 srcOffset, uint32 dstOffset, uint32 size)
{
	cemu_assert_debug(!m_useHostMemoryForCache);
	draw_endRenderPass();

	barrier_sequentializeTransfer();

	bool isOverlapping = (srcOffset + size) > dstOffset && (srcOffset) < (dstOffset + size);
	cemu_assert_debug(!isOverlapping);

	VkBufferCopy bufferCopy{};
	bufferCopy.srcOffset = srcOffset;
	bufferCopy.dstOffset = dstOffset;
	bufferCopy.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_bufferCache, m_bufferCache, 1, &bufferCopy);

	barrier_sequentializeTransfer();
}

void VulkanRenderer::bufferCache_copyStreamoutToMainBuffer(uint32 srcOffset, uint32 dstOffset, uint32 size)
{
	draw_endRenderPass();

	VkBuffer dstBuffer;
	if (m_useHostMemoryForCache)
	{
		// in host memory mode, dstOffset is physical address instead of cache address
		dstBuffer = m_importedMem;
		dstOffset -= m_importedMemBaseAddress;
	}
	else
		dstBuffer = m_bufferCache;

	barrier_bufferRange<BUFFER_SHADER_WRITE, TRANSFER_READ,
		ANY_TRANSFER | BUFFER_SHADER_READ, TRANSFER_WRITE>(
			m_xfbRingBuffer, srcOffset, size, // wait for all writes to finish
			dstBuffer, dstOffset, size); // wait for all reads to finish

	barrier_sequentializeTransfer();

	VkBufferCopy bufferCopy{};
	bufferCopy.srcOffset = srcOffset;
	bufferCopy.dstOffset = dstOffset;
	bufferCopy.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_xfbRingBuffer, dstBuffer, 1, &bufferCopy);

	barrier_sequentializeTransfer();
}

void VulkanRenderer::AppendOverlayDebugInfo()
{
	ImGui::Text("--- Vulkan debug info ---");
	ImGui::Text("GfxPipelines   %u", performanceMonitor.vk.numGraphicPipelines.get());
	ImGui::Text("DescriptorSets %u", performanceMonitor.vk.numDescriptorSets.get());
	ImGui::Text("DS ImgSamplers %u", performanceMonitor.vk.numDescriptorSamplerTextures.get());
	ImGui::Text("DS DynUniform  %u", performanceMonitor.vk.numDescriptorDynUniformBuffers.get());
	ImGui::Text("DS StorageBuf  %u", performanceMonitor.vk.numDescriptorStorageBuffers.get());
	ImGui::Text("Images         %u", performanceMonitor.vk.numImages.get());
	ImGui::Text("ImageView      %u", performanceMonitor.vk.numImageViews.get());
	ImGui::Text("ImageSampler   %u", performanceMonitor.vk.numSamplers.get());
	ImGui::Text("RenderPass     %u", performanceMonitor.vk.numRenderPass.get());
	ImGui::Text("Framebuffer    %u", performanceMonitor.vk.numFramebuffer.get());
	m_spinlockDestructionQueue.lock();
	ImGui::Text("DestructionQ   %u", (unsigned int)m_destructionQueue.size());
	m_spinlockDestructionQueue.unlock();


	ImGui::Text("BeginRP/f      %u", performanceMonitor.vk.numBeginRenderpassPerFrame.get());
	ImGui::Text("Barriers/f     %u", performanceMonitor.vk.numDrawBarriersPerFrame.get());
	ImGui::Text("--- Cache debug info ---");

	uint32 bufferCacheHeapSize = 0;
	uint32 bufferCacheAllocationSize = 0;
	uint32 bufferCacheNumAllocations = 0;

	LatteBufferCache_getStats(bufferCacheHeapSize, bufferCacheAllocationSize, bufferCacheNumAllocations);

	ImGui::Text("Buffer");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Allocs: %u", (uint32)(bufferCacheAllocationSize + 1023) / 1024, ((uint32)bufferCacheHeapSize + 1023) / 1024, (uint32)bufferCacheNumAllocations);

	uint32 numBuffers;
	size_t totalSize, freeSize;

	memoryManager->getStagingAllocator().GetStats(numBuffers, totalSize, freeSize);
	ImGui::Text("Staging");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Buffers: %u", ((uint32)(totalSize - freeSize) + 1023) / 1024, ((uint32)totalSize + 1023) / 1024, (uint32)numBuffers);

	memoryManager->GetIndexAllocator().GetStats(numBuffers, totalSize, freeSize);
	ImGui::Text("Index");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Buffers: %u", ((uint32)(totalSize - freeSize) + 1023) / 1024, ((uint32)totalSize + 1023) / 1024, (uint32)numBuffers);

	ImGui::Text("--- Tex heaps ---");
	memoryManager->appendOverlayHeapDebugInfo();
}

void VKRDestructibleObject::flagForCurrentCommandBuffer()
{
	m_lastCmdBufferId = VulkanRenderer::GetInstance()->GetCurrentCommandBufferId();
}

bool VKRDestructibleObject::canDestroy()
{
	if (m_refCount > 0)
		return false;
	return VulkanRenderer::GetInstance()->HasCommandBufferFinished(m_lastCmdBufferId);
}

VKRObjectTexture::VKRObjectTexture()
{
	performanceMonitor.vk.numImages.increment();
}

VKRObjectTexture::~VKRObjectTexture()
{
	auto vkr = VulkanRenderer::GetInstance();
	if (m_allocation)
	{
		vkr->GetMemoryManager()->imageMemoryFree(m_allocation);
		m_allocation = nullptr;
	}
	if (m_image)
		vkDestroyImage(vkr->GetLogicalDevice(), m_image, nullptr);
	performanceMonitor.vk.numImages.decrement();
}

VKRObjectTextureView::VKRObjectTextureView(VKRObjectTexture* tex, VkImageView view)
{
	m_textureImageView = view;
	this->addRef(tex);
	performanceMonitor.vk.numImageViews.increment();
}

VKRObjectTextureView::~VKRObjectTextureView()
{
	auto logicalDevice = VulkanRenderer::GetInstance()->GetLogicalDevice();
	if (m_textureDefaultSampler[0] != VK_NULL_HANDLE)
		vkDestroySampler(logicalDevice, m_textureDefaultSampler[0], nullptr);
	if (m_textureDefaultSampler[1] != VK_NULL_HANDLE)
		vkDestroySampler(logicalDevice, m_textureDefaultSampler[1], nullptr);
	vkDestroyImageView(logicalDevice, m_textureImageView, nullptr);
	performanceMonitor.vk.numImageViews.decrement();
}

static uint64 CalcHashSamplerCreateInfo(const VkSamplerCreateInfo& info)
{
	uint64 h = 0xcbf29ce484222325ULL;
	auto fnvHashCombine = [](uint64_t &h, auto val) {
		using T = decltype(val);
		static_assert(sizeof(T) <= 8);
		uint64_t val64 = 0;
		std::memcpy(&val64, &val, sizeof(val));
		h ^= val64;
		h *= 0x100000001b3ULL;
	};
	cemu_assert_debug(info.sType == VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
	fnvHashCombine(h, info.flags);
	fnvHashCombine(h, info.magFilter);
	fnvHashCombine(h, info.minFilter);
	fnvHashCombine(h, info.mipmapMode);
	fnvHashCombine(h, info.addressModeU);
	fnvHashCombine(h, info.addressModeV);
	fnvHashCombine(h, info.addressModeW);
	fnvHashCombine(h, info.mipLodBias);
	fnvHashCombine(h, info.anisotropyEnable);
	if(info.anisotropyEnable == VK_TRUE)
		fnvHashCombine(h, info.maxAnisotropy);
	fnvHashCombine(h, info.compareEnable);
	if(info.compareEnable == VK_TRUE)
		fnvHashCombine(h, info.compareOp);
	fnvHashCombine(h, info.minLod);
	fnvHashCombine(h, info.maxLod);
	fnvHashCombine(h, info.borderColor);
	fnvHashCombine(h, info.unnormalizedCoordinates);
	// handle custom border color
	VkBaseOutStructure* ext = (VkBaseOutStructure*)info.pNext;
	while(ext)
	{
		if(ext->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT)
		{
			auto* extInfo = (VkSamplerCustomBorderColorCreateInfoEXT*)ext;
			fnvHashCombine(h, extInfo->customBorderColor.uint32[0]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[1]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[2]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[3]);
		}
		else
		{
			cemu_assert_unimplemented();
		}
		ext = ext->pNext;
	}
	return h;
}

std::unordered_map<uint64, VKRObjectSampler*> VKRObjectSampler::s_samplerCache;

VKRObjectSampler::VKRObjectSampler(VkSamplerCreateInfo* samplerInfo)
{
	auto* vulkanRenderer = VulkanRenderer::GetInstance();
	if (vkCreateSampler(vulkanRenderer->GetLogicalDevice(), samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
		vulkanRenderer->UnrecoverableError("Failed to create texture sampler");
	performanceMonitor.vk.numSamplers.increment();
	m_hash = CalcHashSamplerCreateInfo(*samplerInfo);
}

VKRObjectSampler::~VKRObjectSampler()
{
	vkDestroySampler(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_sampler, nullptr);
	performanceMonitor.vk.numSamplers.decrement();
	// remove from cache
	auto it = s_samplerCache.find(m_hash);
	if(it != s_samplerCache.end())
		s_samplerCache.erase(it);
}

void VKRObjectSampler::RefCountReachedZero()
{
	VulkanRenderer::GetInstance()->ReleaseDestructibleObject(this);
}

VKRObjectSampler* VKRObjectSampler::GetOrCreateSampler(VkSamplerCreateInfo* samplerInfo)
{
	auto* vulkanRenderer = VulkanRenderer::GetInstance();
	uint64 hash = CalcHashSamplerCreateInfo(*samplerInfo);
	auto it = s_samplerCache.find(hash);
	if (it != s_samplerCache.end())
	{
		auto* sampler = it->second;
		return sampler;
	}
	auto* sampler = new VKRObjectSampler(samplerInfo);
	s_samplerCache[hash] = sampler;
	return sampler;
}

void VKRObjectSampler::DestroyCache()
{
	// assuming all other objects which depend on vkSampler are destroyed, this cache should also have been emptied already
	// but just to be sure lets still clear the cache
	cemu_assert_debug(s_samplerCache.empty());
	for(auto& sampler : s_samplerCache)
	{
		cemu_assert_debug(sampler.second->m_refCount == 0);
		delete sampler.second;
	}
	s_samplerCache.clear();
}

VKRObjectRenderPass::VKRObjectRenderPass(AttachmentInfo_t& attachmentInfo, sint32 colorAttachmentCount)
{
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();
	bool useAttachmentFeedbackLoop = vkRenderer->UseAttachmentFeedbackLoop();
	VkImageLayout attachmentLayout = useAttachmentFeedbackLoop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL;

	// generate helper hash for pipeline state
	uint64 stateHash = 0;
	for (int i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
	{
		if (attachmentInfo.colorAttachment[i].isPresent || attachmentInfo.colorAttachment[i].viewObj)
		{
			stateHash += attachmentInfo.colorAttachment[i].format + i * 31;
			stateHash = std::rotl<uint64>(stateHash, 7);
		}
	}
	if (attachmentInfo.depthAttachment.isPresent || attachmentInfo.depthAttachment.viewObj)
	{
		stateHash += attachmentInfo.depthAttachment.format;
		stateHash = std::rotl<uint64>(stateHash, 7);
	}
	m_hashForPipeline = stateHash;

	// setup Vulkan renderpass
	std::vector<VkAttachmentDescription> attachments_descriptions;
	std::array<VkAttachmentReference, Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS> color_attachments_references{};
	cemu_assert(colorAttachmentCount <= color_attachments_references.size());
	sint32 numColorAttachments = 0;
	for (int i = 0; i < 8; ++i)
	{
		if (attachmentInfo.colorAttachment[i].viewObj == nullptr && attachmentInfo.colorAttachment[i].isPresent == false)
		{
			color_attachments_references[i].attachment = VK_ATTACHMENT_UNUSED;
			m_colorAttachmentFormat[i] = VK_FORMAT_UNDEFINED;
			continue;
		}
		m_colorAttachmentFormat[i] = attachmentInfo.colorAttachment[i].format;

		color_attachments_references[i].attachment = (uint32)attachments_descriptions.size();
		color_attachments_references[i].layout = attachmentLayout;

		VkAttachmentDescription entry{};
		entry.format = attachmentInfo.colorAttachment[i].format;
		entry.samples = VK_SAMPLE_COUNT_1_BIT;
		entry.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		entry.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		entry.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		entry.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		entry.initialLayout = attachmentLayout;
		entry.finalLayout = attachmentLayout;
		attachments_descriptions.emplace_back(entry);

		numColorAttachments = i + 1;
	}

	VkAttachmentReference depth_stencil_attachments_references{};
	bool hasDepthStencilAttachment = false;
	if (attachmentInfo.depthAttachment.viewObj == nullptr && attachmentInfo.depthAttachment.isPresent == false)
	{
		depth_stencil_attachments_references.attachment = VK_ATTACHMENT_UNUSED;
		m_depthAttachmentFormat = VK_FORMAT_UNDEFINED;
	}
	else
	{
		hasDepthStencilAttachment = true;
		depth_stencil_attachments_references.attachment = (uint32)attachments_descriptions.size();
		depth_stencil_attachments_references.layout = attachmentLayout;
		m_depthAttachmentFormat = attachmentInfo.depthAttachment.format;

		VkAttachmentDescription entry{};
		entry.format = attachmentInfo.depthAttachment.format;
		entry.samples = VK_SAMPLE_COUNT_1_BIT;
		entry.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		entry.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		if (attachmentInfo.depthAttachment.hasStencil)
		{
			entry.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			entry.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
		}
		else
		{
			entry.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			entry.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		}
		entry.initialLayout = attachmentLayout;
		entry.finalLayout = attachmentLayout;
		attachments_descriptions.emplace_back(entry);
	}

	// todo - use numColorAttachments instead of .size() or colorAttachmentCount (needs adjusting in many places)

	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = colorAttachmentCount;
	subpass.pColorAttachments = color_attachments_references.data();
	subpass.inputAttachmentCount = 0;
	subpass.pInputAttachments = nullptr;
	subpass.pDepthStencilAttachment = &depth_stencil_attachments_references;

	VkRenderPassCreateInfo renderPassInfo{};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.attachmentCount = (uint32)attachments_descriptions.size();
	renderPassInfo.pAttachments = attachments_descriptions.data();
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;

	VkSubpassDependency feedbackLoopDependency{};
	if (useAttachmentFeedbackLoop)
	{
		feedbackLoopDependency.srcSubpass = 0;
		feedbackLoopDependency.dstSubpass = 0;
		feedbackLoopDependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;
		renderPassInfo.pDependencies = &feedbackLoopDependency;
		renderPassInfo.dependencyCount = 1;
	}
	else
	{
		renderPassInfo.pDependencies = nullptr;
		renderPassInfo.dependencyCount = 0;
	}
	// before Cemu 1.25.5 we used zero here, which means implicit synchronization. For 1.25.5 it was changed to 2 (using the subpass dependencies above)
	// Reverted this again to zero for Cemu 1.25.5b as the performance cost is just too high. Manual synchronization is preferred
	// as of Cemu 2.7 we are now using VK_EXT_attachment_feedback_loop_layout with a matching renderpass dependency if supported. Otherwise we are falling back to the above

	if (vkCreateRenderPass(vkRenderer->GetLogicalDevice(), &renderPassInfo, nullptr, &m_renderPass) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Vulkan-Error: Failed to create render pass");
		throw std::runtime_error("failed to create render pass!");
	}

	// track references
	for (int i = 0; i < 8; ++i)
	{
		if (attachmentInfo.colorAttachment[i].viewObj)
			addRef(attachmentInfo.colorAttachment[i].viewObj);
	}
	if (attachmentInfo.depthAttachment.viewObj)
		addRef(attachmentInfo.depthAttachment.viewObj);
	performanceMonitor.vk.numRenderPass.increment();
}

VKRObjectRenderPass::~VKRObjectRenderPass()
{
	if (m_renderPass != VK_NULL_HANDLE)
		vkDestroyRenderPass(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_renderPass, nullptr);
	performanceMonitor.vk.numRenderPass.decrement();
}

VKRObjectFramebuffer::VKRObjectFramebuffer(VKRObjectRenderPass* renderPass, std::span<VKRObjectTextureView*> attachments, Vector2i size)
{
	// convert VKRObjectTextureView* array to vkImageView array
	std::array<VkImageView, 16> attachmentViews;
	cemu_assert(attachments.size() < attachmentViews.size());
	for (size_t i = 0; i < attachments.size(); i++)
		attachmentViews[i] = attachments[i]->m_textureImageView;

	VkFramebufferCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	createInfo.pAttachments = attachmentViews.data();
	createInfo.attachmentCount = attachments.size();
	createInfo.renderPass = renderPass->m_renderPass;
	createInfo.layers = 1;
	createInfo.width = size.x;
	createInfo.height = size.y;
	if (vkCreateFramebuffer(VulkanRenderer::GetInstance()->GetLogicalDevice(), &createInfo, nullptr, &m_frameBuffer) != VK_SUCCESS)
		throw std::runtime_error("failed to create framebuffer!");

	// track refs
	this->addRef(renderPass);
	for (auto& itr : attachments)
		this->addRef(itr);

	performanceMonitor.vk.numFramebuffer.increment();
}

VKRObjectFramebuffer::~VKRObjectFramebuffer()
{
	if (m_frameBuffer != VK_NULL_HANDLE)
		vkDestroyFramebuffer(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_frameBuffer, nullptr);
	performanceMonitor.vk.numFramebuffer.decrement();
}

VKRObjectPipeline::VKRObjectPipeline()
{
}

void VKRObjectPipeline::SetPipeline(VkPipeline newPipeline)
{
	if (m_pipeline == newPipeline)
		return;
	cemu_assert_debug(m_pipeline == VK_NULL_HANDLE); // replacing an already assigned pipeline is not intended
	if(m_pipeline == VK_NULL_HANDLE && newPipeline != VK_NULL_HANDLE)
		performanceMonitor.vk.numGraphicPipelines.increment();
	else if(m_pipeline != VK_NULL_HANDLE && newPipeline == VK_NULL_HANDLE)
		performanceMonitor.vk.numGraphicPipelines.decrement();
	m_pipeline = newPipeline;
}

VKRObjectPipeline::~VKRObjectPipeline()
{
	auto vkr = VulkanRenderer::GetInstance();
	if (m_pipeline != VK_NULL_HANDLE)
	{
		vkDestroyPipeline(vkr->GetLogicalDevice(), m_pipeline, nullptr);
		performanceMonitor.vk.numGraphicPipelines.decrement();
	}
	if (m_vertexDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_vertexDSL, nullptr);
	if (m_pixelDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_pixelDSL, nullptr);
	if (m_geometryDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_geometryDSL, nullptr);
	if (m_pipelineLayout != VK_NULL_HANDLE)
		vkDestroyPipelineLayout(vkr->GetLogicalDevice(), m_pipelineLayout, nullptr);
}

VKRObjectDescriptorSet::VKRObjectDescriptorSet()
{
	performanceMonitor.vk.numDescriptorSets.increment();
}

VKRObjectDescriptorSet::~VKRObjectDescriptorSet()
{
	auto vkr = VulkanRenderer::GetInstance();
	if (vkr->GetLogicalDevice() != VK_NULL_HANDLE && vkr->GetDescriptorPool() != VK_NULL_HANDLE && descriptorSet != VK_NULL_HANDLE)
		vkFreeDescriptorSets(vkr->GetLogicalDevice(), vkr->GetDescriptorPool(), 1, &descriptorSet);
	performanceMonitor.vk.numDescriptorSets.decrement();
}
