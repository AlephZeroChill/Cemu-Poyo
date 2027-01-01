#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanGplCache.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "util/helpers/helpers.h"
#include <algorithm>
#include <chrono>

extern std::atomic_int g_compiling_pipelines;
extern std::atomic_int g_compiling_pipelines_async;

static bool IsVkIntegerColorFormat(VkFormat fmt)
{
	switch (fmt)
	{
	case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
	case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
	case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT:
	case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
	case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_B8G8R8A8_SINT:
	case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
	case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
	case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_SINT:
	case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
	case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
	case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
	case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT:
	case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
		return true;
	default:
		return false;
	}
}

static VkFormat GetVkVertexFormat(Latte::E_HWFMT format)
{
	switch (format)
	{
	case Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32_32:
		return VK_FORMAT_R32G32B32A32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32:
		return VK_FORMAT_R32G32B32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32:
		return VK_FORMAT_R32G32_UINT;
	case Latte::E_HWFMT::HWFMT_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32:
	case Latte::E_HWFMT::HWFMT_2_10_10_10:
		return VK_FORMAT_R32_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16_16_16:
		return VK_FORMAT_R16G16B16A16_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16_16:
		return VK_FORMAT_R16G16B16_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16:
		return VK_FORMAT_R16G16_UINT;
	case Latte::E_HWFMT::HWFMT_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16:
		return VK_FORMAT_R16_UINT;
	case Latte::E_HWFMT::HWFMT_8_8_8_8:
		return VK_FORMAT_R8G8B8A8_UINT;
	case Latte::E_HWFMT::HWFMT_8_8_8:
		return VK_FORMAT_R8G8B8_UINT;
	case Latte::E_HWFMT::HWFMT_8_8:
		return VK_FORMAT_R8G8_UINT;
	case Latte::E_HWFMT::HWFMT_8:
		return VK_FORMAT_R8_UINT;
	default:
		cemu_assert_debug(false);
		return VK_FORMAT_UNDEFINED;
	}
}

static VkBlendOp GplGetVkBlendOp(Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC combineFunc)
{
	switch (combineFunc)
	{
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::DST_PLUS_SRC: return VK_BLEND_OP_ADD;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::SRC_MINUS_DST: return VK_BLEND_OP_SUBTRACT;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::MIN_DST_SRC: return VK_BLEND_OP_MIN;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::MAX_DST_SRC: return VK_BLEND_OP_MAX;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::DST_MINUS_SRC: return VK_BLEND_OP_REVERSE_SUBTRACT;
	default: return VK_BLEND_OP_ADD;
	}
}

static VkBlendFactor GplGetVkBlendFactor(Latte::LATTE_CB_BLENDN_CONTROL::E_BLENDFACTOR factor)
{
	static const VkBlendFactor factors[] = {
		VK_BLEND_FACTOR_ZERO,
		VK_BLEND_FACTOR_ONE,
		VK_BLEND_FACTOR_SRC_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
		VK_BLEND_FACTOR_SRC_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		VK_BLEND_FACTOR_DST_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
		VK_BLEND_FACTOR_DST_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
		VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
		VK_BLEND_FACTOR_ZERO,
		VK_BLEND_FACTOR_ZERO,
		VK_BLEND_FACTOR_CONSTANT_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
		VK_BLEND_FACTOR_SRC1_COLOR,
		VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
		VK_BLEND_FACTOR_SRC1_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
		VK_BLEND_FACTOR_CONSTANT_ALPHA,
		VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
	};
	uint32 idx = (uint32)factor;
	return idx < std::size(factors) ? factors[idx] : VK_BLEND_FACTOR_ZERO;
}

static bool GplConsumesBlendConstants(VkBlendFactor f)
{
	return f == VK_BLEND_FACTOR_CONSTANT_COLOR ||
		f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
		f == VK_BLEND_FACTOR_CONSTANT_ALPHA ||
		f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
}

static uint64 MixHash(uint64 h, uint64 v)
{
	h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
	return h;
}

size_t VulkanGplCache::StageKeyHash::operator()(const StageKey& k) const noexcept
{
	uint64 h = MixHash(k.baseHash, k.auxHash);
	return (size_t)MixHash(h, k.flags);
}

size_t VulkanGplCache::ViKeyHash::operator()(const ViKey& k) const noexcept
{
	uint64 h = k.topologyClass;
	for (const auto& b : k.bindings)
		h = MixHash(h, ((uint64)b.binding << 32) | ((uint64)b.stride << 4) | b.inputRate);
	for (const auto& a : k.attribs)
		h = MixHash(MixHash(h, ((uint64)a.location << 32) | a.binding), ((uint64)a.format << 32) | a.offset);
	for (const auto& d : k.divisors)
		h = MixHash(h, ((uint64)d.binding << 32) | d.divisor);
	return (size_t)h;
}

size_t VulkanGplCache::FoKeyHash::operator()(const FoKey& k) const noexcept
{
	uint64 h = ((uint64)k.colorCount << 32) | ((uint64)k.logicOpEnable << 16) | k.logicOp;
	h = MixHash(h, ((uint64)k.depthFormat << 32) | k.stencilFormat);
	for (uint32 i = 0; i < k.colorCount && i < 8; i++)
	{
		h = MixHash(h, k.colorFormats[i]);
		const auto& b = k.blends[i];
		uint64 bv = (uint64)b.blendEnable | ((uint64)b.colorWriteMask << 8) | ((uint64)b.colorBlendOp << 16) |
			((uint64)b.srcColor << 24) | ((uint64)b.dstColor << 32) | ((uint64)b.alphaBlendOp << 40) |
			((uint64)b.srcAlpha << 48) | ((uint64)b.dstAlpha << 56);
		h = MixHash(h, bv);
	}
	return (size_t)h;
}

size_t VulkanGplCache::LinkedLayoutKeyHash::operator()(const LinkedLayoutKey& k) const noexcept
{
	return (size_t)MixHash((uint64)k.vsDsl, (uint64)k.psDsl);
}

VulkanGplCache::VulkanGplCache(VulkanRenderer* renderer)
	: m_renderer(renderer)
{
	VkDescriptorSetLayoutCreateInfo emptyCi{};
	emptyCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	if (vkCreateDescriptorSetLayout(m_renderer->GetLogicalDevice(), &emptyCi, nullptr, &m_emptyDsl) != VK_SUCCESS)
		m_renderer->UnrecoverableError("VulkanGplCache: Failed to create empty descriptor set layout");

	uint32 numThreads = std::clamp<uint32>(std::thread::hardware_concurrency() / 2, 2, 8);
	if (m_renderer->GetDisableMultithreadedCompilation())
		numThreads = 1;
	uint32 urgentOnlyWorkers = (numThreads >= 2) ? 1u : 0u;
	m_workers.reserve(numThreads);
	for (uint32 i = 0; i < numThreads; i++)
	{
		int maxPrio = (i < urgentOnlyWorkers) ? (int)GplCompilePriority::Bound : (int)GplCompilePriority::Load;
		m_workers.emplace_back(&VulkanGplCache::WorkerThreadFunc, this, maxPrio);
	}
}

VulkanGplCache::~VulkanGplCache()
{
	Shutdown();
}

void VulkanGplCache::StopWorkers()
{
	if (m_stopWorkers.exchange(true))
		return;
	{
		std::lock_guard<std::mutex> lock(m_queueMtx);
	}
	m_queueCv.notify_all();
	for (auto& t : m_workers)
	{
		if (t.joinable())
			t.join();
	}
	m_workers.clear();
}

void VulkanGplCache::Shutdown()
{
	if (m_isShutDown)
		return;
	m_isShutDown = true;
	StopWorkers();
	LogStats(true);

	VkDevice dev = m_renderer->GetLogicalDevice();
	if (dev == VK_NULL_HANDLE)
		return;

	for (auto& [k, pipe] : m_viLibs)
		if (pipe != VK_NULL_HANDLE)
			vkDestroyPipeline(dev, pipe, nullptr);
	m_viLibs.clear();

	for (auto& [k, pipe] : m_foLibs)
		if (pipe != VK_NULL_HANDLE)
			vkDestroyPipeline(dev, pipe, nullptr);
	m_foLibs.clear();

	for (auto& [k, layout] : m_linkedLayouts)
		if (layout != VK_NULL_HANDLE)
			vkDestroyPipelineLayout(dev, layout, nullptr);
	m_linkedLayouts.clear();

	auto destroyStageMap = [&](auto& map) {
		for (auto& [k, lib] : map)
		{
			if (lib->pipeline != VK_NULL_HANDLE)
				vkDestroyPipeline(dev, lib->pipeline, nullptr);
			if (lib->stageLayout != VK_NULL_HANDLE)
				vkDestroyPipelineLayout(dev, lib->stageLayout, nullptr);
			if (lib->dsl != VK_NULL_HANDLE && lib->dsl != m_emptyDsl)
				vkDestroyDescriptorSetLayout(dev, lib->dsl, nullptr);
		}
		map.clear();
	};
	destroyStageMap(m_vsLibs);
	destroyStageMap(m_psLibs);

	if (m_emptyDsl != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorSetLayout(dev, m_emptyDsl, nullptr);
		m_emptyDsl = VK_NULL_HANDLE;
	}
}

uint32 VulkanGplCache::GetTopologyClass(Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode)
{
	switch (primitiveMode)
	{
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::POINTS:
		return 0;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINES:
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_STRIP:
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_LOOP:
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_STRIP_ADJACENT:
		return 1;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS:
		return 3;
	default:
		return 2;
	}
}

GplPathReason VulkanGplCache::SelectPath(
	const VulkanRenderer* renderer,
	const LatteDecompilerShader* vertexShader,
	const LatteDecompilerShader* geometryShader,
	const LatteDecompilerShader* pixelShader,
	const VKRObjectRenderPass* renderPassObj,
	const LatteContextRegister& lcr)
{
	if (!renderer || !renderer->UsePipelineLibraries())
		return GplPathReason::Disabled;
	if (geometryShader != nullptr)
		return GplPathReason::GeometryShader;
	auto primMode = lcr.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
	if (primMode == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS)
		return GplPathReason::Rects;
	if (!vertexShader || !vertexShader->isStateless || (pixelShader && !pixelShader->isStateless))
		return GplPathReason::ShaderNotStateless;
	if (renderPassObj)
	{
		uint32 colorCount = renderPassObj->GetColorAttachmentCount();
		for (uint32 i = 0; i < colorCount; i++)
		{
			if (IsVkIntegerColorFormat(renderPassObj->m_colorAttachmentFormat[i]))
				return GplPathReason::IntegerTarget;
		}
	}
	return GplPathReason::UseGpl;
}

void VulkanGplCache::RecordPathChoice(GplPathReason reason)
{
	m_pathCounts[(size_t)reason].fetch_add(1, std::memory_order_relaxed);
}

uint64 VulkanGplCache::CalculateMinimalHash(const LatteFetchShader* fetchShader, const LatteContextRegister& lcr)
{
	uint64 h = 0;
	if (fetchShader)
	{
		for (const auto& group : fetchShader->bufferGroups)
		{
			uint32 stride = group.getCurrentBufferStride(lcr.GetRawView());
			h = std::rotl<uint64>(h, 7) + stride * 3;
		}
		h += fetchShader->getVkPipelineHashFragment();
		h = std::rotl<uint64>(h, 7) ^ fetchShader->key;
	}
	auto primMode = lcr.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
	h = std::rotl<uint64>(h, 7) + GetTopologyClass(primMode);
	return h;
}

uint64 VulkanGplCache::CalculateLinkedPipelineHash(
	const LatteFetchShader* fetchShader,
	const LatteDecompilerShader* vertexShader,
	const LatteDecompilerShader* pixelShader,
	const VKRObjectRenderPass* renderPassObj,
	const LatteContextRegister& lcr)
{
	uint64 h = CalculateMinimalHash(fetchShader, lcr) ^ 0x691A7E11B0000001ULL;
	if (vertexShader)
		h = MixHash(MixHash(h, vertexShader->baseHash), vertexShader->auxHash);
	if (pixelShader)
		h = MixHash(MixHash(h, pixelShader->baseHash), pixelShader->auxHash);

	// Only static pre-raster key bit: zClipEnable
	bool zClipEnable = lcr.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE() == false;
	h = MixHash(h, zClipEnable ? 1ULL : 0ULL);

	// Step rate divisors (part of VI library)
	if (fetchShader)
	{
		uint32 stepRate0 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_0];
		uint32 stepRate1 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_1];
		if ((fetchShader->stepRateRegMask & 1) && stepRate0 != 1)
			h = MixHash(h, 0xcac61ffbULL * stepRate0);
		if ((fetchShader->stepRateRegMask & 2) && stepRate1 != 1)
			h = MixHash(h, 0x9c181711ULL * stepRate1);
	}

	// Fragment output interface: render target formats + color blend state
	if (renderPassObj)
		h = MixHash(h, renderPassObj->m_hashForPipeline);

	const uint32* ctxReg = lcr.GetRawView();
	const uint32 colorControlReg = ctxReg[Latte::REGADDR::CB_COLOR_CONTROL];
	h = MixHash(h, colorControlReg);
	h = MixHash(h, ctxReg[Latte::REGADDR::CB_TARGET_MASK]);
	const uint32 blendEnableMask = (colorControlReg >> 8) & 0xFF;
	if (blendEnableMask)
	{
		for (uint32 i = 0; i < 8; i++)
		{
			if ((blendEnableMask & (1u << i)) != 0)
				h = MixHash(h, ctxReg[Latte::REGADDR::CB_BLEND0_CONTROL + i]);
		}
	}
	return h;
}

void VulkanGplCache::WorkerThreadFunc(int maxPriority)
{
	SetThreadName(maxPriority <= (int)GplCompilePriority::Bound ? "vkGplUrgent" : "vkGplComp");
	while (true)
	{
		StageLibrary* job = nullptr;
		{
			std::unique_lock<std::mutex> lock(m_queueMtx);
			m_queueCv.wait(lock, [&]() {
				if (m_stopWorkers.load(std::memory_order_acquire))
					return true;
				for (int p = 0; p <= maxPriority; p++)
				{
					if (!m_queues[p].empty())
						return true;
				}
				return false;
			});
			if (m_stopWorkers.load(std::memory_order_acquire))
				return;
			for (int p = 0; p <= maxPriority; p++)
			{
				if (!m_queues[p].empty())
				{
					job = m_queues[p].front();
					m_queues[p].pop_front();
					break;
				}
			}
		}
		if (!job)
			continue;
		StageLibrary::State expected = StageLibrary::State::Queued;
		if (!job->state.compare_exchange_strong(expected, StageLibrary::State::Compiling, std::memory_order_acq_rel))
			continue; // already compiled or compiling synchronously
		CompileStageInternal(job, false);
	}
}

void VulkanGplCache::EnqueueStage(StageLibrary* lib, GplCompilePriority prio)
{
	{
		std::lock_guard<std::mutex> lock(m_queueMtx);
		m_queues[(uint8)prio].push_back(lib);
	}
	if (prio <= GplCompilePriority::Bound)
		m_queueCv.notify_all();
	else
		m_queueCv.notify_one();
}

void VulkanGplCache::CompileStageInternal(StageLibrary* lib, bool isRenderThread)
{
	auto t0 = std::chrono::steady_clock::now();
	VkDevice dev = m_renderer->GetLogicalDevice();

	if (lib->vkShader && !lib->vkShader->IsCompiled())
		lib->vkShader->PreponeCompilation(isRenderThread);

	if (lib->vkShader && lib->vkShader->GetShaderModule() == VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "VulkanGPL: Shader {:016x}_{:016x} failed SPIR-V compilation", lib->debugBaseHash, lib->debugAuxHash);
		{
			std::lock_guard<std::mutex> lock(lib->waitMtx);
			lib->state.store(StageLibrary::State::Failed, std::memory_order_release);
		}
		lib->waitCv.notify_all();
		return;
	}

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = lib->isVertex
		? VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT
		: VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;

	void* pNextChain = &libInfo;

	VkPipelineRobustnessCreateInfoEXT robustnessInfo{};
	if (m_renderer->m_featureControl.deviceExtensions.pipeline_robustness && lib->robustBufferAccess)
	{
		robustnessInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		robustnessInfo.pNext = pNextChain;
		robustnessInfo.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustnessInfo.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustnessInfo.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
		pNextChain = &robustnessInfo;
	}

	VkPipelineShaderStageCreateInfo stageInfo{};
	if (lib->vkShader)
	{
		stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stageInfo.stage = lib->isVertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
		stageInfo.module = lib->vkShader->GetShaderModule();
		stageInfo.pName = "main";
	}

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = pNextChain;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	pipeInfo.stageCount = lib->vkShader ? 1 : 0;
	pipeInfo.pStages = lib->vkShader ? &stageInfo : nullptr;
	pipeInfo.layout = lib->stageLayout;
	pipeInfo.renderPass = VK_NULL_HANDLE;

	// Pre-rasterization state
	VkPipelineViewportStateCreateInfo vpState{};
	VkPipelineRasterizationStateCreateInfo rsState{};
	VkPipelineRasterizationDepthClipStateCreateInfoEXT depthClipExt{};
	// Match s_foDyn (Khronos Vulkan-Docs #2504): declare
	// VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT across PreRast,
	// FragShader, and FragOutput whenever attachment feedback loops are enabled.
	static const VkDynamicState s_preRasterDyn[] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_CULL_MODE_EXT,
		VK_DYNAMIC_STATE_FRONT_FACE_EXT,
		VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE_EXT,
		VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT,
		VK_DYNAMIC_STATE_DEPTH_BIAS,
		VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT,
	};

	// Fragment shader state
	VkPipelineDepthStencilStateCreateInfo dsState{};
	VkPipelineMultisampleStateCreateInfo msState{};
	static const VkDynamicState s_fragShaderDyn[] = {
		VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
		VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
		VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
		VK_DYNAMIC_STATE_STENCIL_OP_EXT,
		VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
		VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
		VK_DYNAMIC_STATE_STENCIL_REFERENCE,
		VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT,
	};
	const bool useFeedbackLoop = m_renderer->UseAttachmentFeedbackLoop();

	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;

	if (lib->isVertex)
	{
		vpState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		vpState.viewportCount = 1;
		vpState.scissorCount = 1;

		depthClipExt.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
		depthClipExt.depthClipEnable = lib->zClipEnable ? VK_TRUE : VK_FALSE;

		rsState.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rsState.pNext = m_renderer->m_featureControl.deviceExtensions.depth_clip_enable ? &depthClipExt : nullptr;
		rsState.depthClampEnable = VK_TRUE;
		rsState.rasterizerDiscardEnable = VK_FALSE;
		rsState.polygonMode = VK_POLYGON_MODE_FILL;
		rsState.cullMode = VK_CULL_MODE_NONE;
		rsState.frontFace = VK_FRONT_FACE_CLOCKWISE;
		rsState.depthBiasEnable = VK_FALSE;
		rsState.lineWidth = 1.0f;

		dynState.dynamicStateCount = (uint32)std::size(s_preRasterDyn) - (useFeedbackLoop ? 0u : 1u);
		dynState.pDynamicStates = s_preRasterDyn;

		pipeInfo.pViewportState = &vpState;
		pipeInfo.pRasterizationState = &rsState;
		pipeInfo.pDynamicState = &dynState;
	}
	else
	{
		dsState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
		dsState.depthBoundsTestEnable = VK_FALSE;
		dsState.minDepthBounds = 0.0f;
		dsState.maxDepthBounds = 1.0f;

		msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		msState.sampleShadingEnable = VK_FALSE;

		dynState.dynamicStateCount = (uint32)std::size(s_fragShaderDyn) - (useFeedbackLoop ? 0u : 1u);
		dynState.pDynamicStates = s_fragShaderDyn;

		pipeInfo.pDepthStencilState = &dsState;
		pipeInfo.pMultisampleState = &msState;
		pipeInfo.pDynamicState = &dynState;
	}

	VkPipeline pipe = VK_NULL_HANDLE;
	VkResult res = VK_ERROR_UNKNOWN;
	for (int retry = 0; retry < 3; retry++)
	{
		std::shared_lock lock(m_renderer->m_pipeline_cache_save_mutex);
		res = vkCreateGraphicsPipelines(dev, m_renderer->m_pipeline_cache, 1, &pipeInfo, nullptr, &pipe);
		lock.unlock();
		if (res != VK_ERROR_OUT_OF_DEVICE_MEMORY)
			break;
	}

	auto dtUs = (uint64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
	if (res == VK_SUCCESS && pipe != VK_NULL_HANDLE)
	{
		lib->pipeline = pipe;
		m_renderer->m_pipeline_cache_semaphore.notify();
		if (lib->isVertex)
		{
			m_vsCompiledCount.fetch_add(1, std::memory_order_relaxed);
			m_vsCompileTotalUs.fetch_add(dtUs, std::memory_order_relaxed);
		}
		else
		{
			m_psCompiledCount.fetch_add(1, std::memory_order_relaxed);
			m_psCompileTotalUs.fetch_add(dtUs, std::memory_order_relaxed);
		}
		g_compiling_pipelines++;
		if (!isRenderThread)
			g_compiling_pipelines_async++;
		{
			std::lock_guard<std::mutex> lock(lib->waitMtx);
			lib->state.store(StageLibrary::State::Ready, std::memory_order_release);
		}
	}
	else
	{
		cemuLog_log(LogType::Force, "VulkanGPL: Failed to create {} stage library for {:016x}_{:016x}: err={}",
			lib->isVertex ? "VS" : "PS", lib->debugBaseHash, lib->debugAuxHash, (sint32)res);
		{
			std::lock_guard<std::mutex> lock(lib->waitMtx);
			lib->state.store(StageLibrary::State::Failed, std::memory_order_release);
		}
	}
	lib->waitCv.notify_all();
}

void VulkanGplCache::WaitOrCompileStageSync(StageLibrary* lib)
{
	auto st = lib->state.load(std::memory_order_acquire);
	if (st == StageLibrary::State::Ready || st == StageLibrary::State::Failed)
		return;
	if (st == StageLibrary::State::Queued)
	{
		StageLibrary::State expected = StageLibrary::State::Queued;
		if (lib->state.compare_exchange_strong(expected, StageLibrary::State::Compiling, std::memory_order_acq_rel))
		{
			CompileStageInternal(lib, true);
			return;
		}
	}
	std::unique_lock<std::mutex> lock(lib->waitMtx);
	lib->waitCv.wait(lock, [&]() {
		auto s = lib->state.load(std::memory_order_acquire);
		return s == StageLibrary::State::Ready || s == StageLibrary::State::Failed;
	});
}

VkDescriptorSetLayout VulkanGplCache::CreateStageDescriptorSetLayout(LatteDecompilerShader* shader, StageLibrary* outLib)
{
	if (!shader)
		return m_emptyDsl;

	std::vector<VkDescriptorSetLayoutBinding> bindings;
	VkShaderStageFlags stageFlags = (shader->shaderType == LatteConst::ShaderType::Vertex)
		? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;

	sint32 texBase = shader->resourceMapping.getTextureBaseBindingPoint();
	if (texBase >= 0)
	{
		sint32 texCount = shader->resourceMapping.getTextureCount();
		for (sint32 i = 0; i < texCount; i++)
		{
			VkDescriptorSetLayoutBinding b{};
			b.binding = (uint32)(texBase + i);
			b.descriptorCount = 1;
			b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			b.stageFlags = stageFlags;
			bindings.emplace_back(b);
		}
	}

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		VkDescriptorSetLayoutBinding b{};
		b.binding = (uint32)shader->resourceMapping.uniformVarsBufferBindingPoint;
		b.descriptorCount = 1;
		b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		b.stageFlags = stageFlags;
		bindings.emplace_back(b);
		outLib->hasUniformVar = true;
	}

	for (sint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
	{
		if (shader->resourceMapping.uniformBuffersBindingPoint[i] >= 0)
		{
			VkDescriptorSetLayoutBinding b{};
			b.binding = (uint32)shader->resourceMapping.uniformBuffersBindingPoint[i];
			b.descriptorCount = 1;
			b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			b.stageFlags = stageFlags;
			bindings.emplace_back(b);
			outLib->hasUniformBuffers = true;
			outLib->list_uniformBuffers.emplace_back((uint8)i);
		}
	}

	if (shader->resourceMapping.tfStorageBindingPoint >= 0)
	{
		VkDescriptorSetLayoutBinding b{};
		b.binding = (uint32)shader->resourceMapping.tfStorageBindingPoint;
		b.descriptorCount = 1;
		b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		b.stageFlags = stageFlags;
		bindings.emplace_back(b);
	}

	VkDescriptorSetLayoutCreateInfo ci{};
	ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	ci.bindingCount = (uint32)bindings.size();
	ci.pBindings = bindings.data();

	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	if (vkCreateDescriptorSetLayout(m_renderer->GetLogicalDevice(), &ci, nullptr, &dsl) != VK_SUCCESS)
		m_renderer->UnrecoverableError("VulkanGplCache: Failed to create stage descriptor set layout");
	return dsl;
}

VulkanGplCache::StageLibrary* VulkanGplCache::GetOrCreateVsLibrary(LatteDecompilerShader* vertexShader, bool zClipEnable, bool robustBufferAccess, GplCompilePriority prio)
{
	StageKey key{
		vertexShader->baseHash,
		vertexShader->auxHash,
		(uint8)((zClipEnable ? 1u : 0u) | (robustBufferAccess ? 2u : 0u))
	};
	StageLibrary* lib = nullptr;
	bool created = false;
	{
		std::lock_guard<std::mutex> lock(m_stageMtx);
		auto it = m_vsLibs.find(key);
		if (it != m_vsLibs.end())
		{
			lib = it->second.get();
		}
		else
		{
			auto up = std::make_unique<StageLibrary>();
			lib = up.get();
			lib->isVertex = true;
			lib->zClipEnable = zClipEnable;
			lib->robustBufferAccess = robustBufferAccess;
			lib->createdByPrecompile = (prio != GplCompilePriority::Draw);
			lib->vkShader = (RendererShaderVk*)vertexShader->shader;
			lib->debugBaseHash = vertexShader->baseHash;
			lib->debugAuxHash = vertexShader->auxHash;
			lib->priority.store((uint8)prio, std::memory_order_relaxed);
			lib->dsl = CreateStageDescriptorSetLayout(vertexShader, lib);

			VkDescriptorSetLayout setLayouts[2] = { lib->dsl, VK_NULL_HANDLE };
			VkPipelineLayoutCreateInfo plCi{};
			plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
			plCi.setLayoutCount = 2;
			plCi.pSetLayouts = setLayouts;
			if (vkCreatePipelineLayout(m_renderer->GetLogicalDevice(), &plCi, nullptr, &lib->stageLayout) != VK_SUCCESS)
				m_renderer->UnrecoverableError("VulkanGplCache: Failed to create VS stage pipeline layout");

			m_vsLibs.emplace(key, std::move(up));
			created = true;
		}
	}
	if (created)
	{
		EnqueueStage(lib, prio);
	}
	else if (lib->state.load(std::memory_order_acquire) == StageLibrary::State::Queued && (uint8)prio < lib->priority.load(std::memory_order_relaxed))
	{
		lib->priority.store((uint8)prio, std::memory_order_relaxed);
		EnqueueStage(lib, prio);
	}
	return lib;
}

VulkanGplCache::StageLibrary* VulkanGplCache::GetOrCreatePsLibrary(LatteDecompilerShader* pixelShader, bool robustBufferAccess, GplCompilePriority prio)
{
	StageKey key{
		pixelShader ? pixelShader->baseHash : 0ULL,
		pixelShader ? pixelShader->auxHash : 0ULL,
		(uint8)((robustBufferAccess ? 2u : 0u) | (pixelShader ? 0u : 4u))
	};
	StageLibrary* lib = nullptr;
	bool created = false;
	{
		std::lock_guard<std::mutex> lock(m_stageMtx);
		auto it = m_psLibs.find(key);
		if (it != m_psLibs.end())
		{
			lib = it->second.get();
		}
		else
		{
			auto up = std::make_unique<StageLibrary>();
			lib = up.get();
			lib->isVertex = false;
			lib->robustBufferAccess = robustBufferAccess;
			lib->createdByPrecompile = (prio != GplCompilePriority::Draw);
			lib->vkShader = pixelShader ? (RendererShaderVk*)pixelShader->shader : nullptr;
			lib->debugBaseHash = key.baseHash;
			lib->debugAuxHash = key.auxHash;
			lib->priority.store((uint8)prio, std::memory_order_relaxed);
			lib->dsl = CreateStageDescriptorSetLayout(pixelShader, lib);

			VkDescriptorSetLayout setLayouts[2] = { VK_NULL_HANDLE, lib->dsl };
			VkPipelineLayoutCreateInfo plCi{};
			plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
			plCi.setLayoutCount = 2;
			plCi.pSetLayouts = setLayouts;
			if (vkCreatePipelineLayout(m_renderer->GetLogicalDevice(), &plCi, nullptr, &lib->stageLayout) != VK_SUCCESS)
				m_renderer->UnrecoverableError("VulkanGplCache: Failed to create PS stage pipeline layout");

			m_psLibs.emplace(key, std::move(up));
			created = true;
		}
	}
	if (created)
	{
		EnqueueStage(lib, prio);
	}
	else if (lib->state.load(std::memory_order_acquire) == StageLibrary::State::Queued && (uint8)prio < lib->priority.load(std::memory_order_relaxed))
	{
		lib->priority.store((uint8)prio, std::memory_order_relaxed);
		EnqueueStage(lib, prio);
	}
	return lib;
}

void VulkanGplCache::QueueStagePrecompile(LatteDecompilerShader* shader, bool zClipEnable, GplCompilePriority priority)
{
	if (!shader || !shader->isStateless || shader->hasError || !shader->shader)
		return;
	bool robust = (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK || shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE);
	if (shader->shaderType == LatteConst::ShaderType::Vertex)
	{
		m_precompQueuedVS.fetch_add(1, std::memory_order_relaxed);
		GetOrCreateVsLibrary(shader, zClipEnable, robust, priority);
	}
	else if (shader->shaderType == LatteConst::ShaderType::Pixel)
	{
		m_precompQueuedPS.fetch_add(1, std::memory_order_relaxed);
		GetOrCreatePsLibrary(shader, robust, priority);
	}
}

VkPipelineLayout VulkanGplCache::GetOrCreateLinkedPipelineLayout(VkDescriptorSetLayout vsDsl, VkDescriptorSetLayout psDsl)
{
	LinkedLayoutKey key{ vsDsl, psDsl };
	auto it = m_linkedLayouts.find(key);
	if (it != m_linkedLayouts.end())
		return it->second;

	VkDescriptorSetLayout setLayouts[2] = { vsDsl, psDsl };
	VkPipelineLayoutCreateInfo plCi{};
	plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	plCi.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
	plCi.setLayoutCount = 2;
	plCi.pSetLayouts = setLayouts;

	VkPipelineLayout layout = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(m_renderer->GetLogicalDevice(), &plCi, nullptr, &layout) != VK_SUCCESS)
		m_renderer->UnrecoverableError("VulkanGplCache: Failed to create linked pipeline layout");
	m_linkedLayouts.emplace(key, layout);
	return layout;
}

VkPipeline VulkanGplCache::GetOrCreateViLibrary(const LatteContextRegister& lcr, LatteDecompilerShader* vertexShader, LatteFetchShader* fetchShader, uint32 topologyClass)
{
	ViKey key{};
	key.topologyClass = topologyClass;

	uint32 boundLocationsMask = 0;
	if (fetchShader)
	{
		key.bindings.reserve(fetchShader->bufferGroups.size());
		key.attribs.reserve(16);

		for (auto& bufferGroup : fetchShader->bufferGroups)
		{
			std::optional<LatteConst::VertexFetchType2> fetchType;
			std::optional<uint32> bufferInstanceDivisor;

			for (sint32 j = 0; j < bufferGroup.attribCount; j++)
			{
				auto& attr = bufferGroup.attrib[j];
				sint32 loc = vertexShader->resourceMapping.attributeMapping[attr.semanticId];
				if (loc < 0)
					continue;
				key.attribs.push_back({ (uint32)loc, attr.attributeBufferIndex, (uint32)GetVkVertexFormat(attr.format), attr.offset });
				if (loc < 32)
					boundLocationsMask |= (1u << loc);

				if (!fetchType.has_value())
					fetchType = attr.fetchType;
				if (attr.fetchType == LatteConst::INSTANCE_DATA)
					bufferInstanceDivisor = attr.GetInstanceDivisor(lcr.GetRawView());
			}

			uint32 bufferIndex = bufferGroup.attributeBufferIndex;
			uint32 bufferBaseRegisterIndex = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferIndex * 7;
			uint32 bufferStride = (lcr.GetRawView()[bufferBaseRegisterIndex + 2] >> 11) & 0xFFFF;
			VkVertexInputRate inputRate = (!fetchType.has_value() || fetchType == LatteConst::VertexFetchType2::VERTEX_DATA)
				? VK_VERTEX_INPUT_RATE_VERTEX : VK_VERTEX_INPUT_RATE_INSTANCE;
			key.bindings.push_back({ bufferIndex, bufferStride, (uint32)inputRate });

			if (bufferInstanceDivisor.has_value() && inputRate == VK_VERTEX_INPUT_RATE_INSTANCE && bufferStride != 0 && *bufferInstanceDivisor != 1)
			{
				uint32 div = *bufferInstanceDivisor;
				if (div > 0 && div <= 0xFFFF && m_renderer->m_featureControl.deviceExtensions.vertex_attribute_divisor)
					key.divisors.push_back({ bufferIndex, div });
			}
		}
	}

	if (vertexShader && vertexShader->isStateless && !key.bindings.empty())
	{
		for (uint32 k = 0; k < vertexShader->statelessAttrCount; k++)
		{
			sint32 loc = vertexShader->resourceMapping.attributeMapping[vertexShader->statelessAttrSemantics[k]];
			if (loc >= 0 && loc < 32 && (boundLocationsMask & (1u << loc)) == 0)
			{
				key.attribs.push_back({ (uint32)loc, key.bindings[0].binding, (uint32)VK_FORMAT_R8_UINT, 0 });
				boundLocationsMask |= (1u << loc);
			}
		}
	}

	auto it = m_viLibs.find(key);
	if (it != m_viLibs.end())
		return it->second;

	auto t0 = std::chrono::steady_clock::now();

	std::vector<VkVertexInputBindingDescription> vkBindings;
	vkBindings.reserve(key.bindings.size());
	for (const auto& b : key.bindings)
		vkBindings.push_back({ b.binding, b.stride, (VkVertexInputRate)b.inputRate });

	std::vector<VkVertexInputAttributeDescription> vkAttribs;
	vkAttribs.reserve(key.attribs.size());
	for (const auto& a : key.attribs)
		vkAttribs.push_back({ a.location, a.binding, (VkFormat)a.format, a.offset });

	std::vector<VkVertexInputBindingDivisorDescriptionKHR> vkDivs;
	vkDivs.reserve(key.divisors.size());
	for (const auto& d : key.divisors)
		vkDivs.push_back({ d.binding, d.divisor });

	VkPipelineVertexInputDivisorStateCreateInfoKHR divState{};
	VkPipelineVertexInputStateCreateInfo viState{};
	viState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	viState.vertexBindingDescriptionCount = (uint32)vkBindings.size();
	viState.pVertexBindingDescriptions = vkBindings.data();
	viState.vertexAttributeDescriptionCount = (uint32)vkAttribs.size();
	viState.pVertexAttributeDescriptions = vkAttribs.data();
	if (!vkDivs.empty())
	{
		divState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR;
		divState.vertexBindingDivisorCount = (uint32)vkDivs.size();
		divState.pVertexBindingDivisors = vkDivs.data();
		viState.pNext = &divState;
	}

	VkPipelineInputAssemblyStateCreateInfo iaState{};
	iaState.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	iaState.topology = (topologyClass == 0) ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
		: ((topologyClass == 1) ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
	iaState.primitiveRestartEnable = VK_FALSE;

	static const VkDynamicState s_viDyn[] = {
		VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT,
		VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT,
	};
	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynState.dynamicStateCount = (uint32)std::size(s_viDyn);
	dynState.pDynamicStates = s_viDyn;

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = &libInfo;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	pipeInfo.pVertexInputState = &viState;
	pipeInfo.pInputAssemblyState = &iaState;
	pipeInfo.pDynamicState = &dynState;

	VkPipeline pipe = VK_NULL_HANDLE;
	VkResult res = vkCreateGraphicsPipelines(m_renderer->GetLogicalDevice(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipe);
	if (res != VK_SUCCESS)
		m_renderer->UnrecoverableError(fmt::format("VulkanGplCache: Failed to create VI library: {}", (sint32)res).c_str());

	auto dtUs = (uint64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
	m_viBuiltCount.fetch_add(1, std::memory_order_relaxed);
	m_viBuildTotalUs.fetch_add(dtUs, std::memory_order_relaxed);
	m_viLibs.emplace(std::move(key), pipe);
	return pipe;
}

VkPipeline VulkanGplCache::GetOrCreateFoLibrary(const LatteContextRegister& lcr, VKRObjectRenderPass* renderPassObj, bool& outUsesBlendConstants)
{
	FoKey key{};
	key.colorCount = renderPassObj->GetColorAttachmentCount();
	key.depthFormat = (uint32)renderPassObj->GetDepthFormat();
	key.stencilFormat = renderPassObj->HasStencilAttachment() ? (uint32)renderPassObj->GetDepthFormat() : (uint32)VK_FORMAT_UNDEFINED;

	const auto& colorControlReg = lcr.CB_COLOR_CONTROL;
	const uint32 blendEnableMask = colorControlReg.get_BLEND_MASK();
	const uint32 renderTargetMask = lcr.CB_TARGET_MASK.get_MASK();

	const auto logicOp = colorControlReg.get_ROP();
	if (logicOp == Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::COPY)
	{
		key.logicOpEnable = 0;
		key.logicOp = (uint8)VK_LOGIC_OP_COPY;
	}
	else
	{
		key.logicOpEnable = 1;
		switch (logicOp)
		{
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::SET: key.logicOp = (uint8)VK_LOGIC_OP_SET; break;
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::CLEAR: key.logicOp = (uint8)VK_LOGIC_OP_CLEAR; break;
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::OR: key.logicOp = (uint8)VK_LOGIC_OP_OR; break;
		default: key.logicOp = (uint8)VK_LOGIC_OP_COPY; break;
		}
	}

	outUsesBlendConstants = false;
	for (uint32 i = 0; i < key.colorCount && i < 8; i++)
	{
		key.colorFormats[i] = (uint32)renderPassObj->m_colorAttachmentFormat[i];
		auto& b = key.blends[i];
		b.colorWriteMask = (uint8)((renderTargetMask >> (i * 4)) & 0xF);
		b.blendEnable = ((blendEnableMask & (1u << i)) != 0) ? 1 : 0;
		const auto& blendReg = lcr.CB_BLENDN_CONTROL[i];
		VkBlendOp cOp = GplGetVkBlendOp(blendReg.get_COLOR_COMB_FCN());
		VkBlendFactor cSrc = GplGetVkBlendFactor(blendReg.get_COLOR_SRCBLEND());
		VkBlendFactor cDst = GplGetVkBlendFactor(blendReg.get_COLOR_DSTBLEND());
		VkBlendOp aOp = blendReg.get_SEPARATE_ALPHA_BLEND() ? GplGetVkBlendOp(blendReg.get_ALPHA_COMB_FCN()) : cOp;
		VkBlendFactor aSrc = blendReg.get_SEPARATE_ALPHA_BLEND() ? GplGetVkBlendFactor(blendReg.get_ALPHA_SRCBLEND()) : cSrc;
		VkBlendFactor aDst = blendReg.get_SEPARATE_ALPHA_BLEND() ? GplGetVkBlendFactor(blendReg.get_ALPHA_DSTBLEND()) : cDst;
		b.colorBlendOp = (uint8)cOp;
		b.srcColor = (uint8)cSrc;
		b.dstColor = (uint8)cDst;
		b.alphaBlendOp = (uint8)aOp;
		b.srcAlpha = (uint8)aSrc;
		b.dstAlpha = (uint8)aDst;
		if (b.blendEnable)
		{
			outUsesBlendConstants |= GplConsumesBlendConstants(cSrc) || GplConsumesBlendConstants(cDst) ||
				GplConsumesBlendConstants(aSrc) || GplConsumesBlendConstants(aDst);
		}
	}

	auto it = m_foLibs.find(key);
	if (it != m_foLibs.end())
		return it->second;

	auto t0 = std::chrono::steady_clock::now();

	std::array<VkPipelineColorBlendAttachmentState, 8> vkBlends{};
	std::array<VkFormat, 8> vkFormats{};
	for (uint32 i = 0; i < key.colorCount && i < 8; i++)
	{
		vkFormats[i] = (VkFormat)key.colorFormats[i];
		const auto& b = key.blends[i];
		auto& dst = vkBlends[i];
		dst.blendEnable = b.blendEnable ? VK_TRUE : VK_FALSE;
		dst.colorWriteMask = b.colorWriteMask;
		dst.colorBlendOp = (VkBlendOp)b.colorBlendOp;
		dst.srcColorBlendFactor = (VkBlendFactor)b.srcColor;
		dst.dstColorBlendFactor = (VkBlendFactor)b.dstColor;
		dst.alphaBlendOp = (VkBlendOp)b.alphaBlendOp;
		dst.srcAlphaBlendFactor = (VkBlendFactor)b.srcAlpha;
		dst.dstAlphaBlendFactor = (VkBlendFactor)b.dstAlpha;
	}

	VkPipelineColorBlendStateCreateInfo blendState{};
	blendState.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	blendState.logicOpEnable = key.logicOpEnable ? VK_TRUE : VK_FALSE;
	blendState.logicOp = (VkLogicOp)key.logicOp;
	blendState.attachmentCount = key.colorCount;
	blendState.pAttachments = key.colorCount ? vkBlends.data() : nullptr;

	VkPipelineMultisampleStateCreateInfo msState{};
	msState.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	msState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	msState.sampleShadingEnable = VK_FALSE;

	static const VkDynamicState s_foDyn[2] = {
		VK_DYNAMIC_STATE_BLEND_CONSTANTS,
		VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT,
	};
	VkPipelineDynamicStateCreateInfo dynState{};
	dynState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynState.dynamicStateCount = m_renderer->UseAttachmentFeedbackLoop() ? 2u : 1u;
	dynState.pDynamicStates = s_foDyn;

	VkPipelineRenderingCreateInfoKHR rendInfo{};
	rendInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
	rendInfo.viewMask = 0;
	rendInfo.colorAttachmentCount = key.colorCount;
	rendInfo.pColorAttachmentFormats = key.colorCount ? vkFormats.data() : nullptr;
	rendInfo.depthAttachmentFormat = (VkFormat)key.depthFormat;
	rendInfo.stencilAttachmentFormat = (VkFormat)key.stencilFormat;

	VkGraphicsPipelineLibraryCreateInfoEXT libInfo{};
	libInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
	libInfo.pNext = &rendInfo;
	libInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = &libInfo;
	pipeInfo.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	pipeInfo.pColorBlendState = &blendState;
	pipeInfo.pMultisampleState = &msState;
	pipeInfo.pDynamicState = &dynState;

	VkPipeline pipe = VK_NULL_HANDLE;
	VkResult res = vkCreateGraphicsPipelines(m_renderer->GetLogicalDevice(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipe);
	if (res != VK_SUCCESS)
		m_renderer->UnrecoverableError(fmt::format("VulkanGplCache: Failed to create FO library: {}", (sint32)res).c_str());

	auto dtUs = (uint64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
	m_foBuiltCount.fetch_add(1, std::memory_order_relaxed);
	m_foBuildTotalUs.fetch_add(dtUs, std::memory_order_relaxed);
	m_foLibs.emplace(key, pipe);
	return pipe;
}

PipelineInfo* VulkanGplCache::GetOrLinkPipeline(
	LatteFetchShader* fetchShader,
	LatteDecompilerShader* vertexShader,
	LatteDecompilerShader* pixelShader,
	VKRObjectRenderPass* renderPassObj,
	const LatteContextRegister& lcr,
	uint64 minimalStateHash,
	uint64 linkedPipelineHash,
	bool allowAsyncCompile)
{
	const bool zClipEnable = lcr.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE() == false;
	const bool vsRobust = (vertexShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK || vertexShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE);
	const bool psRobust = pixelShader && (pixelShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK || pixelShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE);

	StageLibrary* vsLib = GetOrCreateVsLibrary(vertexShader, zClipEnable, vsRobust, GplCompilePriority::Draw);
	StageLibrary* psLib = GetOrCreatePsLibrary(pixelShader, psRobust, GplCompilePriority::Draw);

	auto vsState = vsLib->state.load(std::memory_order_acquire);
	auto psState = psLib->state.load(std::memory_order_acquire);

	auto recordFirstDraw = [&](StageLibrary* lib, StageLibrary::State st) {
		if (lib->seenByDraw)
			return;
		lib->seenByDraw = true;
		if (lib->createdByPrecompile)
		{
			if (st == StageLibrary::State::Ready)
				m_firstDrawPrecompReady.fetch_add(1, std::memory_order_relaxed);
			else
				m_firstDrawPrecompInFlight.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			m_firstDrawNotPrecomp.fetch_add(1, std::memory_order_relaxed);
		}
	};
	recordFirstDraw(vsLib, vsState);
	if (pixelShader)
		recordFirstDraw(psLib, psState);

	if (vsState != StageLibrary::State::Ready || psState != StageLibrary::State::Ready)
	{
		if (vsState == StageLibrary::State::Failed || psState == StageLibrary::State::Failed)
			return nullptr;
		if (allowAsyncCompile)
		{
			m_asyncSkipped.fetch_add(1, std::memory_order_relaxed);
			uint32 curFrame = m_frameIndex.load(std::memory_order_relaxed);
			auto recSkip = [&](StageLibrary* lib, StageLibrary::State st) {
				if (st == StageLibrary::State::Ready)
					return;
				lib->skipDrawCount++;
				if (lib->lastSkipFrame != curFrame)
				{
					lib->lastSkipFrame = curFrame;
					lib->skipFrameCount++;
				}
			};
			recSkip(vsLib, vsState);
			if (pixelShader)
				recSkip(psLib, psState);
			return nullptr;
		}
		m_syncWaits.fetch_add(1, std::memory_order_relaxed);
		if (vsState != StageLibrary::State::Ready)
			WaitOrCompileStageSync(vsLib);
		if (psState != StageLibrary::State::Ready)
			WaitOrCompileStageSync(psLib);
		if (vsLib->state.load(std::memory_order_acquire) != StageLibrary::State::Ready ||
			psLib->state.load(std::memory_order_acquire) != StageLibrary::State::Ready)
			return nullptr;
	}

	const uint32 topologyClass = GetTopologyClass(lcr.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE());
	VkPipeline viLib = GetOrCreateViLibrary(lcr, vertexShader, fetchShader, topologyClass);
	bool usesBlendConstants = false;
	VkPipeline foLib = GetOrCreateFoLibrary(lcr, renderPassObj, usesBlendConstants);
	VkPipelineLayout linkedLayout = GetOrCreateLinkedPipelineLayout(vsLib->dsl, psLib->dsl);

	auto t0 = std::chrono::steady_clock::now();
	VkPipeline libs[4] = { viLib, vsLib->pipeline, psLib->pipeline, foLib };
	VkPipelineLibraryCreateInfoKHR linkInfo{};
	linkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
	linkInfo.libraryCount = 4;
	linkInfo.pLibraries = libs;

	VkGraphicsPipelineCreateInfo pipeInfo{};
	pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeInfo.pNext = &linkInfo;
	pipeInfo.layout = linkedLayout;

	VkPipeline linkedPipe = VK_NULL_HANDLE;
	VkResult res = vkCreateGraphicsPipelines(m_renderer->GetLogicalDevice(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &linkedPipe);
	if (res != VK_SUCCESS || linkedPipe == VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "VulkanGPL: Failed to link 4-part pipeline: err={}", (sint32)res);
		return nullptr;
	}
	auto dtUs = (uint64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
	m_linkedCount.fetch_add(1, std::memory_order_relaxed);
	m_linkTotalUs.fetch_add(dtUs, std::memory_order_relaxed);

	PipelineInfo* pi = new PipelineInfo(minimalStateHash, linkedPipelineHash, fetchShader, vertexShader, pixelShader, nullptr);
	pi->isGplPipeline = true;
	pi->primitiveMode = lcr.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
	pi->usesBlendConstants = usesBlendConstants;
	pi->usesDepthBias = true; // depth bias enable is dynamic

	pi->dynamicOffsetInfo.hasUniformVar[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX] = vsLib->hasUniformVar;
	pi->dynamicOffsetInfo.hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX] = vsLib->hasUniformBuffers;
	pi->dynamicOffsetInfo.list_uniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX] = vsLib->list_uniformBuffers;

	pi->dynamicOffsetInfo.hasUniformVar[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT] = psLib->hasUniformVar;
	pi->dynamicOffsetInfo.hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT] = psLib->hasUniformBuffers;
	pi->dynamicOffsetInfo.list_uniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT] = psLib->list_uniformBuffers;

	pi->m_vkrObjPipeline->m_ownsDescriptorSetLayouts = false;
	pi->m_vkrObjPipeline->m_ownsPipelineLayout = false;
	pi->m_vkrObjPipeline->m_vertexDSL = vsLib->dsl;
	pi->m_vkrObjPipeline->m_pixelDSL = pixelShader ? psLib->dsl : VK_NULL_HANDLE;
	pi->m_vkrObjPipeline->m_pipelineLayout = linkedLayout;
	pi->m_vkrObjPipeline->SetPipeline(linkedPipe);

	return pi;
}

void VulkanGplCache::LogStats(bool force)
{
	uint64 linked = m_linkedCount.load(std::memory_order_relaxed);
	uint64 vsC = m_vsCompiledCount.load(std::memory_order_relaxed);
	uint64 psC = m_psCompiledCount.load(std::memory_order_relaxed);
	uint64 totalSig = linked + vsC + psC;
	if (!force && totalSig == m_lastLoggedTotal)
		return;
	m_lastLoggedTotal = totalSig;

	uint64 viC = m_viBuiltCount.load(std::memory_order_relaxed);
	uint64 foC = m_foBuiltCount.load(std::memory_order_relaxed);
	double vsAvgMs = vsC ? (double)m_vsCompileTotalUs.load(std::memory_order_relaxed) / (vsC * 1000.0) : 0.0;
	double psAvgMs = psC ? (double)m_psCompileTotalUs.load(std::memory_order_relaxed) / (psC * 1000.0) : 0.0;
	double viAvgUs = viC ? (double)m_viBuildTotalUs.load(std::memory_order_relaxed) / (double)viC : 0.0;
	double foAvgUs = foC ? (double)m_foBuildTotalUs.load(std::memory_order_relaxed) / (double)foC : 0.0;
	double lnkAvgUs = linked ? (double)m_linkTotalUs.load(std::memory_order_relaxed) / (double)linked : 0.0;

	uint64 spirvDirect = 0, spirvFallback = 0;
	LatteShader_GetDirectSpirvCounts(spirvDirect, spirvFallback);

	uint32 vsMissStages = 0, vsMissGt1 = 0, vsMissMaxF = 0, vsMissP50F = 0, vsMissP95F = 0;
	uint32 psMissStages = 0, psMissGt1 = 0, psMissMaxF = 0;
	{
		std::vector<uint32> vsF;
		std::lock_guard<std::mutex> lock(m_stageMtx);
		for (const auto& [k, lib] : m_vsLibs)
		{
			if (lib->skipFrameCount > 0)
			{
				vsMissStages++;
				if (lib->skipFrameCount > 1) vsMissGt1++;
				if (lib->skipFrameCount > vsMissMaxF) vsMissMaxF = lib->skipFrameCount;
				vsF.push_back(lib->skipFrameCount);
			}
		}
		for (const auto& [k, lib] : m_psLibs)
		{
			if (lib->skipFrameCount > 0)
			{
				psMissStages++;
				if (lib->skipFrameCount > 1) psMissGt1++;
				if (lib->skipFrameCount > psMissMaxF) psMissMaxF = lib->skipFrameCount;
			}
		}
		if (!vsF.empty())
		{
			std::sort(vsF.begin(), vsF.end());
			vsMissP50F = vsF[vsF.size() / 2];
			vsMissP95F = vsF[(vsF.size() * 95) / 100];
		}
	}

	cemuLog_log(LogType::Force,
		"VulkanGPL stats: vsLibs={} (avg {:.2f}ms) psLibs={} (avg {:.2f}ms) viLibs={} (avg {:.1f}us) foLibs={} (avg {:.1f}us) linked={} (avg {:.1f}us) asyncSkip={} syncWait={} missVS[st={} >1f={} p50={} p95={} max={}] missPS[st={} >1f={} max={}] precomp[qVS={} qPS={} ready={} inflight={} drawMiss={}] spirv[dir={} fb={}] | path[gpl={} gs={} rect={} intTgt={} notStateless={}]",
		vsC, vsAvgMs, psC, psAvgMs, viC, viAvgUs, foC, foAvgUs, linked, lnkAvgUs,
		m_asyncSkipped.load(std::memory_order_relaxed),
		m_syncWaits.load(std::memory_order_relaxed),
		vsMissStages, vsMissGt1, vsMissP50F, vsMissP95F, vsMissMaxF,
		psMissStages, psMissGt1, psMissMaxF,
		m_precompQueuedVS.load(std::memory_order_relaxed),
		m_precompQueuedPS.load(std::memory_order_relaxed),
		m_firstDrawPrecompReady.load(std::memory_order_relaxed),
		m_firstDrawPrecompInFlight.load(std::memory_order_relaxed),
		m_firstDrawNotPrecomp.load(std::memory_order_relaxed),
		spirvDirect, spirvFallback,
		m_pathCounts[(size_t)GplPathReason::UseGpl].load(std::memory_order_relaxed),
		m_pathCounts[(size_t)GplPathReason::GeometryShader].load(std::memory_order_relaxed),
		m_pathCounts[(size_t)GplPathReason::Rects].load(std::memory_order_relaxed),
		m_pathCounts[(size_t)GplPathReason::IntegerTarget].load(std::memory_order_relaxed),
		m_pathCounts[(size_t)GplPathReason::ShaderNotStateless].load(std::memory_order_relaxed));
}
