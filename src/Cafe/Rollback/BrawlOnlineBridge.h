#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <picojson.h>

namespace BrawlOnline
{
	constexpr const char* kAppVersion = "0.1.0";
#if defined(_WIN32)
	constexpr const char* kAppPlatform = "win";
#elif defined(__APPLE__)
	constexpr const char* kAppPlatform = "mac";
#elif defined(__aarch64__) || defined(_M_ARM64)
	constexpr const char* kAppPlatform = "linux-arm64";
#else
	constexpr const char* kAppPlatform = "linux";
#endif

	struct UserInfo
	{
		std::string uid;
		std::string playKey;
		std::string displayName;
		std::string connectCode;
		std::string latestVersion;
		bool loggedIn = false;
	};

	struct RoomMember
	{
		int slot = -1; // 0-based (0..3)
		std::string displayName;
		std::string connectCode;
		std::string controller; // "gc" | "wiimote" | "pro" | "vpad"
		std::string host;
		uint16_t port = 0;
		std::string lanHost;
		uint16_t lanPort = 0;
		std::string host6;
		uint16_t port6 = 0;
	};

	struct ModsRoomConfig
	{
		bool active = false;
		bool isHost = false;
		std::string joinCode;
		std::string buildHash;
		std::string buildName;
		bool isPublic = true;
		std::string controller = "gc";
		int delay = 2; // 0-9
		uint16_t localPort = 0;
		int localPad = 0;
		uint64_t rtc = 1767225600ULL; // 2026-01-01 00:00:00 UTC (matches BrawlOnline Machine::Options::rtc)
		uint64_t startBootFrame = 1;
	};

	struct HudSnapshot
	{
		bool active = false;
		bool inRoom = false;
		std::string roomCode;
		std::string roomState; // "joining" | "in" | "left" | "direct"
		std::string error;
		int localSlot = 0;
		int numPlayers = 0;
		int inputDelay = 0;
		double peerRttMs = -1.0;
		uint64_t rollbacks = 0;
		uint64_t maxRollbackDepth = 0;
		uint64_t desyncs = 0;
		int32_t gekkoFrame = 0;
		bool connected = false;
		struct SlotInfo
		{
			bool occupied = false;
			bool connected = false;
			std::string name;
			std::string code;
			double rttMs = -1.0;
		};
		SlotInfo slots[4]{};
	};

	// Resolve BrawlOnline Online directory (<User>/Online/ or --online-dir).
	fs::path GetOnlineDir();
	std::string GetMatchmakingHost();
	uint16_t GetMatchmakingPort();

	// Parse --mods-room / PPR_MODS_ROOM JSON (if present) into a ModsRoomConfig.
	bool ParseModsRoomConfig(ModsRoomConfig& out, std::string* errorOut = nullptr);

	// Lifecycle: starts user.json watcher, optional ENet mm client & mods-request/mods-room handoff thread.
	void Start();
	void Shutdown();

	// Poll/query user state (thread-safe; never exposes playKey in status JSON).
	UserInfo GetUserInfo();
	bool IsModsRoomActive();
	bool TakeQuitRequest();

	// Session state updates pushed from RollbackNet for mods-room.json & ImGui HUD.
	void UpdateSessionTelemetry(const picojson::object& sessionJson, const HudSnapshot& hud);
	HudSnapshot GetHudSnapshot();

	// Harness & launcher JSON endpoints (exact BrawlOnline schemas).
	picojson::object GetOnlineStatusJson();
	picojson::object GetModsStatusJson();
	std::optional<std::string> HandleModsRequest(const picojson::object& args);

	// Compute deterministic Wii U content fingerprint for build verification in peer handshakes.
	std::string ComputeContentBuildHash();
}
