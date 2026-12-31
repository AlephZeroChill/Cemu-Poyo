#pragma once
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

class VulkanRenderer;
class PipelineInfo;
class VKRObjectRenderPass;
class RendererShaderVk;
struct LatteDecompilerShader;
struct LatteFetchShader;
struct LatteContextRegister;

enum class GplPathReason : uint8
{
	UseGpl = 0,
	Disabled,
	GeometryShader,
	Rects,
	IntegerTarget,
	ShaderNotStateless,
	Count
};

enum class GplCompilePriority : uint8
{
	Draw = 0,
	Bound = 1,
	Load = 2,
};

class VulkanGplCache
{
public:
	explicit VulkanGplCache(VulkanRenderer* renderer);
	~VulkanGplCache();

	VulkanGplCache(const VulkanGplCache&) = delete;
	VulkanGplCache& operator=(const VulkanGplCache&) = delete;

	void StopWorkers();
	void Shutdown();

	static GplPathReason SelectPath(
		const VulkanRenderer* renderer,
		const LatteDecompilerShader* vertexShader,
		const LatteDecompilerShader* geometryShader,
		const LatteDecompilerShader* pixelShader,
		const VKRObjectRenderPass* renderPassObj,
		const LatteContextRegister& lcr);

	static uint32 GetTopologyClass(Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode);

	static uint64 CalculateLinkedPipelineHash(
		const LatteFetchShader* fetchShader,
		const LatteDecompilerShader* vertexShader,
		const LatteDecompilerShader* pixelShader,
		const VKRObjectRenderPass* renderPassObj,
		const LatteContextRegister& lcr);

	static uint64 CalculateMinimalHash(
		const LatteFetchShader* fetchShader,
		const LatteContextRegister& lcr);

	// Returns a linked PipelineInfo* ready to bind, or nullptr if an async stage compile is in flight (draw should be skipped).
	PipelineInfo* GetOrLinkPipeline(
		LatteFetchShader* fetchShader,
		LatteDecompilerShader* vertexShader,
		LatteDecompilerShader* pixelShader,
		VKRObjectRenderPass* renderPassObj,
		const LatteContextRegister& lcr,
		uint64 minimalStateHash,
		uint64 linkedPipelineHash,
		bool allowAsyncCompile);

	// Precompile a guest stage library asynchronously (used at bind/load time).
	void QueueStagePrecompile(LatteDecompilerShader* shader, bool zClipEnable, GplCompilePriority priority);

	void RecordPathChoice(GplPathReason reason);
	void OnFrameEnd() { m_frameIndex.fetch_add(1, std::memory_order_relaxed); }
	void LogStats(bool force = false);

private:
	struct StageLibrary
	{
		enum class State : uint8
		{
			Queued,
			Compiling,
			Ready,
			Failed
		};
		std::atomic<State> state{ State::Queued };
		std::atomic<uint8> priority{ (uint8)GplCompilePriority::Draw };
		VkPipeline pipeline{ VK_NULL_HANDLE };
		VkDescriptorSetLayout dsl{ VK_NULL_HANDLE };
		VkPipelineLayout stageLayout{ VK_NULL_HANDLE };
		bool hasUniformVar{ false };
		bool hasUniformBuffers{ false };
		std::vector<uint8> list_uniformBuffers;
		bool isVertex{ false };
		bool zClipEnable{ true };
		bool robustBufferAccess{ false };
		bool createdByPrecompile{ false };
		bool seenByDraw{ false };
		uint32 skipDrawCount{ 0 };
		uint32 skipFrameCount{ 0 };
		uint32 lastSkipFrame{ 0xFFFFFFFFu };
		RendererShaderVk* vkShader{ nullptr };
		uint64 debugBaseHash{ 0 };
		uint64 debugAuxHash{ 0 };
		std::mutex waitMtx;
		std::condition_variable waitCv;
	};

	struct StageKey
	{
		uint64 baseHash;
		uint64 auxHash;
		uint8 flags; // bit0: zClipEnable (VS), bit1: robustBufferAccess, bit2: isNullPS
		bool operator==(const StageKey& o) const = default;
	};
	struct StageKeyHash
	{
		size_t operator()(const StageKey& k) const noexcept;
	};

	struct ViBindingDesc
	{
		uint32 binding;
		uint32 stride;
		uint32 inputRate;
		bool operator==(const ViBindingDesc& o) const = default;
	};
	struct ViAttribDesc
	{
		uint32 location;
		uint32 binding;
		uint32 format;
		uint32 offset;
		bool operator==(const ViAttribDesc& o) const = default;
	};
	struct ViDivisorDesc
	{
		uint32 binding;
		uint32 divisor;
		bool operator==(const ViDivisorDesc& o) const = default;
	};
	struct ViKey
	{
		uint32 topologyClass;
		std::vector<ViBindingDesc> bindings;
		std::vector<ViAttribDesc> attribs;
		std::vector<ViDivisorDesc> divisors;
		bool operator==(const ViKey& o) const = default;
	};
	struct ViKeyHash
	{
		size_t operator()(const ViKey& k) const noexcept;
	};

	struct FoBlendDesc
	{
		uint8 blendEnable;
		uint8 colorWriteMask;
		uint8 colorBlendOp;
		uint8 srcColor;
		uint8 dstColor;
		uint8 alphaBlendOp;
		uint8 srcAlpha;
		uint8 dstAlpha;
		bool operator==(const FoBlendDesc& o) const = default;
	};
	struct FoKey
	{
		uint32 colorCount{ 0 };
		std::array<uint32, 8> colorFormats{};
		uint32 depthFormat{ 0 };
		uint32 stencilFormat{ 0 };
		uint8 logicOpEnable{ 0 };
		uint8 logicOp{ 0 };
		std::array<FoBlendDesc, 8> blends{};
		bool operator==(const FoKey& o) const = default;
	};
	struct FoKeyHash
	{
		size_t operator()(const FoKey& k) const noexcept;
	};

	struct LinkedLayoutKey
	{
		VkDescriptorSetLayout vsDsl;
		VkDescriptorSetLayout psDsl;
		bool operator==(const LinkedLayoutKey& o) const = default;
	};
	struct LinkedLayoutKeyHash
	{
		size_t operator()(const LinkedLayoutKey& k) const noexcept;
	};

	void WorkerThreadFunc(int maxPriority);
	void EnqueueStage(StageLibrary* lib, GplCompilePriority prio);
	void CompileStageInternal(StageLibrary* lib, bool isRenderThread);
	void WaitOrCompileStageSync(StageLibrary* lib);

	StageLibrary* GetOrCreateVsLibrary(LatteDecompilerShader* vertexShader, bool zClipEnable, bool robustBufferAccess, GplCompilePriority prio);
	StageLibrary* GetOrCreatePsLibrary(LatteDecompilerShader* pixelShader, bool robustBufferAccess, GplCompilePriority prio);
	VkDescriptorSetLayout CreateStageDescriptorSetLayout(LatteDecompilerShader* shader, StageLibrary* outLib);
	VkPipelineLayout GetOrCreateLinkedPipelineLayout(VkDescriptorSetLayout vsDsl, VkDescriptorSetLayout psDsl);
	VkPipeline GetOrCreateViLibrary(const LatteContextRegister& lcr, LatteDecompilerShader* vertexShader, LatteFetchShader* fetchShader, uint32 topologyClass);
	VkPipeline GetOrCreateFoLibrary(const LatteContextRegister& lcr, VKRObjectRenderPass* renderPassObj, bool& outUsesBlendConstants);

	VulkanRenderer* m_renderer{ nullptr };
	bool m_isShutDown{ false };

	// worker pool
	std::vector<std::thread> m_workers;
	std::mutex m_queueMtx;
	std::condition_variable m_queueCv;
	std::deque<StageLibrary*> m_queues[3];
	std::atomic<bool> m_stopWorkers{ false };

	// caches (stage maps guarded by m_stageMtx; VI/FO/linked-layout accessed on draw thread)
	std::mutex m_stageMtx;
	std::unordered_map<StageKey, std::unique_ptr<StageLibrary>, StageKeyHash> m_vsLibs;
	std::unordered_map<StageKey, std::unique_ptr<StageLibrary>, StageKeyHash> m_psLibs;
	std::unordered_map<ViKey, VkPipeline, ViKeyHash> m_viLibs;
	std::unordered_map<FoKey, VkPipeline, FoKeyHash> m_foLibs;
	std::unordered_map<LinkedLayoutKey, VkPipelineLayout, LinkedLayoutKeyHash> m_linkedLayouts;
	VkDescriptorSetLayout m_emptyDsl{ VK_NULL_HANDLE };

	// counters & timings
	std::atomic<uint64> m_pathCounts[(size_t)GplPathReason::Count]{};
	std::atomic<uint64> m_vsCompiledCount{ 0 };
	std::atomic<uint64> m_psCompiledCount{ 0 };
	std::atomic<uint64> m_vsCompileTotalUs{ 0 };
	std::atomic<uint64> m_psCompileTotalUs{ 0 };
	std::atomic<uint64> m_viBuiltCount{ 0 };
	std::atomic<uint64> m_viBuildTotalUs{ 0 };
	std::atomic<uint64> m_foBuiltCount{ 0 };
	std::atomic<uint64> m_foBuildTotalUs{ 0 };
	std::atomic<uint64> m_linkedCount{ 0 };
	std::atomic<uint64> m_linkTotalUs{ 0 };
	std::atomic<uint64> m_asyncSkipped{ 0 };
	std::atomic<uint64> m_syncWaits{ 0 };
	std::atomic<uint64> m_precompQueuedVS{ 0 };
	std::atomic<uint64> m_precompQueuedPS{ 0 };
	std::atomic<uint64> m_firstDrawPrecompReady{ 0 };
	std::atomic<uint64> m_firstDrawPrecompInFlight{ 0 };
	std::atomic<uint64> m_firstDrawNotPrecomp{ 0 };
	std::atomic<uint32> m_frameIndex{ 0 };
	uint64 m_lastLoggedTotal{ 0 };
};
