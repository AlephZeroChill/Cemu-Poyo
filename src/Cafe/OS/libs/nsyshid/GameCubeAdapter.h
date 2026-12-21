#pragma once

#include "Cafe/OS/libs/nsyshid/Backend.h"
#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace nsyshid
{
	// Emulated Nintendo Wii U GameCube Controller Adapter (WUP-028, VID 0x057E, PID 0x0337).
	//
	// Exposes a native 4-port GameCube controller adapter to Wii U titles (e.g. Smash 4 Wii U)
	// via nsyshid, backed by:
	//   1. Rollback netplay inputs (when Rollback::IsActive() && native GC rollback is active)
	//   2. Headless script inputs (CEMU_GC_SCRIPT / CEMU_GC_P{0..3}_SCRIPT)
	//   3. Physical USB WUP-028 / Mayflash / Lossless adapters via GameCubeControllerProvider
	//      (raw 8-bit coordinates, origin calibration, held-stick sanitization, 1000 Hz reads,
	//       and rumble forwarding)
	//   4. Optional fallback mapping from Cemu's configured EmulatedControllers (SDL/XInput/KB)
	class GameCubeAdapterDevice final : public Device
	{
	public:
		static constexpr uint16 kVendorId = 0x057E;
		static constexpr uint16 kProductId = 0x0337;

		GameCubeAdapterDevice();
		~GameCubeAdapterDevice() override;

		bool Open() override;
		void Close() override;
		bool IsOpened() override;

		ReadResult Read(ReadMessage* message) override;
		WriteResult Write(WriteMessage* message) override;

		bool GetDescriptor(uint8 descType,
		                   uint8 descIndex,
		                   uint16 lang,
		                   uint8* output,
		                   uint32 outputMaxLength) override;

		bool SetIdle(uint8 ifIndex, uint8 reportId, uint8 duration) override;
		bool SetProtocol(uint8 ifIndex, uint8 protocol) override;
		bool SetReport(ReportMessage* message) override;

		// Deterministic immediate report generation (no wall-clock sleeps), used by nsyshid
		// deterministic polling when Rollback::IsEnabled() is true.
		bool FillReportDeterministic(uint8* outBuf, uint32 maxLen, uint32& outBytes);
		void HandleWriteDeterministic(const uint8* data, uint32 len);

		bool IsPollingActive() const noexcept { return m_pollingActive.load(std::memory_order_acquire); }

		// Rollback state snapshot/restore for adapter polling/rumble state.
		void CaptureRollbackState(std::vector<uint8_t>& out) const;
		void RestoreRollbackState(const uint8_t*& p, const uint8_t* end);

		// Sample the local host GameCube controller for `port` (physical USB adapter preferred,
		// falling back to mapped EmulatedController if configured). Used by RollbackNet for
		// local input submission and subframe suggestions.
		static void RecenterRawPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept;
		static bool SampleLocalHostPad(uint32 port, GameCube::PadStatus& outPad, bool allowMappedFallback = true);
		static uint32 DetectFirstConnectedPhysicalPort();

		// Sample all 4 effective GameCube controller ports (priority: rollback -> script ->
		// live physical USB adapter / mapped fallback). Shared by nsyshid WUP-028 & nn_hpad.
		static void SampleEffectivePorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts);

		// Forward a single port's rumble state to the physical USB adapter (suppressed during
		// rollback re-simulation and gated by per-port rumble config & local player slot).
		static void ForwardPortRumble(uint32 port, bool rumble);
		static void SyncHostRumbleFromState();
		static void StopAllHostRumble();

		// Convert a GameCube::PadStatus to/from Rollback::PadInput (for unified script/net paths).
		static bool IsEmulationEnabled();

	private:
		void SampleAllPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts);
		void ApplyRumbleCommand(const uint8* data, uint32 len);

		std::atomic<bool> m_isOpened{false};
		std::atomic<bool> m_pollingActive{false};
		std::array<uint8_t, GameCube::kNumPorts> m_rumbleState{};
		mutable std::mutex m_mutex;
	};

	// Access the currently attached emulated GameCubeAdapterDevice (if any).
	std::shared_ptr<GameCubeAdapterDevice> GetActiveGameCubeAdapter();
	void SetActiveGameCubeAdapter(const std::shared_ptr<GameCubeAdapterDevice>& dev);
} // namespace nsyshid
