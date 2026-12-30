#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include <atomic>
#include <mutex>
#include <vector>

namespace OnlinePlugin
{
	namespace
	{
		std::mutex g_registryMtx;
		std::vector<IPlugin*> g_plugins;
		std::atomic<IPlugin*> g_active{ nullptr };
		bool g_builtinsRegistered = false;
	} // namespace

	void RegisterPlugin(IPlugin* plugin)
	{
		if (!plugin)
			return;
		std::lock_guard lk(g_registryMtx);
		for (auto* existing : g_plugins)
		{
			if (existing == plugin)
				return;
		}
		g_plugins.push_back(plugin);
	}

	void RegisterBuiltinPlugins()
	{
		std::lock_guard lk(g_registryMtx);
		if (g_builtinsRegistered)
			return;
		g_builtinsRegistered = true;
		IPlugin* s4 = Smash4Online::GetPlugin();
		if (s4)
		{
			for (auto* existing : g_plugins)
			{
				if (existing == s4)
					return;
			}
			g_plugins.push_back(s4);
		}
	}

	IPlugin* GetActive()
	{
		return g_active.load(std::memory_order_acquire);
	}

	void OnTitleLoaded()
	{
		RegisterBuiltinPlugins();
		g_active.store(nullptr, std::memory_order_release);
		std::vector<IPlugin*> snapshot;
		{
			std::lock_guard lk(g_registryMtx);
			snapshot = g_plugins;
		}
		for (auto* p : snapshot)
		{
			p->OnTitleLoaded();
			if (p->IsGameplayRollbackEnabled() || p->IsGameplayRollbackEligible())
			{
				g_active.store(p, std::memory_order_release);
				break;
			}
		}
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->OnFrameBoundary(coreIndex);
	}

	void Shutdown()
	{
		g_active.store(nullptr, std::memory_order_release);
		std::vector<IPlugin*> snapshot;
		{
			std::lock_guard lk(g_registryMtx);
			snapshot = g_plugins;
		}
		for (auto* p : snapshot)
			p->Shutdown();
	}

	bool IsGameplayRollbackEnabled()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->IsGameplayRollbackEnabled() : false;
	}

	bool IsGameplayRollbackEligible()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->IsGameplayRollbackEligible() : false;
	}

	bool IsMatchActiveForSlot(uint8_t slotBit)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->IsMatchActiveForSlot(slotBit) : false;
	}

	uint8_t GetGcSlotMask()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetGcSlotMask() : 0u;
	}

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetDeterministicCalendarTicks(ticksOut) : false;
	}

	uint32_t ComputeGameplayChecksum(int32_t simFrame)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->ComputeGameplayChecksum(simFrame) : 0u;
	}

	std::string DescribeGameplayState()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->DescribeGameplayState() : std::string{};
	}

	std::string LookupGameplayChecksumTrace(int32_t simFrame)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->LookupGameplayChecksumTrace(simFrame) : std::string{};
	}

	void ReseedMatchPrngNow()
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->ReseedMatchPrngNow();
	}

	void RequestReturnToCss()
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->RequestReturnToCss();
	}

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4],
	                            const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->OnConfirmedReplayFrame(frame, activeSlotMask, gcSlotMask, inputs, gcInputs, checksum);
	}

	uint32_t GetSyntheticPrincipalId()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetSyntheticPrincipalId() : 0u;
	}

	std::string GetSyntheticAccountId()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetSyntheticAccountId() : std::string{};
	}

	LocalPadSource GetActiveLocalPadSource()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetActiveLocalPadSource() : LocalPadSource::Vpad;
	}

	uint32_t GetActiveLocalGcPort()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->GetActiveLocalGcPort() : 0u;
	}

	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->FilterVpadInput(channel, hold, trig, release, lx, ly, rx, ry) : false;
	}

	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->FilterKpadInput(channel, devType, hold, trig, release, lx, ly, rx, ry) : false;
	}

	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->FilterGCAdapterPorts(ports);
	}

	bool IsOverlayActive(bool padView)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->IsOverlayActive(padView) : false;
	}

	bool WantsOverlayRender(bool padView)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->WantsOverlayRender(padView) : false;
	}

	void RenderOverlay(float windowWidth, float windowHeight, float fontSize)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->RenderOverlay(windowWidth, windowHeight, fontSize);
	}

	HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
	                                   picojson::object& res, std::string& errOut)
	{
		// Allow harness queries (e.g. smash4_status) even before a title finishes loading.
		RegisterBuiltinPlugins();
		if (auto* active = g_active.load(std::memory_order_acquire))
		{
			auto r = active->HandleHarnessCommand(cmd, args, res, errOut);
			if (r != HarnessResult::Unhandled)
				return r;
		}
		std::vector<IPlugin*> snapshot;
		{
			std::lock_guard lk(g_registryMtx);
			snapshot = g_plugins;
		}
		for (auto* p : snapshot)
		{
			if (p == g_active.load(std::memory_order_acquire))
				continue;
			auto r = p->HandleHarnessCommand(cmd, args, res, errOut);
			if (r != HarnessResult::Unhandled)
				return r;
		}
		return HarnessResult::Unhandled;
	}

	bool ShouldSuppressSdMountSource()
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->ShouldSuppressSdMountSource() : false;
	}

	bool ShouldTrackSaveDataPath(std::string_view path)
	{
		auto* p = g_active.load(std::memory_order_acquire);
		return p ? p->ShouldTrackSaveDataPath(path) : false;
	}

	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->OnSaveDataRead(filePos, data, len);
	}

	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->OnSaveDataWriteBegin(token, filePos, data, len);
	}

	void OnSaveDataWriteEnd(const void* token)
	{
		if (auto* p = g_active.load(std::memory_order_acquire))
			p->OnSaveDataWriteEnd(token);
	}
} // namespace OnlinePlugin
