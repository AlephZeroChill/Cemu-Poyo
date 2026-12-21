#include "Cafe/Rollback/BrawlOnlineCoreAdapter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Host.h"
#include "BrawlOnline/Online/Chat.h"
#include "BrawlOnline/Online/GameAlive.h"
#include "BrawlOnline/Online/GameSetup.h"
#include "BrawlOnline/Online/Ipv6.h"
#include "BrawlOnline/Online/Matchmaking.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "BrawlOnline/Online/QuickChat.h"
#include "BrawlOnline/Online/Ranked.h"
#include "BrawlOnline/Online/RecentCodes.h"
#include "BrawlOnline/Online/RoomMessages.h"
#include "BrawlOnline/Online/Rooms.h"
#include "BrawlOnline/Online/RoomWatch.h"
#include "BrawlOnline/Online/SetFormat.h"
#include "BrawlOnline/Online/Spectate.h"
#include "BrawlOnline/Online/User.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "BrawlOnline/Rollback/ReplayFile.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/LogManager.h"
#endif

namespace BrawlOnlineCore
{
	namespace
	{
		std::mutex g_mtx;
		bool g_initialized = false;
		HostCallbacks g_callbacks;

#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		class CemuHost final : public ::BrawlOnline::Host
		{
		public:
			u8* GuestPointer(u32, u32) override { return nullptr; }
			u8* Mem1() override { return nullptr; }
			u32 Mem1Size() const override { return 0; }
			u8* Mem2() override { return nullptr; }
			u32 Mem2Size() const override { return 0; }
			void MarkDirty(u32, u32) override {}

			void OnScreenMessage(std::string_view text, u32 ms, u32 argb) override
			{
				HostCallbacks cb;
				{
					std::lock_guard lk(g_mtx);
					cb = g_callbacks;
				}
				if (cb.onScreenMessage)
					cb.onScreenMessage(std::string(text), ms, argb);
			}

			GCPadStatus LocalPad(int) override { return {}; }
			bool LeaveButtonsHeld() override { return false; }

			void StopGame() override
			{
				HostCallbacks cb;
				{
					std::lock_guard lk(g_mtx);
					cb = g_callbacks;
				}
				if (cb.onStopGame)
					cb.onStopGame();
			}

			void QueueHostJob(std::function<void()> job) override
			{
				if (job)
					job();
			}

			std::string GameId() const override
			{
				if (const char* env = std::getenv("CEMU_BRAWL_ONLINE_GAME_ID"); env && env[0])
					return env;
				return "SM4U01";
			}
			int Revision() const override { return 304; }
		};

		class CemuEngine final : public ::BrawlOnline::Engine
		{
		public:
			::BrawlOnline::EngineIdentity Identity() const override { return { "cemu-poyo", "0.1.0" }; }

			void ContinueFrame() override {}
			void SkipFrame() override {}
			void BackToLoopTop() override {}
			void FinishFrameEnd() override {}
			void CallFromLoopTop(u32, std::initializer_list<u32>) override {}
			u32 Gpr(int) const override { return 0; }
			void SaveGuestRegs(::BrawlOnline::GuestRegs*) const override {}
			void RestoreGuestRegs(const ::BrawlOnline::GuestRegs&) override {}
			bool CpuRunning() const override { return true; }

			u64 GetTicks() const override { return 0; }
			u32 GetTicksPerSecond() const override { return 62'156'250u; }
			u32 GetTicksPerField() const override { return 1'036'974u; }
			u64 GetFakeTimeBase() const override { return 0; }
			bool IsRollbackResimulating() const override { return false; }
			void SetRollbackResimulating(bool) override {}
			void SetRollbackLoadWait(bool) override {}
			void SetRollbackAudioWaits(bool) override {}
			void AddRollbackAudioPause(s64) override {}
			void SetRollbackSpeedAdjustment(double) override {}
			void AdvanceThrottle(DT) override {}
			void SetPresentPacing(bool) override {}
			void SetPacedSleepLead(PacedSleepLead) override {}
			void ResetThrottleToNow() override {}
			void BeginRollbackBurst() override {}
			DT TakeMaxBehindSchedule() override { return DT::zero(); }
			std::optional<TimePoint> ScheduledHostTime() override { return std::nullopt; }
			void SleepUntil(TimePoint tp) override { std::this_thread::sleep_until(tp); }

			void BeginRegionMode(const Ranges&, const Ranges&) override {}
			void EndRegionMode() override {}
			void ToggleFrameSave() override {}
			void SaveFrame(s64) override {}
			bool LoadFrame(int) override { return false; }
			int SlotsBackForTag(s64) const override { return -1; }
			int RingCount() const override { return 0; }
			std::optional<PhysRange> MailboxRegion() const override { return std::nullopt; }
			void SetMailboxRegion(u32, u32) override {}
			std::vector<std::pair<std::string, double>> SnapshotStats() const override { return {}; }
			std::vector<std::pair<u32, u64>> PartialGranuleSkips() const override { return {}; }
		};

		CemuHost g_host;
		CemuEngine g_engine;
		std::optional<MatchHandover> g_pendingHandover;
		Online::P2PLink g_pendingLink;
		std::string g_sessionPhase = "idle";
		std::string g_onlineDir;
		std::array<u8, 16> g_activeSpectateUid{};
		bool g_activeSpectateGame = false;

		struct ReplayWriterState
		{
			bool active = false;
			std::string path;
			std::string lastPath;
			std::array<u8, 16> uid{};
			Gprb::Replay::Writer writer;
			std::vector<ReplayFrameRecord> pendingFrames;
			uint32_t framesRecorded = 0;
			uint32_t spectateChunks = 0;
		};
		ReplayWriterState g_replay;

		void FlushPendingReplayFramesLocked()
		{
			if (!g_replay.active || g_replay.pendingFrames.empty())
				return;
			Gprb::Replay::FrameChunk fc{};
			fc.first_frame = g_replay.pendingFrames.front().frame;
			fc.ports = 0;
			for (const auto& f : g_replay.pendingFrames)
			{
				fc.ports |= f.portsMask;
				Gprb::Replay::Slots slots{};
				for (int s = 0; s < Gprb::Replay::PORTS; ++s)
				{
					if (f.portsMask & (1u << s))
						std::memcpy(slots.data() + static_cast<size_t>(s) * Gprb::Replay::PAD_SIZE, f.padSlots[s].data(), Gprb::Replay::PAD_SIZE);
					else
						Gprb::Replay::SetNoController(&slots, s);
				}
				fc.pads.push_back(slots);
				fc.checksums.push_back(f.checksum);
			}
			const auto raw = Gprb::Replay::EncodeFrames(fc);
			if (auto chunk = Gprb::Replay::EncodeChunk(Gprb::Replay::CHUNK_FRMS, Gprb::Replay::FLAG_DEFLATE, raw))
			{
				g_replay.writer.AppendChunk(*chunk);
				if (g_activeSpectateGame)
				{
					Online::Spectate::AddChunk(g_replay.uid, Gprb::Replay::CHUNK_FRMS, *chunk, raw);
					++g_replay.spectateChunks;
				}
			}
			g_replay.pendingFrames.clear();
		}
		SearchMode g_lastSearchMode = SearchMode::Unranked;

		// Pure SetFormat-backed stage striking & counterpicking state (independent of Dolphin Gprb::Session)
		struct PureStageSetup
		{
			bool active = false;
			int localPort = 0;
			u32 game = 1;
			bool anyonePicks = false;
			bool alternateStages = false;
			u16 forcedReplayStage = 0xFFFF;
			Online::GameSetup::Format format{};
			Online::GameSetup::SetState setState{};
			std::array<std::vector<u8>, 2> actions{};
			std::vector<StageSetupAction> actionHistory{};
			std::chrono::steady_clock::time_point stepStartedAt{};
			int lastStepIdx = -1;
		};
		PureStageSetup g_stageSetup;

		uint64_t NowSteadyMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		MatchHandover ConvertMatch(const Online::Match& m)
		{
			MatchHandover out;
			out.matchId = m.match_id;
			out.mode = (m.mode >= 0 && m.mode <= 5) ? static_cast<SearchMode>(m.mode) : SearchMode::Direct;
			out.isHost = m.is_host;
			out.localSlot = m.local_player_index;
			out.localPort = m.local_port;
			out.localIp6 = m.local_ip6;
			out.connectMs = m.connect_ms;
			out.starters = m.starters;
			out.stages = m.stages;

			size_t remoteIdx = 0;
			for (const auto& p : m.players)
			{
				MatchedPlayer mp;
				mp.slot = (p.port > 0) ? (p.port - 1) : 0;
				mp.isLocal = p.is_local;
				mp.isBot = p.is_bot;
				mp.uid = p.uid;
				mp.displayName = p.display_name;
				mp.connectCode = p.connect_code;
				if (!p.is_local)
				{
					if (remoteIdx < m.connected.size() && !m.connected[remoteIdx].ip.empty())
					{
						if (m.connected[remoteIdx].IsIpv6())
						{
							mp.endpointIp6 = m.connected[remoteIdx].ip;
							mp.endpointPort6 = m.connected[remoteIdx].port;
							if (remoteIdx < m.remotes.size() && !m.remotes[remoteIdx].IsIpv6())
							{
								mp.endpointIp = m.remotes[remoteIdx].ip;
								mp.endpointPort = m.remotes[remoteIdx].port;
							}
							else
							{
								mp.endpointIp = m.connected[remoteIdx].ip;
								mp.endpointPort = m.connected[remoteIdx].port;
							}
						}
						else
						{
							mp.endpointIp = m.connected[remoteIdx].ip;
							mp.endpointPort = m.connected[remoteIdx].port;
						}
					}
					else if (remoteIdx < m.remotes.size())
					{
						mp.endpointIp = m.remotes[remoteIdx].ip;
						mp.endpointPort = m.remotes[remoteIdx].port;
					}
					if (mp.endpointIp6.empty() && remoteIdx < m.remotes6.size() && !m.remotes6[remoteIdx].ip.empty())
					{
						mp.endpointIp6 = m.remotes6[remoteIdx].ip;
						mp.endpointPort6 = m.remotes6[remoteIdx].port;
					}
					++remoteIdx;
				}
				out.players.push_back(std::move(mp));
			}
			return out;
		}

		// Unified SessionBackend registered with Online::Session ("gameplay") so BOTH 1v1
		// matchmaking (Online::Client::FindMatch) AND 2-4P Rooms (Online::Rooms::StartGame)
		// hand off their punched P2PLink directly to Cemu-Poyo's RollbackNet + LaunchMelee!
		class CemuSessionBackend final : public Online::SessionBackend
		{
		public:
			const char* Name() const override { return "gameplay"; }

			std::optional<std::string> Start(const Online::Match& match, Online::P2PLink link,
			                                 const picojson::object&) override
			{
				MatchHandover h = ConvertMatch(match);
				HostCallbacks cb;
				{
					std::lock_guard lk(g_mtx);
					g_pendingLink = std::move(link);
					g_pendingHandover = h;
					g_sessionPhase = "running";
					cb = g_callbacks;
				}
				if (cb.onMatchConnected)
					cb.onMatchConnected(h);
				return std::nullopt;
			}

			void Stop() override
			{
				Online::P2PLink linkToRelease;
				{
					std::lock_guard lk(g_mtx);
					linkToRelease = std::move(g_pendingLink);
					g_pendingHandover.reset();
					g_sessionPhase = "ended";
				}
				linkToRelease.Release();
			}

			Online::SessionStatus Status() const override
			{
				Online::SessionStatus st;
				st.backend = "gameplay";
				std::lock_guard lk(g_mtx);
				st.phase = g_sessionPhase;
				return st;
			}
		};
#endif
	} // namespace

	bool IsAvailable() noexcept
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		return true;
#else
		return false;
#endif
	}

	void Init(const std::string& onlineDir, const std::string& mmHost, uint16_t mmPort,
	          const std::string& accountsUrl, HostCallbacks callbacks)
	{
		std::lock_guard lk(g_mtx);
		g_callbacks = std::move(callbacks);
		if (g_initialized)
			return;
		g_initialized = true;

#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		class MemoryConfigLayerLoader final : public Config::ConfigLayerLoader
		{
		public:
			explicit MemoryConfigLayerLoader(Config::LayerType layer) : ConfigLayerLoader(layer) {}
			void Load(Config::Layer*) override {}
			void Save(Config::Layer*) override {}
		};

		Common::Log::LogManager::Init();
		Config::Init();
		if (!Config::GetLayer(Config::LayerType::Base))
			Config::AddLayer(std::make_unique<MemoryConfigLayerLoader>(Config::LayerType::Base));
		::BrawlOnline::SetHost(&g_host);
		::BrawlOnline::SetEngine(&g_engine);

		if (!mmHost.empty())
		{
			Config::SetCurrent(Config::ONLINE_MM_HOST, mmHost);
			if (mmHost == "127.0.0.1" || mmHost == "localhost")
			{
				Config::SetCurrent(Config::ONLINE_UPNP, false);
				Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string("::1"));
			}
		}
		if (const char* envMm6 = std::getenv("CEMU_BRAWL_ONLINE_MM_HOST6"); envMm6 && envMm6[0])
			Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string(envMm6));
		if (mmPort != 0)
			Config::SetCurrent(Config::ONLINE_MM_PORT, static_cast<int>(mmPort));
		if (!accountsUrl.empty())
			Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL, accountsUrl);
		Online::Ipv6::StartDiscovery();

		std::string userJsonPath = onlineDir;
		if (!userJsonPath.empty() && userJsonPath.back() != '/' && userJsonPath.back() != '\\')
			userJsonPath.push_back('/');
		g_onlineDir = userJsonPath;
		File::CreateFullPath(g_onlineDir);
		File::SetUserPath(D_ONLINE_IDX, g_onlineDir);

		// Register Cemu-Poyo's SessionBackend and start the unified Online::Client + Online::Rooms stack.
		Online::Session::RegisterFactory("gameplay", []() { return std::make_unique<CemuSessionBackend>(); });
		(void)Online::Session::Select("gameplay");
		auto& user = Online::Client::GetUser();
		if (!user.AttemptLogin())
			user.ListenForLogIn();
		Online::Rooms::OnBoot();
		Online::Rooms::Start();
		Online::QuickChat::PollFile(g_onlineDir);
#else
		(void)onlineDir;
		(void)mmHost;
		(void)mmPort;
		(void)accountsUrl;
#endif
	}

	void Shutdown()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::P2PLink linkToRelease;
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
			g_initialized = false;
			linkToRelease = std::move(g_pendingLink);
			g_pendingHandover.reset();
			g_sessionPhase = "idle";
			g_callbacks = {};
		}
		linkToRelease.Release();
		Online::GameSetup::End();
		Online::Ranked::Shutdown();
		Online::RoomWatch::Abort();
		Online::Rooms::Shutdown();
		Online::Client::Shutdown();
		Online::Session::SetBackend(nullptr);
		::BrawlOnline::NotifyStopping();
		::BrawlOnline::SetEngine(nullptr);
		::BrawlOnline::SetHost(nullptr);
		Common::Log::LogManager::Shutdown();
		Config::Shutdown();
#else
		std::lock_guard lk(g_mtx);
		g_initialized = false;
		g_callbacks = {};
#endif
	}

	AccountInfo GetAccountInfo()
	{
		AccountInfo out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return out;
		}
		auto& user = Online::Client::GetUser();
		const auto info = user.GetUserInfo();
		const auto appState = user.GetAppState();
		out.loggedIn = user.IsLoggedIn();
		out.updateRequired = (appState == Online::AppState::UpdateRequired);
		out.uid = info.uid;
		out.displayName = info.display_name;
		out.connectCode = info.connect_code;
		out.latestVersion = info.latest_version;
		out.rankedRating = info.ranked_rating;
		out.rankedUpdateCount = info.ranked_update_count;
		out.showRank = Config::Get(Config::ONLINE_SHOW_RANK);
		if (const char* envShow = std::getenv("CEMU_BRAWL_ONLINE_SHOW_RANK"))
		{
			if (std::strcmp(envShow, "0") == 0)
				out.showRank = false;
			else if (std::strcmp(envShow, "1") == 0)
				out.showRank = true;
		}
#endif
		return out;
	}

	bool StartSearch(SearchMode mode, const std::string& connectCode)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::P2PLink oldLink;
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
			oldLink = std::move(g_pendingLink);
			g_pendingHandover.reset();
			g_lastSearchMode = mode;
			g_sessionPhase = "idle";
		}
		oldLink.Release();
		Online::Client::Cleanup();

		Online::Client::SearchOptions opts;
		opts.settings.mode = static_cast<Online::Matchmaking::Mode>(static_cast<uint8_t>(mode));
		opts.settings.connect_code = connectCode;
		opts.hand_off = true;
		opts.cancel_on_stop = true;
		auto err = Online::Client::FindMatch(opts);
		return !err.has_value();
#else
		(void)mode;
		(void)connectCode;
		return false;
#endif
	}

	void CancelSearch()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::P2PLink oldLink;
		{
			std::lock_guard lk(g_mtx);
			oldLink = std::move(g_pendingLink);
			g_pendingHandover.reset();
			g_sessionPhase = "idle";
		}
		oldLink.Release();
		Online::Client::Cleanup();
#endif
	}

	SearchStatus GetSearchStatus()
	{
		SearchStatus out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return out;
			out.mode = g_lastSearchMode;
			if (g_pendingHandover.has_value())
				out.match = *g_pendingHandover;
		}
		const auto ms = Online::Client::GetMatchState();
		out.state = static_cast<SearchState>(static_cast<uint8_t>(ms.state));
		if (auto sm = Online::Client::SearchMode(); sm.has_value())
			out.mode = static_cast<SearchMode>(static_cast<uint8_t>(*sm));
		out.errorMessage = ms.error;
		const auto mmStatus = Online::Client::MatchmakingStatus();
		if (auto it = mmStatus.find("localPort"); it != mmStatus.end() && it->second.is<double>())
			out.localPort = static_cast<uint16_t>(it->second.get<double>());
		if (auto it = mmStatus.find("ticketCount"); it != mmStatus.end() && it->second.is<double>())
			out.ticketCount = static_cast<int>(it->second.get<double>());
		if (auto it = mmStatus.find("connectAttempts"); it != mmStatus.end() && it->second.is<double>())
			out.connectAttempts = static_cast<int>(it->second.get<double>());
		if (!out.match.has_value() && ms.match.has_value())
			out.match = ConvertMatch(*ms.match);
#endif
		return out;
	}

	bool TakeCompletedMatch(MatchHandover& out)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::P2PLink linkToRelease;
		{
			std::lock_guard lk(g_mtx);
			if (!g_pendingHandover.has_value())
				return false;
			out = std::move(*g_pendingHandover);
			g_pendingHandover.reset();
			linkToRelease = std::move(g_pendingLink);
		}
		// Politely close ENet and release the hole-punched UDP port so GekkoNet can bind it directly.
		linkToRelease.Release();
		return true;
#else
		(void)out;
		return false;
#endif
	}

	// ---- Milestone 3: 2-4P Rooms (Online::Rooms — matches docs/design/rooms.md) ----
	std::optional<std::string> NormalizeRoomCode(const std::string& raw)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		return Online::Rooms::NormalizeRoomCode(raw);
#else
		(void)raw;
		return std::nullopt;
#endif
	}

	std::optional<std::string> NormalizeConnectCode(const std::string& raw)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		return Online::Rooms::NormalizeConnectCode(raw);
#else
		(void)raw;
		return std::nullopt;
#endif
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Create;
		req.flag = isPublic;
		req.remembered = true;
		Online::Rooms::Submit(req);
		if (teams)
		{
			Online::Rooms::Request t{};
			t.op = Online::Rooms::Op::Teams;
			t.flag = true;
			t.colors = true;
			Online::Rooms::Submit(t);
		}
		return true;
#else
		(void)isPublic;
		(void)teams;
		return false;
#endif
	}

	bool RoomJoin(const std::string& roomCode, std::string* errorOut)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
			{
				if (errorOut) *errorOut = "BrawlOnline not initialized.";
				return false;
			}
		}
		auto norm = Online::Rooms::NormalizeRoomCode(roomCode);
		if (!norm.has_value())
		{
			if (errorOut) *errorOut = "Room not found.";
			return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Join;
		req.code = *norm;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)roomCode;
		if (errorOut) *errorOut = "BrawlOnline unavailable.";
		return false;
#endif
	}

	bool RoomLeave()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Leave;
		Online::Rooms::Submit(req);
		return true;
#else
		return false;
#endif
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (slot0to3 < 0 || slot0to3 >= 4)
			return false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Slot;
		req.slot = slot0to3 + 1; // 1-based on wire
		req.flag = open;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)slot0to3; (void)open;
		return false;
#endif
	}

	bool RoomSetTeamsMode(RoomTeamsMode mode)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Teams;
		switch (mode)
		{
		case RoomTeamsMode::Ffa:
			req.flag = false; req.colors = false; req.random = false; break;
		case RoomTeamsMode::Teams:
			req.flag = true; req.colors = true; req.random = false; break;
		case RoomTeamsMode::RainbowTeams:
			req.flag = true; req.colors = false; req.random = false; break;
		case RoomTeamsMode::RandomTeams:
			req.flag = true; req.colors = true; req.random = true; break;
		case RoomTeamsMode::RainbowRandom:
			req.flag = true; req.colors = false; req.random = true; break;
		}
		Online::Rooms::Submit(req);
		return true;
#else
		(void)mode;
		return false;
#endif
	}

	bool RoomSetTeams(bool teams)
	{
		return RoomSetTeamsMode(teams ? RoomTeamsMode::Teams : RoomTeamsMode::Ffa);
	}

	bool RoomSetVisibility(RoomVisibility vis)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Public;
		req.flag = (vis == RoomVisibility::Public);
		req.friends = (vis == RoomVisibility::Friends);
		req.invite = (vis == RoomVisibility::Invite);
		Online::Rooms::Submit(req);
		return true;
#else
		(void)vis;
		return false;
#endif
	}

	bool RoomSetPublic(bool isPublic)
	{
		return RoomSetVisibility(isPublic ? RoomVisibility::Public : RoomVisibility::Private);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (team0to2 >= 3)
			return false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Team;
		req.team = team0to2;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)team0to2;
		return false;
#endif
	}

	bool RoomSetSitOut(int slot0to3, bool sitOut)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (slot0to3 < 0 || slot0to3 >= 4)
			return false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::SitOut;
		req.slot = slot0to3 + 1; // 1-based on wire
		req.flag = sitOut;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)slot0to3; (void)sitOut;
		return false;
#endif
	}

	void RoomSetLocalLock(bool ready, uint32_t game, uint8_t fighterId, uint8_t costumeId, uint8_t stocks)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Rooms::SetLocalLock(ready, game, fighterId, costumeId, stocks, 0);
#else
		(void)ready; (void)game; (void)fighterId; (void)costumeId; (void)stocks;
#endif
	}

	void RoomSetScreen(uint8_t screen)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Rooms::SetScreen(screen);
#else
		(void)screen;
#endif
	}

	void RoomSetScene(const std::string& scene)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Rooms::SetScene(scene);
#else
		(void)scene;
#endif
	}

	bool RoomSetRules(const RoomRulesSnapshot& rules)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Rules;
		Online::MatchRules mr{};
		mr.style = std::min<u8>(rules.style, Online::MatchRules::STYLE_COIN);
		mr.stocks = static_cast<u8>(std::clamp<int>(rules.stocks, 1, 99));
		mr.time_minutes = static_cast<u8>(std::clamp<int>(rules.timeMinutes, (mr.style == Online::MatchRules::STYLE_STOCK) ? 0 : 1, 99));
		mr.damage_ratio = static_cast<u8>(std::clamp<int>(rules.damageRatio, 5, 20));
		mr.team_attack = rules.teamAttack;
		mr.pause_normal = rules.pauseNormal;
		mr.item_frequency = std::min<u8>(rules.itemFrequency, Online::MAX_ITEM_FREQUENCY);
		mr.hazards = rules.hazards;
		mr.score_display = rules.scoreDisplay;
		mr.damage_gauge = rules.damageGauge;
		mr.stock_control = rules.stockControl;
		req.rules = mr;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)rules;
		return false;
#endif
	}

	bool RoomSetBestOf(uint8_t bestOf)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::BestOf;
		req.best_of = (bestOf == 3 || bestOf == 5 || bestOf == 7) ? bestOf : 0;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)bestOf;
		return false;
#endif
	}

	bool RoomSetFormat(const std::string& stageChoice, const std::vector<uint8_t>& strikes,
	                   uint8_t bans, bool dsr, bool alternateStages)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Format;
		req.stage_choice = stageChoice;
		req.strikes = strikes;
		req.bans = bans;
		req.dsr = dsr;
		req.alternate_stages = alternateStages;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)stageChoice; (void)strikes; (void)bans; (void)dsr; (void)alternateStages;
		return false;
#endif
	}

	bool RoomSetStages(const std::vector<uint16_t>& starters, const std::vector<uint16_t>& counterpicks,
	                   const std::string& stageChoice)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Stages;
		req.starters = starters;
		req.counterpicks = counterpicks;
		req.stage_choice = stageChoice;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)starters; (void)counterpicks; (void)stageChoice;
		return false;
#endif
	}

	bool RoomSetRuleset(const std::string& code)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Ruleset;
		req.ruleset = code;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)code;
		return false;
#endif
	}

	bool RoomSetAction(bool resume)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::SetAction;
		req.flag = resume;
		Online::Rooms::Submit(req);
		return true;
#else
		(void)resume;
		return false;
#endif
	}

	void RoomRequestRulesetList()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::RulesetList;
		Online::Rooms::Submit(req);
#endif
	}

	std::vector<RoomRulesetEntry> RoomGetRulesetList()
	{
		std::vector<RoomRulesetEntry> out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return out;
		}
		const auto snap = Online::Rooms::RulesetList();
		out.reserve(snap.rulesets.size());
		for (const auto& e : snap.rulesets)
		{
			RoomRulesetEntry re{};
			re.code = e.code;
			re.name = e.name;
			re.version = e.version;
			re.by = e.by;
			re.bestOf = e.best_of;
			out.push_back(std::move(re));
		}
#endif
		return out;
	}

	void RoomReportSetGame(uint32_t setGame, uint8_t winnerSide, uint16_t stageId)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Rooms::ReportSetGame(setGame, winnerSide, stageId);
#else
		(void)setGame; (void)winnerSide; (void)stageId;
#endif
	}

	void GameAliveBeat()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::GameAlive::Beat();
#endif
	}

	void NotifyMatchSessionEnded()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			g_sessionPhase = "ended";
		}
		Online::Client::Cleanup();
#endif
	}

	RoomSnapshot GetRoomSnapshot()
	{
		RoomSnapshot out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return out;
		}
		const auto snap = Online::Rooms::GetSnapshot();
		out.joining = (snap.phase == Online::Rooms::Phase::Joining);
		out.inRoom = (snap.phase == Online::Rooms::Phase::In && snap.view.has_value());
		out.gameNumber = snap.game;
		out.stagePickersMask = snap.pickers;
		out.statusText = snap.text;
		out.error = snap.error;
		out.gameActive = snap.game_active;
		out.launcherJoinSeq = snap.join_seq;
		out.launcherCreateSeq = snap.create_seq;
		out.launcherDirectSeq = snap.direct_seq;
		out.launcherDirectQueue = snap.direct_queue;
		out.launcherDirectCode = snap.direct_code;
		if (snap.view.has_value())
		{
			const auto& v = *snap.view;
			out.code = v.code;
			out.isPublic = v.is_public;
			out.friendsOnly = v.friends;
			out.inviteOnly = v.invite;
			if (v.is_public)
				out.visibility = RoomVisibility::Public;
			else if (v.friends)
				out.visibility = RoomVisibility::Friends;
			else if (v.invite)
				out.visibility = RoomVisibility::Invite;
			else
				out.visibility = RoomVisibility::Private;

			out.teams = v.teams;
			out.teamColors = v.team_colors;
			out.randomTeams = v.random_teams;
			if (!v.teams)
				out.teamsMode = RoomTeamsMode::Ffa;
			else if (v.random_teams)
				out.teamsMode = v.team_colors ? RoomTeamsMode::RandomTeams : RoomTeamsMode::RainbowRandom;
			else
				out.teamsMode = v.team_colors ? RoomTeamsMode::Teams : RoomTeamsMode::RainbowTeams;

			out.roomStatus = static_cast<uint8_t>(v.status);
			out.localSlot = (v.you > 0) ? (v.you - 1) : -1;
			out.hostSlot = (v.host > 0) ? (v.host - 1) : -1;
			out.isHost = (v.you > 0 && v.you == v.host);
			out.isTwosParty = v.twos;
			if (out.statusText.empty())
				out.statusText = v.status_text;
			out.rulesError = v.rules_error;
			if (v.rules.has_value())
			{
				const auto& r = *v.rules;
				out.rules.valid = true;
				out.rules.style = r.style;
				out.rules.stocks = r.stocks;
				out.rules.timeMinutes = r.time_minutes;
				out.rules.damageRatio = r.damage_ratio;
				out.rules.teamAttack = r.team_attack;
				out.rules.pauseNormal = r.pause_normal;
				out.rules.itemFrequency = r.item_frequency;
				out.rules.hazards = r.hazards;
				out.rules.scoreDisplay = r.score_display;
				out.rules.damageGauge = r.damage_gauge;
				out.rules.stockControl = r.stock_control;
			}
			out.ruleset.code = v.ruleset.code;
			out.ruleset.name = v.ruleset.name;
			out.ruleset.version = v.ruleset.version;
			out.ruleset.basedOn = v.ruleset.based_on;
			out.ruleset.bestOf = v.ruleset.best_of;
			out.ruleset.stageChoice = v.ruleset.stage_choice;
			out.ruleset.starters = v.ruleset.starters;
			out.ruleset.counterpicks = v.ruleset.counterpicks;
			out.ruleset.strikes = v.ruleset.strikes;
			out.ruleset.bans = v.ruleset.bans;
			out.ruleset.dsr = v.ruleset.dsr;
			out.ruleset.alternateStages = v.ruleset.alternate_stages;
			if (v.set.has_value())
			{
				const auto& st = *v.set;
				out.set.active = true;
				out.set.bestOf = st.best_of;
				out.set.game = st.game;
				out.set.score[0] = st.score[0];
				out.set.score[1] = st.score[1];
				out.set.sides[0] = st.sides[0];
				out.set.sides[1] = st.sides[1];
				out.set.sideSlots[0] = st.side_slots[0];
				out.set.sideSlots[1] = st.side_slots[1];
				out.set.paused = st.paused;
				out.set.canResume = st.can_resume;
				out.set.finished = st.finished;
				out.set.winner = st.winner;
				out.set.waitingFor = st.waiting_for;
			}
			out.slots.reserve(v.slots.size());
			for (const auto& s : v.slots)
			{
				RoomSlotInfo info;
				info.open = s.open;
				info.host = s.host;
				if (s.player.has_value())
				{
					info.occupied = true;
					info.name = s.player->name;
					info.code = s.player->code;
					info.ready = s.player->ready;
					info.sittingOut = s.player->sitting_out;
					info.watching = s.player->watching;
					info.inGame = s.player->in_game;
					info.team = s.player->team;
					info.fighterId = s.player->character.value_or(0xFF);
					info.costumeId = s.player->costume.value_or(0);
					info.wins = s.player->wins;
				}
				out.slots.push_back(std::move(info));
			}
		}
#endif
		return out;
	}

	// ---- Milestone 3: Stage Striking & Counterpicking (Online::GameSetup::EvaluateSteps) ----
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		// Verified USA v304 Smash 4 competitive legal 5 starters:
		// Battlefield=1, Final Destination=2, Lylat Cruise=20, Town & City=29, Smashville=30
		// and counterpicks (+ Duck Hunt=39, Dream Land 64=48).
		std::vector<u16> sList = starters.empty()
			? std::vector<u16>{ 1u, 2u, 20u, 29u, 30u }
			: starters;
		std::vector<u16> cpList = counterpicks.empty()
			? std::vector<u16>{ 1u, 2u, 20u, 29u, 30u, 39u, 48u }
			: counterpicks;
		std::lock_guard lk(g_mtx);
		g_stageSetup = PureStageSetup{};
		g_stageSetup.active = true;
		g_stageSetup.localPort = (localPort == 1) ? 1 : 0;
		g_stageSetup.game = 1;
		g_stageSetup.format = Online::GameSetup::RankedFormat(std::move(sList), std::move(cpList));
		g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
		g_stageSetup.lastStepIdx = 0;
#else
		(void)localPort; (void)starters; (void)counterpicks;
#endif
	}

	void StageSetupEnd()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		g_stageSetup = PureStageSetup{};
#endif
	}

	bool StageSetupIsActive()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		return g_stageSetup.active;
#else
		return false;
#endif
	}

	bool StageSetupSetDone()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		return !g_stageSetup.active || Online::GameSetup::SetOver(g_stageSetup.format, g_stageSetup.setState);
#else
		return true;
#endif
	}

	bool StageSetupAct(uint8_t stageId)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active)
			return false;
		const std::array<const std::vector<u8>*, 2> ptrs{ &g_stageSetup.actions[0], &g_stageSetup.actions[1] };
		const auto steps = Online::GameSetup::EvaluateSteps(g_stageSetup.format, g_stageSetup.setState, g_stageSetup.game, ptrs);
		if (steps.step_idx < 0 || steps.step_idx >= static_cast<int>(steps.steps.size()))
			return false;
		const auto& cur = steps.steps[steps.step_idx];
		if (std::find(steps.remaining.begin(), steps.remaining.end(), stageId) == steps.remaining.end())
			return false;
		// Record the action for the active player (supports both local turn and peer/harness progression).
		const int actor = (cur.player == 1) ? 1 : 0;
		g_stageSetup.actions[actor].push_back(stageId);
		g_stageSetup.actionHistory.push_back({ static_cast<uint8_t>(actor), stageId });
		const auto nextSteps = Online::GameSetup::EvaluateSteps(g_stageSetup.format, g_stageSetup.setState, g_stageSetup.game, ptrs);
		if (nextSteps.step_idx != g_stageSetup.lastStepIdx)
		{
			g_stageSetup.lastStepIdx = nextSteps.step_idx;
			g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
		}
		return true;
#else
		(void)stageId;
		return false;
#endif
	}

	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active || (actorSlot != 0 && actorSlot != 1))
			return false;
		const std::array<const std::vector<u8>*, 2> ptrs{ &g_stageSetup.actions[0], &g_stageSetup.actions[1] };
		const auto steps = Online::GameSetup::EvaluateSteps(g_stageSetup.format, g_stageSetup.setState, g_stageSetup.game, ptrs);
		if (steps.step_idx < 0 || steps.step_idx >= static_cast<int>(steps.steps.size()))
			return false;
		const auto& cur = steps.steps[steps.step_idx];
		if (cur.player != actorSlot)
			return false;
		if (std::find(steps.remaining.begin(), steps.remaining.end(), stageId) == steps.remaining.end())
			return false;
		g_stageSetup.actions[actorSlot].push_back(stageId);
		g_stageSetup.actionHistory.push_back({ static_cast<uint8_t>(actorSlot), stageId });
		const auto nextSteps = Online::GameSetup::EvaluateSteps(g_stageSetup.format, g_stageSetup.setState, g_stageSetup.game, ptrs);
		if (nextSteps.step_idx != g_stageSetup.lastStepIdx)
		{
			g_stageSetup.lastStepIdx = nextSteps.step_idx;
			g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
		}
		return true;
#else
		(void)actorSlot; (void)stageId;
		return false;
#endif
	}

	std::vector<uint8_t> StageSetupGetStruckStages()
	{
		std::vector<uint8_t> out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		out.reserve(g_stageSetup.actionHistory.size());
		for (const auto& a : g_stageSetup.actionHistory)
			out.push_back(a.stageId);
#endif
		return out;
	}

	std::vector<StageSetupAction> StageSetupGetActions()
	{
		std::vector<StageSetupAction> out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		out = g_stageSetup.actionHistory;
#endif
		return out;
	}

	bool RoomCreateTwosParty()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return false;
		}
		Online::Rooms::Request req{};
		req.op = Online::Rooms::Op::Create;
		req.twos = true;
		Online::Rooms::Submit(req);
		return true;
#else
		return false;
#endif
	}

	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::vector<u16> sList = starters.empty()
			? std::vector<u16>{ 1u, 2u, 20u, 29u, 30u }
			: starters;
		std::vector<u16> cpList = counterpicks.empty()
			? std::vector<u16>{ 1u, 2u, 20u, 29u, 30u, 39u, 48u }
			: counterpicks;
		std::lock_guard lk(g_mtx);
		g_stageSetup = PureStageSetup{};
		g_stageSetup.active = true;
		g_stageSetup.localPort = std::clamp(localPort, 0, 3);
		g_stageSetup.game = 1;
		g_stageSetup.anyonePicks = anyonePicks;
		g_stageSetup.alternateStages = alternateStages;
		g_stageSetup.format = Online::GameSetup::RankedFormat(std::move(sList), std::move(cpList));
		g_stageSetup.format.best_of = bestOf;
		if (!strikes.empty())
			g_stageSetup.format.strikes = strikes;
		g_stageSetup.format.bans = bans;
		g_stageSetup.format.dsr = dsr;
		g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
		g_stageSetup.lastStepIdx = 0;
#else
		(void)localPort; (void)bestOf; (void)starters; (void)counterpicks;
		(void)strikes; (void)bans; (void)dsr; (void)anyonePicks; (void)alternateStages;
#endif
	}

	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active)
			return;
		if (winnerPort < 2)
		{
			g_stageSetup.setState.wins[winnerPort]++;
			g_stageSetup.setState.last_winner = winnerPort;
			g_stageSetup.setState.last_win_stage[winnerPort] = stageId;
		}
		else
		{
			g_stageSetup.setState.last_winner = 0xFE;
		}
		g_stageSetup.game++;
		g_stageSetup.forcedReplayStage = 0xFFFF;
		g_stageSetup.actions[0].clear();
		g_stageSetup.actions[1].clear();
		g_stageSetup.actionHistory.clear();
		g_stageSetup.lastStepIdx = 0;
		g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
		if (Online::GameSetup::SetOver(g_stageSetup.format, g_stageSetup.setState))
			g_stageSetup.active = false;
#else
		(void)winnerPort; (void)stageId;
#endif
	}

	void StageSetupOnGameNotCounted()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active)
			return;
		g_stageSetup.forcedReplayStage = 0xFFFF;
		g_stageSetup.actions[0].clear();
		g_stageSetup.actions[1].clear();
		g_stageSetup.actionHistory.clear();
		g_stageSetup.lastStepIdx = 0;
		g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
#endif
	}

	void StageSetupOnGameDesyncRestart(uint16_t stageId)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active)
			return;
		g_stageSetup.forcedReplayStage = stageId;
		g_stageSetup.actions[0].clear();
		g_stageSetup.actions[1].clear();
		g_stageSetup.actionHistory.clear();
		g_stageSetup.lastStepIdx = -1;
		g_stageSetup.stepStartedAt = std::chrono::steady_clock::now();
#else
		(void)stageId;
#endif
	}

	StageSetupView StageSetupCurrent()
	{
		StageSetupView out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_stageSetup.active)
			return out;
		out.anyonePicks = g_stageSetup.anyonePicks;
		out.alternateStages = g_stageSetup.alternateStages;
		for (u16 s : g_stageSetup.format.counterpicks)
			out.page.push_back(static_cast<uint8_t>(s));
		if (g_stageSetup.forcedReplayStage != 0xFFFF)
		{
			out.active = true;
			out.game = g_stageSetup.game;
			out.decidedStage = g_stageSetup.forcedReplayStage;
			out.selectable.push_back(static_cast<uint8_t>(g_stageSetup.forcedReplayStage));
			out.type = StageStepType::Resume;
			out.text = "Replaying desynced game";
			return out;
		}
		const std::array<const std::vector<u8>*, 2> ptrs{ &g_stageSetup.actions[0], &g_stageSetup.actions[1] };
		const auto steps = Online::GameSetup::EvaluateSteps(g_stageSetup.format, g_stageSetup.setState, g_stageSetup.game, ptrs);
		out.active = true;
		out.game = g_stageSetup.game;
		out.selectable = steps.remaining;
		out.decidedStage = steps.stage;
		out.isStriking = steps.striking;
		for (const auto& a : g_stageSetup.actionHistory)
			out.struck.push_back(a.stageId);
		if (steps.step_idx >= 0 && steps.step_idx < static_cast<int>(steps.steps.size()))
		{
			const auto& cur = steps.steps[steps.step_idx];
			out.actorSlot = cur.player;
			out.myTurn = g_stageSetup.anyonePicks || (cur.player == g_stageSetup.localPort);
			out.count = static_cast<uint8_t>(steps.left);
			out.toStageSelect = true;
			if (g_stageSetup.format.dsr && !steps.striking && cur.player >= 0 && cur.player < 2)
			{
				const u16 locked = g_stageSetup.setState.last_win_stage[cur.player];
				if (locked != 0 && locked != 0xFFFF)
					out.dsrLocked.push_back(static_cast<uint8_t>(locked));
			}
			if (cur.type == Online::GameSetup::StepType::Pick)
				out.type = StageStepType::Pick;
			else if (!steps.striking)
				out.type = StageStepType::Ban;
			else
				out.type = StageStepType::Strike;
			const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
				std::chrono::steady_clock::now() - g_stageSetup.stepStartedAt).count();
			const int rem = std::max(0, cur.seconds - static_cast<int>(elapsed));
			out.seconds = static_cast<uint8_t>(std::min(255, rem));
			if (out.type == StageStepType::Strike || out.type == StageStepType::Ban)
			{
				const char* verb = (out.type == StageStepType::Strike) ? "Strike" : "Ban";
				out.text = (out.myTurn ? std::string("Your turn: ") : std::string("Opponent: ")) +
				           verb + " " + std::to_string(steps.left);
			}
			else
			{
				out.text = out.myTurn ? "Your turn: Pick stage" : "Opponent picking stage";
			}
		}
		else
		{
			out.type = StageStepType::None;
			out.text = "Stage selected";
		}
#endif
		return out;
	}

	// ---- Wave 2: Ranked Reporting & Elo (Online::Ranked) ----
	void RankedOnSessionStart(const MatchHandover& handover)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		Online::Match m{};
		m.match_id = handover.matchId;
		m.mode = static_cast<int>(handover.mode);
		m.is_host = handover.isHost;
		m.local_player_index = handover.localSlot;
		m.local_port = handover.localPort;
		m.starters = handover.starters;
		m.stages = handover.stages;
		for (const auto& p : handover.players)
		{
			Online::PlayerInfo pi{};
			pi.uid = p.uid;
			pi.display_name = p.displayName;
			pi.connect_code = p.connectCode;
			pi.port = p.slot + 1;
			pi.is_local = p.isLocal;
			pi.is_bot = p.isBot;
			m.players.push_back(std::move(pi));
		}
		Online::Ranked::OnSessionStart(m);
#else
		(void)handover;
#endif
	}

	void RankedOnStageSelect()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Ranked::OnStageSelect();
#endif
	}

	void RankedOnGameResult(const ReportedGameResult& res)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Gprb::Session::GameResult r{};
		switch (res.end)
		{
		case 1:  r.end = Gprb::Session::GameEnd::Quit; break;
		case 2:  r.end = Gprb::Session::GameEnd::Runback; break;
		case 3:  r.end = Gprb::Session::GameEnd::Desync; break;
		default: r.end = Gprb::Session::GameEnd::GameSet; break;
		}
		r.quitter = res.quitter;
		r.game = res.game;
		r.winner = res.winner;
		r.pickers = res.pickers;
		r.num_players = std::clamp(res.numPlayers, 0, 4);
		for (int i = 0; i < 4; ++i)
		{
			r.present[i] = (res.presentMask & (1u << i)) != 0u;
			r.stocks[i] = res.stocks[i];
			r.damage[i] = res.damage[i];
			r.char_kind[i] = res.fighterId[i];
			r.team[i] = res.team[i];
			r.place[i] = res.place[i];
		}
		r.left_with_stocks = res.leftWithStocks;
		r.stage = res.stageId;
		r.frames = res.frames;
		r.cancelled = res.cancelled;
		Online::Ranked::OnGameResult(r);
#else
		(void)res;
#endif
	}

	void RankedOnPeerGone(bool early)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Ranked::OnPeerGone(early);
#else
		(void)early;
#endif
	}

	void RankedOnPingDeclined()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Ranked::OnPingDeclined();
#endif
	}

	void RankedOnSearch()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Ranked::OnSearch();
#endif
	}

	void RankedOnCleanup()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Ranked::OnCleanup(nullptr);
#endif
	}

	bool RankedIsSetOver()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		return Online::Ranked::IsSetOver();
#else
		return true;
#endif
	}

	std::string RankedTakeEndNotice()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (const char* s = Online::Ranked::TakeEndNotice(); s && s[0])
			return s;
#endif
		return {};
	}

	RankedRankInfo GetRankedRankInfo()
	{
		RankedRankInfo out{};
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		const auto ri = Online::Ranked::GetRankInfo();
		out.state = static_cast<uint8_t>(ri.state);
		out.rating = ri.rating;
		out.setsPlayed = ri.sets_played;
		if (ri.change.has_value())
		{
			out.hasChange = true;
			out.change = *ri.change;
		}
#endif
		return out;
	}

	// ---- Wave 2: Chat & QuickChat Wire Transport (Online::Chat) ----
	bool ChatSend(const std::string& text)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (text.empty())
			return false;
		return Online::Chat::Send(text) == Online::Chat::SendResult::Sent;
#else
		(void)text;
		return false;
#endif
	}

	ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut)
	{
		ChatViewSnapshot out{};
		changedOut = false;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		const auto v = Online::Chat::GetView(knownSerial);
		if (!v.has_value())
			return out;
		changedOut = true;
		out.active = v->active;
		out.isRoom = v->room;
		out.serial = v->serial;
		out.title = v->title;
		const size_t start = (v->lines.size() > 8) ? (v->lines.size() - 8) : 0;
		for (size_t i = start; i < v->lines.size(); ++i)
		{
			const auto& ln = v->lines[i];
			ChatMessageView mv{};
			mv.id = ln.id;
			mv.kind = static_cast<uint8_t>(ln.kind);
			mv.sender = ln.name;
			mv.text = ln.text;
			mv.color = ln.color;
			out.recentLines.push_back(std::move(mv));
		}
#else
		(void)knownSerial;
#endif
		return out;
	}

	void ChatAddNotice(const std::string& text)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Chat::AddNotice(text);
#else
		(void)text;
#endif
	}

	void ChatLeaveMatchGroup()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::Chat::LeaveMatchGroup();
#endif
	}

	// ---- Milestone 3: QuickChat (Online::QuickChat) ----
	void QuickChatSetOnCss(bool onCss)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (onCss)
			QuickChatSetDefaultPhrasesIfEmpty();
		Online::QuickChat::SetOnCss(onCss);
		Online::QuickChat::SetChatShown(onCss, NowSteadyMs());
#else
		(void)onCss;
#endif
	}

	void QuickChatSetDefaultPhrasesIfEmpty()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		auto msgs = Online::QuickChat::GetMessages();
		bool any = false;
		for (const auto& m : msgs)
		{
			if (!m.empty())
			{
				any = true;
				break;
			}
		}
		if (!any)
		{
			msgs = {
				// Group 0 (Up): Greetings
				"GGs!", "Good luck!", "Well played!", "Let's go!",
				// Group 1 (Right): Rematch / Set
				"One more!", "Last one!", "Switching character", "Run it back!",
				// Group 2 (Down): Reactions
				"Whoa!", "Nice combo!", "Close one!", "My bad!",
				// Group 3 (Left): Connection / Utility
				"Hold on 1 min", "Check lag?", "Thanks for playing!", "See ya!"
			};
			Online::QuickChat::SetMessages(msgs);
		}
#endif
	}

	void QuickChatFilterPad(int chan, uint16_t* gcButtons)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (gcButtons)
			Online::QuickChat::FilterPad(chan, gcButtons, NowSteadyMs());
#else
		(void)chan; (void)gcButtons;
#endif
	}

	QuickChatView QuickChatTick(std::string& sentTextOut)
	{
		QuickChatView out;
		sentTextOut.clear();
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		const uint64_t nowMs = NowSteadyMs();
		Online::QuickChat::Result res = Online::QuickChat::Result::None;
		const auto prev = Online::QuickChat::GetMessages();
		const auto v = Online::QuickChat::Tick(nowMs, &res);
		out.open = (v.state == Online::QuickChat::View::State::Open);
		out.group = v.group;
		out.sinceMs = v.since_ms;
		out.lastPressMs = v.last_press_ms;
		out.nowMs = nowMs;
		out.openMs = Online::QuickChat::OPEN_MS;
		out.messages.assign(v.messages.begin(), v.messages.end());
		switch (res)
		{
		case Online::QuickChat::Result::TooFast:
			out.errorNotice = "Slow down";
			break;
		case Online::QuickChat::Result::NoReaders:
			out.errorNotice = "No one to chat with";
			break;
		case Online::QuickChat::Result::NoGroup:
			out.errorNotice = "No active chat group";
			break;
		default:
			break;
		}
		if (res == Online::QuickChat::Result::Sent && v.group >= 0 && v.group < 4)
		{
			sentTextOut = prev[static_cast<size_t>(v.group) * 4];
		}
#endif
		return out;
	}

	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		sentTextOut.clear();
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		if (group >= 4 || dir >= 4)
			return false;
		QuickChatSetDefaultPhrasesIfEmpty();
		const auto msgs = Online::QuickChat::GetMessages();
		const std::string& phrase = msgs[static_cast<size_t>(group) * 4 + dir];
		if (phrase.empty())
			return false;
		Online::QuickChat::PressForTesting(group);
		Online::QuickChat::PressForTesting(dir);
		Online::QuickChat::Result res = Online::QuickChat::Result::None;
		(void)Online::QuickChat::Tick(NowSteadyMs(), &res);
		sentTextOut = phrase;
		if (res == Online::QuickChat::Result::None)
			(void)ChatSend(sentTextOut);
		return true;
#else
		(void)group; (void)dir;
		return false;
#endif
	}

	// ---- Persistent Recent Connect Codes (Online::RecentCodes) ----
	void RecentCodesAdd(const std::string& uid, const std::string& code)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return;
		}
		const std::string effUid = uid.empty() ? "local" : uid;
		Online::RecentCodes::Add(Online::RecentCodes::Kind::Direct, effUid, code);
#else
		(void)uid; (void)code;
#endif
	}

	std::vector<std::string> RecentCodesList(const std::string& uid)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return {};
		}
		const std::string effUid = uid.empty() ? "local" : uid;
		return Online::RecentCodes::List(Online::RecentCodes::Kind::Direct, effUid);
#else
		(void)uid;
		return {};
#endif
	}

	RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                        uint32_t index, uint8_t scroll)
	{
		RecentCodeSuggestion out{};
		out.index = index;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		{
			std::lock_guard lk(g_mtx);
			if (!g_initialized)
				return out;
		}
		Online::RecentCodes::Scroll sc = Online::RecentCodes::Scroll::None;
		switch (scroll)
		{
		case 1:  sc = Online::RecentCodes::Scroll::Older; break;
		case 2:  sc = Online::RecentCodes::Scroll::Newer; break;
		case 3:  sc = Online::RecentCodes::Scroll::Reset; break;
		default: sc = Online::RecentCodes::Scroll::None; break;
		}
		const std::string effUid = uid.empty() ? "local" : uid;
		const auto s = Online::RecentCodes::Suggest(Online::RecentCodes::Kind::Direct, effUid, prefix, index, sc);
		out.found = s.found;
		out.index = s.index;
		out.code = s.code;
#else
		(void)uid; (void)prefix; (void)scroll;
#endif
		return out;
	}

	// ---- Milestone 3: Live Spectate & RoomWatch (Online::Spectate / Online::RoomWatch) ----
	void SpectateBeginGame(const std::string& matchId, uint32_t game, bool listed)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return;
		Online::Spectate::GameInfo info{};
		info.match_id = matchId;
		info.game = game;
		info.listed = listed;
		// Derive deterministic 16-byte game UID from matchId + game number.
		uint64_t h1 = 14695981039346656037ULL;
		uint64_t h2 = 0x9E3779B97F4A7C15ULL ^ game;
		for (unsigned char c : matchId)
		{
			h1 = (h1 ^ c) * 1099511628211ULL;
			h2 = (h2 ^ (c + 31u)) * 1099511628211ULL;
		}
		for (int i = 0; i < 8; ++i)
		{
			info.uid[i] = static_cast<u8>((h1 >> (i * 8)) & 0xFFu);
			info.uid[8 + i] = static_cast<u8>((h2 >> (i * 8)) & 0xFFu);
		}
		g_activeSpectateUid = info.uid;
		g_activeSpectateGame = true;
		Online::Spectate::BeginGame(info);
#else
		(void)matchId; (void)game; (void)listed;
#endif
	}

	void SpectateEndGame()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::array<u8, 16> uid{};
		{
			std::lock_guard lk(g_mtx);
			if (!g_activeSpectateGame)
				return;
			uid = g_activeSpectateUid;
			g_activeSpectateGame = false;
		}
		Online::Spectate::EndGame(uid);
#endif
	}

	void SpectateAbortWatch()
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Online::RoomWatch::Abort();
#endif
	}

	SpectateStatus GetSpectateStatus()
	{
		SpectateStatus out;
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		out.watching = Online::RoomWatch::Watching();
		{
			std::lock_guard lk(g_mtx);
			out.uploading = g_activeSpectateGame;
		}
		if (out.watching)
			out.summary = "Watching live match (B to leave)";
		else if (out.uploading)
			out.summary = "Live spectate stream active";
#endif
		return out;
	}

	bool ReplayBeginGame(const ReplaySessionMeta& meta)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return false;
		if (g_replay.active)
		{
			FlushPendingReplayFramesLocked();
			const std::string aborted = "{\"method\":\"aborted\"}";
			g_replay.writer.Finish(std::span<const u8>(reinterpret_cast<const u8*>(aborted.data()), aborted.size()), g_replay.framesRecorded);
			g_replay.active = false;
		}

		const auto nowSys = std::chrono::system_clock::now();
		const std::time_t tt = std::chrono::system_clock::to_time_t(nowSys);
		std::tm tmBuf{};
#if defined(_WIN32)
		localtime_s(&tmBuf, &tt);
#else
		localtime_r(&tt, &tmBuf);
#endif
		char monthDir[16]{};
		std::snprintf(monthDir, sizeof(monthDir), "%04d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1);
		const std::string dir = g_onlineDir + "Replays/" + monthDir + "/";
		File::CreateFullPath(dir);
		std::string safeMatch = Gprb::Replay::FileNamePart(meta.matchId.empty() ? "smash4" : meta.matchId, 32);
		if (safeMatch.empty()) safeMatch = "smash4";
		static std::atomic<uint32_t> s_replayFileSeq{ 0 };
		const uint32_t seq = ++s_replayFileSeq;
#if defined(_WIN32)
		const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
		const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
		const std::string path = dir + safeMatch + "_g" + std::to_string(meta.gameNumber) + "_" +
			std::to_string(static_cast<long long>(tt)) + "_p" + std::to_string(pid) + "_" +
			std::to_string(seq) + Gprb::Replay::EXTENSION;

		std::array<u8, 16> uid{};
		uint64_t h1 = 14695981039346656037ULL ^ static_cast<uint64_t>(tt);
		uint64_t h2 = 0x9E3779B97F4A7C15ULL ^ meta.gameNumber;
		for (unsigned char c : meta.matchId)
		{
			h1 = (h1 ^ c) * 1099511628211ULL;
			h2 = (h2 ^ (c + 31u)) * 1099511628211ULL;
		}
		for (int i = 0; i < 8; ++i)
		{
			uid[i] = static_cast<u8>((h1 >> (i * 8)) & 0xFFu);
			uid[8 + i] = static_cast<u8>((h2 >> (i * 8)) & 0xFFu);
		}

		std::string err;
		if (!g_replay.writer.Open(path, uid, &err))
			return false;
		g_replay.active = true;
		g_replay.path = path;
		g_replay.lastPath = path;
		g_replay.uid = uid;
		g_replay.pendingFrames.clear();
		g_replay.framesRecorded = 0;
		g_replay.spectateChunks = 0;

		Online::Spectate::GameInfo sinfo{};
		sinfo.match_id = meta.matchId;
		sinfo.uid = uid;
		sinfo.game = meta.gameNumber;
		sinfo.listed = meta.listed;
		g_activeSpectateUid = uid;
		g_activeSpectateGame = true;
		Online::Spectate::BeginGame(sinfo);

		auto infoSpan = std::span<const u8>(reinterpret_cast<const u8*>(meta.infoJson.data()), meta.infoJson.size());
		if (auto chunk = Gprb::Replay::EncodeChunk(Gprb::Replay::CHUNK_INFO, Gprb::Replay::FLAG_DEFLATE, infoSpan))
		{
			g_replay.writer.AppendChunk(*chunk);
			Online::Spectate::AddChunk(uid, Gprb::Replay::CHUNK_INFO, *chunk, infoSpan);
			++g_replay.spectateChunks;
		}
		auto setpSpan = std::span<const u8>(reinterpret_cast<const u8*>(meta.setupJson.data()), meta.setupJson.size());
		if (auto chunk = Gprb::Replay::EncodeChunk(Gprb::Replay::CHUNK_SETP, Gprb::Replay::FLAG_DEFLATE, setpSpan))
		{
			g_replay.writer.AppendChunk(*chunk);
			Online::Spectate::AddChunk(uid, Gprb::Replay::CHUNK_SETP, *chunk, setpSpan);
			++g_replay.spectateChunks;
		}
		return true;
#else
		(void)meta;
		return false;
#endif
	}

	void ReplayRecordFrame(const ReplayFrameRecord& rec)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		if (!g_replay.active)
			return;
		g_replay.pendingFrames.push_back(rec);
		++g_replay.framesRecorded;
		if (g_replay.pendingFrames.size() >= Gprb::Replay::FRAMES_PER_CHUNK)
			FlushPendingReplayFramesLocked();
#else
		(void)rec;
#endif
	}

	void ReplayEndGame(const std::string& endgJson, uint32_t lastFrame)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::array<u8, 16> uid{};
		bool endSpectate = false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_replay.active)
				return;
			FlushPendingReplayFramesLocked();
			auto endSpan = std::span<const u8>(reinterpret_cast<const u8*>(endgJson.data()), endgJson.size());
			if (auto chunk = Gprb::Replay::EncodeChunk(Gprb::Replay::CHUNK_ENDG, Gprb::Replay::FLAG_DEFLATE, endSpan))
			{
				if (g_activeSpectateGame)
				{
					Online::Spectate::AddChunk(g_replay.uid, Gprb::Replay::CHUNK_ENDG, *chunk, endSpan);
					++g_replay.spectateChunks;
				}
			}
			g_replay.writer.Finish(endSpan, lastFrame);
			g_replay.active = false;
			if (g_activeSpectateGame)
			{
				uid = g_activeSpectateUid;
				g_activeSpectateGame = false;
				endSpectate = true;
			}
		}
		if (endSpectate)
			Online::Spectate::EndGame(uid);
#else
		(void)endgJson; (void)lastFrame;
#endif
	}

	bool ReplayLoadForPlayback(const std::string& path, LoadedReplay& out, std::string& errOut)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		Gprb::Replay::ReadOptions opts{};
		opts.frames = true;
		opts.fighters = false;
		auto parsed = Gprb::Replay::ReadFile(path, opts, &errOut);
		if (!parsed.has_value())
			return false;
		out = {};
		out.path = path;
		out.infoJson = parsed->info;
		out.setupJson = parsed->setup;
		out.portsMask = parsed->ports;
		out.frames.reserve(parsed->pads.size());
		for (size_t i = 0; i < parsed->pads.size(); ++i)
		{
			ReplayFrameRecord rec{};
			rec.frame = parsed->first_frame + static_cast<uint32_t>(i);
			rec.portsMask = parsed->ports;
			rec.checksum = (i < parsed->checksums.size()) ? parsed->checksums[i] : 0u;
			for (int s = 0; s < Gprb::Replay::PORTS; ++s)
				std::memcpy(rec.padSlots[s].data(), parsed->pads[i].data() + static_cast<size_t>(s) * Gprb::Replay::PAD_SIZE, Gprb::Replay::PAD_SIZE);
			out.frames.push_back(std::move(rec));
		}
		return true;
#else
		(void)path; (void)out;
		errOut = "brawl_online_core not linked";
		return false;
#endif
	}

	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks)
	{
#ifdef CEMU_HAS_BRAWL_ONLINE_CORE
		std::lock_guard lk(g_mtx);
		recording = g_replay.active;
		lastPath = g_replay.lastPath;
		framesRecorded = g_replay.framesRecorded;
		spectateChunks = g_replay.spectateChunks;
#else
		recording = false;
		lastPath.clear();
		framesRecorded = 0;
		spectateChunks = 0;
#endif
	}
} // namespace BrawlOnlineCore
