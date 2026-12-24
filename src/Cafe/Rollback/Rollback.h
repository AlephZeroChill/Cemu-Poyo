#pragma once

#include "input/api/GameCube/GCPadStatus.h"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

struct PPCInterpreter_t;

namespace Rollback
{
	// True when CEMU_ROLLBACK=1 (or CEMU_ROLLBACK_TEST=1 or CEMU_NET_PEER is set).
	bool IsEnabled();

	// True when networked rollback (CEMU_NET_PEER) is configured.
	bool IsNetEnabled();
	// Live rollback session & controller slot accessors (used by vpad/padscore/nsyshid/nn_hpad/Smash4Online).
	bool IsNetConnected();
	bool IsSessionRunning();
	int GetLocalPlayerSlot();
	int GetNetNumPlayers();
	uint8_t GetNetActiveSlotMask();
	bool IsGCMode();
	uint8_t GetGCModeSlotMask();
	uint32_t GetLocalGCPhysicalPort();
	int GetEffectiveInputDelay();
	void SetUserInputDelay(int delay);
	bool ShouldDeliverHostRumbleForSlot(int guestRollbackSlot);

	// Initialize deterministic virtual clock from boot (frame 0) when networked rollback is active.
	void InitDeterministicBootClock();

	// True once the deterministic rollback session is actively running (virtual clock + snapshots active).
	bool IsActive();

	// True while re-simulating rolled-back frames (enables GPU-skip and audio output mute).
	bool IsResimulating();

	// Opt-in via CEMU_ROLLBACK_SKIP_DSP=1: skip AX audio/DSP frame ticks during silent resimulation.
	// Cuts ~0.8-1.0 ms/frame on software-DSP games (e.g. Smash 4 Core 2), at the cost of diverging
	// guest audio RAM/timebase between peers (incompatible with full-RAM GekkoNet desync hashing).
	bool IsSkipDspOnResimEnabled();

	// Ensure a guest RAM buffer is writable before host OS syscalls (e.g. fread/read) write into it.
	void EnsureWritable(void* ptr, size_t size);

	// Deterministic virtual cycle counter (replaces RDTSC when IsActive()).
	uint64_t GetVirtualCycles();

	// Advance virtual clock by executed guest cycles after a timeslice on coreIndex.
	void AdvanceExecutedCycles(uint64_t coreCycles);

	// Called from __OSThreadCoreIdle on the single scheduler thread when all 3 cores are idle.
	// Advances virtual clock directly to the next scheduled event (VSync / AX / Alarm).
	void AdvanceIdleToNextEvent(uint64_t soonestAlarmTimerTick);

	// Called from __OSThreadCoreIdle on every scheduler loop iteration to fire deterministic
	// VSync, AX audio frame, and Alarm updates strictly from virtual time.
	void TickDeterministicEvents();

	// Called from gx2Export_GX2SwapScanBuffers on the GX2 main core after GPU drain (normal frame)
	// or synthetic swap (resim frame). Marks a pending frame boundary; caller then yields to the
	// scheduler idle fiber where HandleBoundary() executes off all guest fiber stacks.
	void MarkFrameBoundary();

	// True when a frame swap boundary is pending handling on the scheduler idle fiber.
	bool HasPendingBoundary();

	// Executes on g_idleLoopFiber[0] (off all guest stacks!): captures frame delta snapshot,
	// drives self-test or netplay rollback/restore, and updates coreIndex if restored.
	void HandleBoundary(int32_t& coreIndex);

	// Current rollback frame index (0 before active, monotonic per simulation frame, rewinds on rollback).
	uint64_t GetSimFrame();
	// Monotonic boot swap counter (increments on every rendered frame boundary from boot).
	uint64_t GetBootSwapCount();
	// Deterministic console RTC (seconds since 2000-01-01 UTC; default 2026-01-01 00:00:00 UTC).
	uint64_t GetDeterministicRtcSecondsSince2000();

	// Wait until GetBootSwapCount() >= targetFrame (returns true if reached, false on timeout).
	bool WaitForBootFrame(uint64_t targetFrame, uint64_t timeoutMs);
	// Pause/resume/step at clean frame boundaries (for BrawlOnline --harness-port).
	void SetHarnessPaused(bool paused);
	bool IsHarnessPaused();
	void RequestHarnessFrameAdvance(uint64_t frames);

	// Harness runtime netplay & timing diagnostics
	std::optional<std::string> HarnessNetplayHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int delay, bool gcMode, uint64_t startBootFrame);
	std::optional<std::string> HarnessNetplayJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                              int slot, int delay, bool gcMode, uint64_t startBootFrame);
	std::optional<std::string> HarnessNetplayStart();
	void HarnessNetplayLeave();
	void FillHarnessNetplayStatus(picojson::object& out);
	void FillHarnessRollbackTimings(picojson::object& out);
	void ShutdownAll();

	// ---- Gameplay-Only Rollback (Layer A: BaseSnapshot + per-match engage/disengage) ----
	// All four lifecycle calls execute on g_idleLoopFiber[0] inside HandleBoundary().
	bool CaptureBaseSnapshot(int32_t coreIndex);
	bool HasBaseSnapshot();
	bool RestoreBaseSnapshot(int32_t& coreIndex);
	bool EngageGameplayMatchRollback(int32_t coreIndex, bool startNetSession);
	void DisengageGameplayMatchRollback();
	uint64_t GetCurrentMatchRamHash();
	uint64_t GetCachedMatchRamHash();
	struct NetHudMetrics
	{
		bool connected = false;
		bool peerDisconnected = false;
		int localSlot = 0;
		std::string remoteName;
		std::string remoteCode;
		int avgPingMs = -1;
		uint64_t maxRollbackDepth = 0;
		uint64_t rollbacksTriggered = 0;
		int inputDelay = 0;
		uint64_t desyncs = 0;
		uint64_t simFrame = 0;
		uint64_t stallMs = 0;
	};
	NetHudMetrics GetNetHudMetrics();
	bool HasPeerDisconnected();
	struct GameplayNetPeer
	{
		int slot = 0;
		bool isLocal = false;
		std::string host;
		uint16_t port = 0;
		std::string host6;
		uint16_t port6 = 0;
		std::string name;
		std::string code;
	};
	std::optional<std::string> ConfigureGameplayNetHandover(int localSlot, uint16_t localPort,
	                                                        const std::vector<GameplayNetPeer>& peers,
	                                                        int delay, bool gcMode, uint8_t gcSlotMask = 0);

	// Returns true and writes deterministic input for (simFrame, channel) when rollback input override is active.
	// Buttons use VPAD bitmask (0x8000=A, 0x4000=B, 0x2000=X, 0x1000=Y, etc.); stick in [-1, 1].
	struct PadInput
	{
		uint32_t buttons = 0;
		float lx = 0.0f;
		float ly = 0.0f;
		float rx = 0.0f;
		float ry = 0.0f;
		float triggerL = 0.0f;
		float triggerR = 0.0f;
		bool hasRawGC = false;
		GameCube::PadStatus rawGC{};
	};
	bool TryGetRollbackInput(int32_t channel, PadInput& out);
	bool TryGetRollbackGCInput(int32_t port, GameCube::PadStatus& out);

	struct ReplayPlaybackFrame
	{
		uint32_t frame = 0;
		uint8_t portsMask = 0;
		uint32_t checksum = 0;
		std::array<PadInput, 4> inputs{};
		std::array<GameCube::PadStatus, 4> gcInputs{};
	};
	void SetReplayPlayback(bool active, uint8_t portsMask, uint8_t gcSlotMask, std::vector<ReplayPlaybackFrame> frames);
	bool IsReplayPlaybackActive() noexcept;
	void GetReplayPlaybackStats(bool& active, uint32_t& totalFrames, uint32_t& mismatches);
	void FlushReplayRecording();
	void ClearReplayRecording();

	// ---- Subsystem snapshot hooks (implemented by each subsystem, invoked by Rollback) ----
	struct ThreadSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct AlarmSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct Gx2SubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct AudioSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};
	struct VpadSubsystemSnapshot
	{
		std::vector<uint8_t> data;
	};

	// Returns true when a retired host thread/alarm graveyard entry cannot be
	// referenced by either live rollback history (>= oldestRetainedEpoch) or
	// an active immutable BaseSnapshot (captured at pinnedBaseEpoch after ++epoch).
	inline bool CanPruneGraveyardEntry(uint64_t createEpoch,
	                                   uint64_t destroyEpoch,
	                                   uint64_t oldestRetainedEpoch,
	                                   uint64_t pinnedBaseEpoch = 0) noexcept
	{
		if (oldestRetainedEpoch == 0 || destroyEpoch >= oldestRetainedEpoch)
			return false;
		if (pinnedBaseEpoch == 0)
			return true;
		return (createEpoch >= pinnedBaseEpoch) || (destroyEpoch < pinnedBaseEpoch);
	}
}

// Subsystem snapshot/restore functions declared in their respective namespaces:
namespace coreinit
{
	struct RollbackThreadsSnapshot;
	uint64_t Rollback_CaptureThreads(std::shared_ptr<RollbackThreadsSnapshot>& out);
	void Rollback_RestoreThreads(const std::shared_ptr<RollbackThreadsSnapshot>& in);
	void Rollback_RestoreThreadsHostState(const std::shared_ptr<RollbackThreadsSnapshot>& in);
	void Rollback_RebuildCoreRunQueueCounts();
	void Rollback_PruneThreads(uint64_t oldestRetainedEpoch, uint64_t pinnedBaseEpoch = 0);
	size_t Rollback_GetThreadsSnapshotBytes(const std::shared_ptr<RollbackThreadsSnapshot>& in);
	uint64_t Rollback_HashThreads();
	uint64_t Rollback_CaptureAlarms(std::vector<uint8_t>& out);
	void Rollback_RestoreAlarms(const std::vector<uint8_t>& in);
	void Rollback_PruneAlarms(uint64_t oldestRetainedEpoch, uint64_t pinnedBaseEpoch = 0);
	uint64_t Rollback_GetSoonestAlarmTick();
}

namespace GX2
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace TCL
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
	void Rollback_AdvanceRetireMarkerFake(void* timestampOutBe64);
	void Rollback_WaitGpuIdle(bool abortPendingDraws = false);
	bool Rollback_ShouldAbortDraws();
	void Rollback_WaitGpuMarker(uint64_t targetHostSeq);
	uint64_t Rollback_GetHostSubmittedMarker();
	void Rollback_MarkFrameHasGpuGuestWrite();
	bool Rollback_ConsumeFrameHasGpuGuestWrite();
}

namespace snd_core
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
	void AXOut_updateDeterministic();
}

namespace vpad
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace padscore
{
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace nsyshid
{
	uint64_t Rollback_GetSoonestEventCycle();
	void Rollback_TickDeterministic(uint64_t virtualCycles);
	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);
}

namespace H264
{
	struct RollbackSnapshot;
	std::shared_ptr<RollbackSnapshot> Rollback_CaptureState();
	void Rollback_RestoreState(const std::shared_ptr<RollbackSnapshot>& snap);
}

void LatteTiming_CaptureRollbackState(std::vector<uint8_t>& out);
void LatteTiming_RestoreRollbackState(const std::vector<uint8_t>& in);
