#pragma once

#include "Cafe/Rollback/Rollback.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct GekkoSession;
struct GekkoNetAddress;
struct GekkoNetResult;

namespace Rollback
{
	struct GekkoAdvanceOp
	{
		int32_t frame = 0;
		bool rollingBack = false;
		bool saveAfter = false;
		int32_t saveFrame = 0;
		uint32_t* checksumOut = nullptr;
		PadInput inputs[2]{};
		GameCube::PadStatus gcInputs[2]{};
	};

	struct NetStats
	{
		uint64_t framesSimulated = 0;
		uint64_t rollbacksTriggered = 0;
		uint64_t rollbackFramesTotal = 0;
		uint64_t maxRollbackDepth = 0;
		uint64_t stallWaits = 0;
		uint64_t packetsSent = 0;
		uint64_t packetsReceived = 0;
		uint64_t suggestionsSent = 0;
		uint64_t suggestionsReceived = 0;
		uint64_t desyncsDetected = 0;
	};

	// Built directly on BrawlOnline.net's GekkoNet (commit 589564dd) + Subframe Rollback
	// ('S' v1 input suggestions + WorseCost suggestion judge + gekko_frames_ahead pacing).
	class RollbackNet
	{
	public:
		bool InitFromEnv();
		bool IsConfigured() const { return m_configured; }
		bool IsConnected() const { return m_connected; }
		bool SubframeEnabled() const { return m_subframeEnabled; }
		bool IsGCMode() const { return m_gcMode; }
		int LocalPlayer() const { return m_localPlayer; }
		int InputDelay() const { return m_inputDelay; }
		int MaxRollback() const { return m_maxRollback; }
		uint64_t StartBootFrame() const { return m_startBootFrame; }
		uint64_t SessionFrames() const { return m_sessionFrames; }
		int32_t CurrentGekkoFrame() const;
		int32_t ConfirmedGekkoFrame() const;

		// Starts the GekkoNet session and runs sync handshake (verifies identical S0 checksum across peers).
		bool StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs = 30000);

		// Pump UDP socket (including optional simulated latency queue) and demux BrawlOnline 'S' subframe suggestions.
		void PollNetwork();

		// Submit local input for the next frame and ask GekkoNet for the next batch of Save/Load/Advance ops.
		// Invokes `onSave(frame, checksumOut)` and `onLoad(frame)` immediately for initial/load events,
		// and fills `outOps` with the ordered AdvanceEvent sequence to simulate.
		bool StepSession(
			const PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<GekkoAdvanceOp>& outOps);

		// Read local input from optional CEMU_NET_SCRIPT (supports subframe fractional timestamps for testing!).
		// `subframePhase` in [0.0, 1.0): 0.0 at frame read, >0.0 during mid-frame subframe suggestion sampling.
		bool TryReadLocalScriptInput(uint64_t frameIndex, double subframePhase, PadInput& out) const;

		// Pace 60 Hz frame with BrawlOnline's gekko_frames_ahead() speed adjustment,
		// polling PollNetwork() + sending BrawlOnline 'S' subframe input suggestions at ~1000 Hz during the wait!
		void PaceAndSampleSubframe(uint64_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal);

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

		void SendRawPacket(const void* data, size_t len);
		void SendSubframeSuggestion(int32_t frame, const WireInput& input);
		void ProcessGekkoSessionEvents();
		void DrainSocketIntoQueues();
		void IoThreadMain();
		void StartIoThread();
		void StopIoThread();

		// GekkoNetAdapter static trampoline hooks
		static void AdapterSend(::GekkoNetAddress* addr, const char* data, int length);
		static ::GekkoNetResult** AdapterReceive(int* length);
		static void AdapterFree(void* dataPtr);

		bool m_configured = false;
		bool m_connected = false;
		bool m_subframeEnabled = true;
		bool m_gcMode = false;
		uint32_t m_gcLocalPort = 0;
		uint64_t m_lastHwSuggestNs = 0;
		int32_t m_hwCrossFrame = -1;
		intptr_t m_sock = -1;
		bool m_wsaStarted = false;
		int m_localPlayer = 0;
		int m_localPort = 7000;
		std::string m_peerHost;
		int m_peerPort = 7001;
		int m_inputDelay = 2;
		int m_maxRollback = 8;
		uint64_t m_startBootFrame = 3450;
		uint64_t m_sessionFrames = 300;
		uint64_t m_simLatencyNs = 0;
		uint64_t m_nextFrameWallNs = 0;

		GekkoSession* m_gekko = nullptr;
		int m_localHandle = -1;
		int m_remoteHandle = -1;
		bool m_sessionStarted = false;

		// Subframe suggestion sender state (mirrors BrawlOnline InputSuggest.cpp)
		WireInput m_lastSentLocal{};
		WireInput m_lastKnownByPeer{};
		uint32_t m_suggestSeq = 0;
		int32_t m_lastSuggestFrame = -1;

		// Queued GekkoNet packets (demuxed from 'S' suggestions & 'H' hello)
		struct QueuedPkt
		{
			std::vector<uint8_t> bytes;
			uint64_t deliverNs = 0;
		};
		std::vector<QueuedPkt> m_delayQueue;
		std::vector<std::vector<uint8_t>> m_readyPackets;
		std::vector<std::vector<uint8_t>> m_gekkoInbox;
		std::vector<::GekkoNetResult*> m_adapterResults;

		// 1000 Hz background UDP receive + BrawlOnline 'S' subframe suggestion thread
		std::thread m_ioThread;
		std::atomic<bool> m_ioStop{false};
		std::mutex m_ioMtx;
		bool m_subframeActive = false;
		uint64_t m_curFrameStartNs = 0;
		uint64_t m_curFramePeriodNs = 16'666'667ULL;
		int32_t m_subframeTargetGekkoFrame = 0;
		uint64_t m_subframeScriptIdx = 0;
		std::atomic<uint64_t> m_ioPacketsSent{0};
		std::atomic<uint64_t> m_ioPacketsReceived{0};
		std::atomic<uint64_t> m_ioSuggestionsSent{0};

		// Optional scripted inputs (supports fractional startF/endF for subframe suggestion tests!)
		struct ScriptEntry { double startF, endF; uint32_t buttons; float lx, ly; };
		std::vector<ScriptEntry> m_script;

		NetStats m_stats{};
	};
}
