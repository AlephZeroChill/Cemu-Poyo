#pragma once

#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <picojson.h>

struct GekkoSession;
struct GekkoNetAddress;
struct GekkoNetResult;

namespace Rollback
{
	constexpr int kMaxNetPlayers = 4;
	constexpr int kMaxTrackedRollbackDepth = 16;

	struct GekkoAdvanceOp
	{
		int32_t frame = 0;
		bool rollingBack = false;
		bool saveAfter = false;
		int32_t saveFrame = 0;
		uint32_t* checksumOut = nullptr;
		uint8_t numPlayers = 2;
		uint8_t activeSlotMask = 0x3;
		PadInput inputs[kMaxNetPlayers]{};
		GameCube::PadStatus gcInputs[kMaxNetPlayers]{};
	};

	struct NetStats
	{
		uint64_t framesSimulated = 0;
		uint64_t rollbacksTriggered = 0;
		uint64_t rollbackFramesTotal = 0;
		uint64_t maxRollbackDepth = 0;
		std::array<uint64_t, kMaxTrackedRollbackDepth + 1> byDepth{};
		uint64_t stallWaits = 0;
		uint64_t packetsSent = 0;
		uint64_t packetsReceived = 0;
		uint64_t suggestionsSent = 0;
		uint64_t suggestionsReceived = 0;
		uint64_t desyncsDetected = 0;
	};

	// Built directly on BrawlOnline.net's GekkoNet + Subframe Rollback ('S' v1 input suggestions +
	// WorseCost suggestion judge + gekko_frames_ahead pacing), supporting 2-4 players via:
	//   - BrawlOnline --mods-room / PPR_MODS_ROOM (ENet mm rooms + mods-endpoint NAT probe)
	//   - BrawlOnline --machine-session / PPR_MACHINE_SESSION (direct 2-4P JSON)
	//   - Harness netplay_host / netplay_join / netplay_start
	//   - Legacy CEMU_NET_PEER env vars
	class RollbackNet
	{
	public:
		bool InitFromEnv();
		bool IsConfigured() const { return m_configured.load(std::memory_order_acquire); }
		bool IsConnected() const { return m_connected.load(std::memory_order_acquire); }
		bool IsRoomMode() const { return m_roomMode; }
		bool SubframeEnabled() const { return m_subframeEnabled; }
		bool IsGCMode() const { return m_gcMode; }
		int LocalPlayer() const { return m_localPlayer; }
		int NumPlayers() const { return m_numPlayers; }
		int MaxRollback() const { return m_maxRollback; }
		uint64_t StartBootFrame() const { return m_startBootFrame; }
		uint64_t SessionFrames() const { return m_sessionFrames; }
		uint64_t SessionRtc() const { return m_rtc; }
		std::string ProbeState() const;

		// Live updates from BrawlOnlineBridge (any thread)
		void UpdateRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
		                       const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed);
		void SetInputDelay(int delay);
		void SetControllerMode(const std::string& controller);

		// Harness runtime direct-netplay controls (127.0.0.1 / LAN 2-4P without mm)
		std::optional<std::string> ConfigureDirectHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
		                                               int delay, bool gcMode, uint64_t startBootFrame = 0);
		std::optional<std::string> ConfigureDirectJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
		                                               int slot, int delay, bool gcMode, uint64_t startBootFrame = 0);
		std::optional<std::string> RequestDirectStart();
		bool BeginSessionAtBoundary(uint64_t bootSwapCount);
		void StopSession();
		// Called at a frame boundary after the scheduler has discarded pending GekkoNet ops.
		void EndSession();
		bool FailSession(std::string error);

		// Starts the GekkoNet session and runs S0 + content-hash handshake across all peers.
		bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs = 30000);

		// Pump UDP socket (including optional simulated latency queue) and demux BrawlOnline 'S' subframe suggestions.
		void PollNetwork();

		// Submit local input for the next frame and ask GekkoNet for the next batch of Save/Load/Advance ops.
		bool StepSession(
			const PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<GekkoAdvanceOp>& outOps);

		// Read local input from optional CEMU_NET_SCRIPT (supports subframe fractional timestamps).
		bool TryReadLocalScriptInput(uint64_t frameIndex, double subframePhase, PadInput& out) const;

		// Pace 60 Hz frame with BrawlOnline's gekko_frames_ahead() speed adjustment,
		// polling PollNetwork() + sending BrawlOnline 'S' subframe input suggestions at ~1000 Hz during the wait.
		void PaceAndSampleSubframe(uint64_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

		// Telemetry snapshots for BrawlOnline mods-room.json, --harness-port, and ImGui HUD.
		picojson::object BuildNetplayStatusJson() const;

		const NetStats& Stats() const { return m_stats; }
		void LogSummary() const;
		void Shutdown();

	private:
#pragma pack(push, 1)
		struct WireInput
		{
			uint32_t buttons = 0;
			int16_t lx = 0;
			int16_t ly = 0;
			int16_t rx = 0;
			int16_t ry = 0;
			uint8_t tl = 0;
			uint8_t tr = 0;
			bool operator==(const WireInput& o) const
			{
				return buttons == o.buttons && lx == o.lx && ly == o.ly &&
				       rx == o.rx && ry == o.ry && tl == o.tl && tr == o.tr;
			}
			bool operator!=(const WireInput& o) const { return !(*this == o); }
		};
#pragma pack(pop)
		static_assert(sizeof(WireInput) == 14);

		struct PeerSlot
		{
			bool active = false;
			bool isLocal = false;
			int slot = -1;
			std::string host;
			uint16_t port = 0;
			uint32_t ipv4Net = 0; // cached network-order IPv4
			int gekkoHandle = -1;
			bool connected = false;
			bool helloReceived = false;
			bool helloAcked = false;
			double rttMs = -1.0;
			std::string name;
			std::string code;
		};

		struct PendingPacket
		{
			int fromSlot = -1;
			std::vector<uint8_t> bytes;
		};

		bool EnsureSocketBoundLocked();
		void CloseSocketLocked();
		std::optional<std::string> ConfigureDirect(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
		                                           int slot, int delay, bool gcMode, uint64_t startBootFrame);
		void RunMmEndpointProbe(const std::string& mmHost, uint16_t mmPort, const std::string& token);
		int MatchPeerSlotByAddr(uint32_t ipv4Net, uint16_t portHost) const;
		int FindPeerSlotByGekkoHandle(int handle) const;
		void SendRawPacketToSlot(int slot, const void* data, size_t len);
		void SendRawPacketBroadcast(const void* data, size_t len);

		WireInput PackInput(const PadInput& p) const;
		PadInput UnpackInput(const WireInput& w) const;
		static GameCube::PadStatus WireToGCPad(const WireInput& w);
		static WireInput GCPadToWire(const GameCube::PadStatus& gc);
		static bool MeaningfulChange(const WireInput& prev, const WireInput& next, bool gcMode);
		static unsigned int SuggestionWorseCost(const unsigned char* prevBytes,
		                                        const unsigned char* suggBytes,
		                                        const unsigned char* realBytes);
		static void OnHardwareGCReport(uint32_t adapterIdx, uint32_t port,
		                               const GameCube::PadStatus& status, GameCube::Clock::time_point t);

		void SendSubframeSuggestion(int32_t frame, const WireInput& input);
		void ProcessGekkoSessionEvents();
		void DrainSocketIntoQueues();
		void IoThreadMain();
		void StartIoThread();
		void StopIoThread();
		bool CheckStartup(const char* timeoutError);
		bool MarkRunning();
		void CacheGekkoTelemetry();
		picojson::object BuildSessionJsonLocked() const;
		BrawlOnline::HudSnapshot BuildHudSnapshotLocked() const;
		void PushTelemetryToBridge() const;

		// GekkoNetAdapter static trampoline hooks
		static void AdapterSend(::GekkoNetAddress* addr, const char* data, int length);
		static ::GekkoNetResult** AdapterReceive(int* length);
		static void AdapterFree(void* dataPtr);

		std::atomic<bool> m_configured{ false };
		std::atomic<bool> m_connected{ false };
		std::atomic<bool> m_stopRequested{ false };
		bool m_roomMode = false;
		bool m_subframeEnabled = true;
		std::atomic<bool> m_gcMode{false};
		uint32_t m_gcLocalPort = 0;
		uint64_t m_lastHwSuggestNs = 0;
		int32_t m_hwCrossFrame = -1;
		intptr_t m_sock = -1;
		bool m_wsaStarted = false;
		int m_localPlayer = 0;
		int m_numPlayers = 2;
		int m_localPort = 0;
		std::string m_peerHost;
		int m_peerPort = 0;
		int m_inputDelay = 2;
		int m_maxRollback = 8;
		uint64_t m_startBootFrame = 1;
		uint64_t m_sessionFrames = 0;
		uint64_t m_rtc = 1767225600ULL;
		uint64_t m_simLatencyNs = 0;
		uint64_t m_nextFrameWallNs = 0;

		mutable std::mutex m_metaMtx;
		std::array<PeerSlot, kMaxNetPlayers> m_peers{};
		std::string m_lastError;
		std::string m_phase = "idle";
		std::string m_probeState;
		std::string m_lastProbeToken;
		std::string m_localPublicHost;
		std::string m_localLanHost;
		bool m_roomReadyForStart = false;
		bool m_startRequested = false;
		bool m_sessionInProgress = false;
		// The scheduler publishes these snapshots for the harness and room bridge.
		NetStats m_publishedStats{};
		int32_t m_publishedFrame = 0;
		int32_t m_publishedConfirmedFrame = -1;
		float m_publishedFramesAhead = 0.0f;

		GekkoSession* m_gekko = nullptr;
		int m_localHandle = -1;
		int m_appliedInputDelay = 0;
		int32_t m_lastLocalSubmitFrame = -1;
		bool m_sessionStarted = false;
		bool m_startupPeerDisconnected = false;
		uint64_t m_startupDeadlineNs = 0;

		// Subframe suggestion sender state (mirrors BrawlOnline InputSuggest.cpp)
		WireInput m_lastSentLocal{};
		WireInput m_lastKnownByPeer{};
		uint32_t m_suggestSeq = 0;
		int32_t m_lastSuggestFrame = -1;

		// Queued packets (demuxed from 'S' suggestions & 'H' hello)
		struct QueuedPkt
		{
			PendingPacket pkt;
			uint64_t deliverNs = 0;
		};
		std::vector<QueuedPkt> m_delayQueue;
		std::vector<PendingPacket> m_readyPackets;
		std::vector<PendingPacket> m_gekkoInbox;
		std::vector<::GekkoNetResult*> m_adapterResults;

		// 1000 Hz background UDP receive + BrawlOnline 'S' subframe suggestion thread
		std::thread m_ioThread;
		std::atomic<bool> m_ioStop{ false };
		std::mutex m_ioMtx;
		bool m_subframeActive = false;
		uint64_t m_curFrameStartNs = 0;
		uint64_t m_curFramePeriodNs = 16'666'667ULL;
		int32_t m_subframeTargetGekkoFrame = 0;
		uint64_t m_subframeScriptIdx = 0;
		std::atomic<uint64_t> m_ioPacketsSent{ 0 };
		std::atomic<uint64_t> m_ioPacketsReceived{ 0 };
		std::atomic<uint64_t> m_ioSuggestionsSent{ 0 };

		// Optional scripted inputs (supports fractional startF/endF for subframe suggestion tests)
		struct ScriptEntry { double startF, endF; uint32_t buttons; float lx, ly; };
		std::vector<ScriptEntry> m_script;

		NetStats m_stats{};
	};
}
