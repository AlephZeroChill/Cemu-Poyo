#pragma once

// Game-agnostic Online/Gameplay-Rollback Plugin interface.
// Keeps core Cemu subsystems (VPAD, KPAD, GameCubeAdapter, IOSU ACT/FPD,
// coreinit Time, LatteOverlay, Rollback, RollbackNet, RollbackHarness)
// completely decoupled from any game-specific online plugin (e.g. Smash 4).

#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

namespace Rollback
{
	struct PadInput;
}

namespace OnlinePlugin
{
	enum class LocalPadSource : uint8_t
	{
		Vpad = 0,
		Kpad = 1,
		GameCube = 2,
	};

	enum class HarnessResult : uint8_t
	{
		Unhandled = 0,
		Ok = 1,
		Error = 2,
	};

	class IPlugin
	{
	public:
		virtual ~IPlugin() = default;

		// Lifecycle
		virtual void OnTitleLoaded() = 0;
		virtual void OnFrameBoundary(int32_t& coreIndex) = 0;
		virtual void Shutdown() = 0;

		// Gameplay-only rollback state
		virtual bool IsGameplayRollbackEnabled() const = 0;
		virtual bool IsGameplayRollbackEligible() const = 0;
		virtual bool IsMatchActiveForSlot(uint8_t slotBit) const = 0;
		virtual uint8_t GetGcSlotMask() const = 0;

		// Determinism & desync detection
		virtual bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept = 0;
		virtual uint32_t ComputeGameplayChecksum(int32_t simFrame) = 0;
		virtual std::string DescribeGameplayState() const = 0;
		virtual std::string LookupGameplayChecksumTrace(int32_t simFrame) const = 0;
		virtual void ReseedMatchPrngNow() = 0;
		virtual void RequestReturnToCss() = 0;

		// Replay capture
		virtual void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
		                                    const Rollback::PadInput inputs[4],
		                                    const GameCube::PadStatus gcInputs[4],
		                                    uint32_t checksum) = 0;

		// Synthetic NNID/FPD (IOSU ACT/FPD)
		virtual uint32_t GetSyntheticPrincipalId() const = 0;
		virtual std::string GetSyntheticAccountId() const = 0;

		// Local controller routing & filtering
		virtual LocalPadSource GetActiveLocalPadSource() const = 0;
		virtual uint32_t GetActiveLocalGcPort() const = 0;
		virtual bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
		                             float& lx, float& ly, float& rx, float& ry) = 0;
		virtual bool FilterKpadInput(int channel, uint8_t devType,
		                             uint32_t& hold, uint32_t& trig, uint32_t& release,
		                             float& lx, float& ly, float& rx, float& ry) = 0;
		virtual void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) = 0;

		// Overlay UI
		virtual bool IsOverlayActive(bool padView) const = 0;
		virtual bool WantsOverlayRender(bool padView) const = 0;
		virtual void RenderOverlay(float windowWidth, float windowHeight, float fontSize) = 0;

		// Harness IPC dispatch
		virtual HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
		                                           picojson::object& res, std::string& errOut) = 0;

		// Optional filesystem & save-data observation (default no-ops)
		virtual bool ShouldSuppressSdMountSource() const { return false; }
		virtual bool ShouldTrackSaveDataPath(std::string_view /*path*/) const { return false; }
		virtual void OnSaveDataRead(uint64_t /*filePos*/, const uint8_t* /*data*/, size_t /*len*/) {}
		virtual void OnSaveDataWriteBegin(const void* /*token*/, uint64_t /*filePos*/, uint8_t* /*data*/, size_t /*len*/) {}
		virtual void OnSaveDataWriteEnd(const void* /*token*/) {}
	};

	// Registry & dispatch helpers (safe no-ops when no plugin is armed for the current title).
	void RegisterBuiltinPlugins();
	void RegisterPlugin(IPlugin* plugin);
	IPlugin* GetActive();

	void OnTitleLoaded();
	void OnFrameBoundary(int32_t& coreIndex);
	void Shutdown();

	bool IsGameplayRollbackEnabled();
	bool IsGameplayRollbackEligible();
	bool IsMatchActiveForSlot(uint8_t slotBit);
	uint8_t GetGcSlotMask();

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept;
	uint32_t ComputeGameplayChecksum(int32_t simFrame);
	std::string DescribeGameplayState();
	std::string LookupGameplayChecksumTrace(int32_t simFrame);
	void ReseedMatchPrngNow();
	void RequestReturnToCss();

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4],
	                            const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum);

	uint32_t GetSyntheticPrincipalId();
	std::string GetSyntheticAccountId();

	LocalPadSource GetActiveLocalPadSource();
	uint32_t GetActiveLocalGcPort();
	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);

	bool IsOverlayActive(bool padView);
	bool WantsOverlayRender(bool padView);
	void RenderOverlay(float windowWidth, float windowHeight, float fontSize);

	HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
	                                   picojson::object& res, std::string& errOut);

	bool ShouldSuppressSdMountSource();
	bool ShouldTrackSaveDataPath(std::string_view path);
	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len);
	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len);
	void OnSaveDataWriteEnd(const void* token);
} // namespace OnlinePlugin
