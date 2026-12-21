#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	struct alignas(4) StageStrikePacket
	{
		char magic[4];            // "S4SS"
		uint8_t version;          // 2
		uint8_t actorSlot;        // local actor slot (0..3)
		uint8_t actionCount;      // total actions recorded (0..16)
		uint8_t flags;            // reserved flags
		uint32_t matchIdHash;     // FNV-1a 32-bit of matchId
		uint32_t gameNum;         // 1-based game number
		uint8_t actionStages[16]; // ordered flat sequence of uiStageIds
		uint8_t actionActors[16]; // corresponding actorSlot for each action
		uint8_t hoverStageId;     // currently hovered uiStageId (0xFF=unknown)
		uint8_t isOmega;          // 1 if local cursor in Omega mode
		int16_t cursorX;          // optional normalized cursor X
		int16_t cursorY;          // optional normalized cursor Y
		uint8_t fighterIds[4];    // active fighter IDs for SSS pick cards
		uint8_t costumeIds[4];    // active costume IDs
		uint8_t dsrStageId;       // DSR locked stage (0xFF=none)
		uint8_t pad;
	};
	static_assert(sizeof(StageStrikePacket) == 64);

	struct alignas(4) PreMatchPacket
	{
		char magic[4];           // "S4MS"
		uint8_t version;         // 1
		uint8_t slot;            // 0..7
		uint8_t fighterId;
		uint8_t costumeId;
		uint8_t hasKeyConfig;
		uint8_t stageVote;
		uint8_t reserved[2];     // reserved[0]: controllerType (0=VPAD/Pro, 1=GC); reserved[1]: bit0=charPickLocked, bit1=isCharPickSync
		uint8_t keyConfig[60];
		char nametag[16];
	};
	static_assert(sizeof(PreMatchPacket) == 88);

	struct alignas(4) PingProbePacket
	{
		char magic[4];          // "S4PG"
		uint8_t version;        // 1
		uint8_t kind;           // 0=ping, 1=pong, 2=summary/answer
		uint8_t slot;           // 0..3
		uint8_t answer;         // 0=none, 1=play, 2=cancel
		uint32_t matchIdHash;
		uint32_t seq;
		uint32_t reportedRttMs;
	};
	static_assert(sizeof(PingProbePacket) == 20);


	void AppendPlayerEndpoints(const BrawlOnlineCore::MatchedPlayer& p, bool sockIsV6,
	                           std::vector<Online::UdpEndpoint>& out) noexcept
	{
		Online::PeerUdpSocket::AppendEndpoints(p.endpointIp, p.endpointPort, p.endpointIp6, p.endpointPort6, sockIsV6, out);
	}

	std::mutex g_s4pgMtx;
	Online::PeerUdpSocket g_s4pgSock;
	std::vector<Online::UdpEndpoint> g_s4pgRemotes;
	uint32_t g_s4pgMatchHash = 0;
	int g_s4pgLocalSlot = 0;

	std::mutex g_s4cpMtx;
	Online::PeerUdpSocket g_s4cpSock;
	std::vector<std::pair<int, Online::UdpEndpoint>> g_s4cpRemotes;
	std::chrono::steady_clock::time_point g_s4cpNextSend{};

	void CloseS4pgSocket() noexcept
	{
		std::lock_guard lk(g_s4pgMtx);
		g_s4pgSock.Close();
		g_s4pgRemotes.clear();
		g_s4pgMatchHash = 0;
	}

	void CloseS4cpSocket() noexcept
	{
		std::lock_guard lk(g_s4cpMtx);
		g_s4cpSock.Close();
		g_s4cpRemotes.clear();
	}

	void SendS4pgAnswer(uint8_t answer, uint32_t rttMs) noexcept
	{
		std::lock_guard lk(g_s4pgMtx);
		if (!g_s4pgSock.IsOpen() || g_s4pgRemotes.empty())
			return;
		PingProbePacket pkt{};
		std::memcpy(pkt.magic, "S4PG", 4);
		pkt.version = 1;
		pkt.kind = 2;
		pkt.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
		pkt.answer = answer;
		pkt.matchIdHash = g_s4pgMatchHash;
		pkt.reportedRttMs = rttMs;
		g_s4pgSock.Broadcast(&pkt, sizeof(pkt), g_s4pgRemotes);
	}

	std::mutex g_s4ssMtx;
	Online::PeerUdpSocket g_s4ssSock;
	std::vector<Online::UdpEndpoint> g_s4ssRemotes;
	uint32_t g_s4ssMatchHash = 0;
	int g_s4ssLocalSlot = 0;
	std::chrono::steady_clock::time_point g_s4ssNextSend{};

	void CloseS4ssSocket() noexcept
	{
		{
			std::lock_guard lk(g_s4ssMtx);
			g_s4ssSock.Close();
			g_s4ssRemotes.clear();
			g_s4ssMatchHash = 0;
		}
		std::lock_guard lk(g_mtx);
		g_s4ssRemoteHover = {};
	}

	void StartS4ssSocket(uint16_t localPort, int localSlot, const std::vector<BrawlOnlineCore::MatchedPlayer>& players,
	                     uint32_t matchHash) noexcept
	{
		CloseS4ssSocket();
		if (localPort == 0)
			return;

		Online::PeerUdpSocket sock;
		if (!sock.OpenDualStack(localPort))
		{
			cemuLog_log(LogType::Force, "[Smash4S4SS] Failed to bind UDP port {} for Stage Striking sync", localPort);
			return;
		}
		std::vector<Online::UdpEndpoint> remotes;
		for (const auto& p : players)
		{
			if (p.isLocal || p.isBot)
				continue;
			AppendPlayerEndpoints(p, sock.IsV6(), remotes);
		}
		if (remotes.empty())
			return;
		std::lock_guard lk(g_s4ssMtx);
		g_s4ssSock = std::move(sock);
		g_s4ssRemotes = std::move(remotes);
		g_s4ssMatchHash = matchHash;
		g_s4ssLocalSlot = std::clamp(localSlot, 0, 3);
		g_s4ssNextSend = std::chrono::steady_clock::now();
		cemuLog_log(LogType::Force, "[Smash4S4SS] Opened non-blocking UDP socket on port {} (slot={}, remotes={})",
			localPort, g_s4ssLocalSlot, g_s4ssRemotes.size());
	}

	void SendS4ssPacket() noexcept
	{
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return;
		const auto actions = BrawlOnlineCore::StageSetupGetActions();
		StageStrikePacket pkt{};
		std::memcpy(pkt.magic, "S4SS", 4);
		pkt.version = 2;
		pkt.gameNum = ss.game;
		pkt.actionCount = static_cast<uint8_t>(std::min<size_t>(actions.size(), 16));
		for (uint8_t i = 0; i < pkt.actionCount; ++i)
		{
			pkt.actionActors[i] = actions[i].actorSlot;
			pkt.actionStages[i] = actions[i].stageId;
		}
		pkt.hoverStageId = g_s4ssLocalHoverStage.load(std::memory_order_relaxed);
		pkt.isOmega = g_s4ssLocalIsOmega.load(std::memory_order_relaxed);
		pkt.dsrStageId = !ss.dsrLocked.empty() ? ss.dsrLocked[0] : 0xFFu;
		{
			std::lock_guard lk(g_mtx);
			for (int s = 0; s < 4; ++s)
			{
				pkt.fighterIds[s] = g_activeSetup.players[s].active ? g_activeSetup.players[s].fighterId : 0xFFu;
				pkt.costumeIds[s] = g_activeSetup.players[s].costumeId;
			}
		}

		std::lock_guard lk(g_s4ssMtx);
		if (!g_s4ssSock.IsOpen() || g_s4ssRemotes.empty())
			return;
		pkt.actorSlot = static_cast<uint8_t>(g_s4ssLocalSlot);
		pkt.matchIdHash = g_s4ssMatchHash;
		g_s4ssSock.Broadcast(&pkt, sizeof(pkt), g_s4ssRemotes);
		g_s4ssNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
	}

	bool PumpS4ssSocket() noexcept
	{
		bool anyApplied = false;
		bool shouldSend = false;
		bool isOpen = false;
		uint32_t matchHash = 0;
		{
			std::lock_guard lk(g_s4ssMtx);
			isOpen = g_s4ssSock.IsOpen();
			matchHash = g_s4ssMatchHash;
			if (isOpen && std::chrono::steady_clock::now() >= g_s4ssNextSend)
				shouldSend = true;
		}
		if (!isOpen)
			return false;
		if (shouldSend)
			SendS4ssPacket();

		const auto cur = BrawlOnlineCore::StageSetupCurrent();
		if (!cur.active)
			return false;

		for (int iter = 0; iter < 16; ++iter)
		{
			StageStrikePacket rx{};
			int n = -1;
			{
				std::lock_guard lk(g_s4ssMtx);
				n = g_s4ssSock.RecvFrom(&rx, sizeof(rx));
			}
			if (n != static_cast<int>(sizeof(rx)))
				break;
			if (std::memcmp(rx.magic, "S4SS", 4) != 0 || rx.version != 2 ||
			    rx.matchIdHash != matchHash || rx.gameNum != cur.game || rx.actionCount > 16)
				continue;

			if (rx.actorSlot < 4)
			{
				std::lock_guard lk(g_mtx);
				g_s4ssRemoteHover[rx.actorSlot] = {
					rx.hoverStageId != 0xFFu,
					rx.hoverStageId,
					rx.isOmega,
					rx.cursorX,
					rx.cursorY
				};
			}

			const auto localActions = BrawlOnlineCore::StageSetupGetActions();
			if (rx.actionCount <= localActions.size())
				continue;
			for (uint8_t i = static_cast<uint8_t>(localActions.size()); i < rx.actionCount; ++i)
			{
				if (BrawlOnlineCore::StageSetupSyncRemoteAction(rx.actionActors[i], rx.actionStages[i]))
				{
					anyApplied = true;
					cemuLog_log(LogType::Force, "[Smash4S4SS] Applied remote action idx={} actor=P{} stage={}",
						i, static_cast<int>(rx.actionActors[i]) + 1, static_cast<int>(rx.actionStages[i]));
				}
				else
				{
					break;
				}
			}
		}
		return anyApplied;
	}



	void SendS4cpPacket() noexcept
	{
		PreMatchPacket pkt{};
		std::memcpy(pkt.magic, "S4MS", 4);
		pkt.version = 1;
		{
			std::lock_guard lk(g_mtx);
			if (!g_charPickActive)
				return;
			const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			pkt.slot = static_cast<uint8_t>(mySlot);
			const auto& ps = g_activeSetup.players[mySlot];
			pkt.fighterId = g_charPickMyLocked ? ps.fighterId : g_rememberedFighterId;
			pkt.costumeId = g_charPickMyLocked ? ps.costumeId : g_rememberedCostumeId;
			pkt.hasKeyConfig = ps.hasKeyConfig ? 1u : 0u;
			pkt.reserved[0] = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube) ? 1u : 0u;
			pkt.reserved[1] = static_cast<uint8_t>((g_charPickMyLocked ? 1u : 0u) | 2u);
			if (pkt.hasKeyConfig)
				std::memcpy(pkt.keyConfig, ps.keyConfig.data(), 60);
			std::strncpy(pkt.nametag, ps.nametag.c_str(), sizeof(pkt.nametag) - 1);
		}
		std::lock_guard slk(g_s4cpMtx);
		if (!g_s4cpSock.IsOpen() || g_s4cpRemotes.empty())
			return;
		for (const auto& [rslot, ua] : g_s4cpRemotes)
			g_s4cpSock.SendTo(&pkt, sizeof(pkt), ua);
		g_s4cpNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
	}

	void StartRankedCharPick(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                         int winnerSlot, bool skipStageStrike) noexcept
	{
		CloseS4cpSocket();
		Online::PeerUdpSocket sock;
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
		if (ho.localPort != 0 && sock.OpenDualStack(ho.localPort))
		{
			for (const auto& p : ho.players)
			{
				if (p.isLocal || p.isBot)
					continue;
				std::vector<Online::UdpEndpoint> eps;
				AppendPlayerEndpoints(p, sock.IsV6(), eps);
				for (auto& ep : eps)
					remotes.emplace_back(p.slot, ep);
			}
			if (remotes.empty())
				sock.Close();
		}
		std::string peerName = "Opponent";
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.displayName.empty())
			{
				peerName = p.displayName;
				break;
			}
		}
		{
			std::lock_guard slk(g_s4cpMtx);
			g_s4cpSock = std::move(sock);
			g_s4cpRemotes = std::move(remotes);
			g_s4cpNextSend = std::chrono::steady_clock::now();
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = setup;
			g_charPickActive = true;
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickWinnerSlot = winnerSlot;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerName = peerName;
			g_rankedOpponentName = peerName;
			g_charPickDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
			g_charPickHandover = ho;
			g_charPickSkipStageStrike = skipStageStrike;
			g_onlineCssLock = false;
			g_onlineCssTransientError.clear();
			g_cssMsbtRefreshPending = true;
		}
		g_state.store(State::RankedCharPick, std::memory_order_release);
		SendS4cpPacket();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4S4CP] Entered State::RankedCharPick (localSlot={}, localPort={}, winnerSlot={}, peer='{}')",
			ho.localSlot, ho.localPort, winnerSlot, peerName);
	}

	void StartAfterPreMatch(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                        bool enableCharPick, bool skipStageStrike) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssTransientError.clear();
		}
		if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
		{
			std::lock_guard lk(g_mtx);
			g_directPeerConnected = true;
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.displayName.empty())
				{
					g_directOpponentName = p.displayName;
					break;
				}
			}
		}
		else if (ho.mode == BrawlOnlineCore::SearchMode::Ranked)
		{
			std::lock_guard lk(g_mtx);
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.displayName.empty())
				{
					g_rankedOpponentName = p.displayName;
					break;
				}
			}
		}

		if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && enableCharPick)
		{
			StartRankedCharPick(ho, setup, -1, skipStageStrike);
			return;
		}

		bool inRoomNow = false;
		uint8_t roomStageChoice = 0u;
		{
			std::lock_guard lk(g_mtx);
			inRoomNow = g_inRoomSessionMode;
			roomStageChoice = g_roomRules.stageChoice;
		}
		const bool useStageStrike = !skipStageStrike &&
		                            ((ho.mode == BrawlOnlineCore::SearchMode::Ranked) ||
		                             (inRoomNow && roomStageChoice == 1u));
		if (useStageStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
		{
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = true;
				g_pendingNetHandover = ho;
			}
			const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
			StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
			cemuLog_log(LogType::Force, "[Smash4Online] Match handover ready (matchId={}, localSlot={}, localPort={}) — entering native StageSelectScene for striking",
				ho.matchId, ho.localSlot, ho.localPort);
			EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true);
		}
		else
		{
			std::vector<Rollback::GameplayNetPeer> peers;
			peers.reserve(ho.players.size());
			for (const auto& p : ho.players)
			{
				Rollback::GameplayNetPeer gp{};
				gp.slot = p.slot;
				gp.isLocal = p.isLocal;
				gp.host = p.endpointIp;
				gp.port = p.endpointPort;
				gp.host6 = p.endpointIp6;
				gp.port6 = p.endpointPort6;
				gp.name = p.displayName;
				gp.code = p.connectCode;
				peers.push_back(std::move(gp));
			}
			const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
			if (auto err = Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Match handover netplay configure failed: {}", *err);
				BrawlOnlineCore::NotifyMatchSessionEnded();
				g_state.store(State::LocalCssIdle, std::memory_order_release);
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Matchmaking/Room handover ready (matchId={}, localSlot={}, localPort={}, players={}) — launching match",
					ho.matchId, ho.localSlot, ho.localPort, ho.players.size());
				RequestMatchLaunch(setup);
			}
		}
	}

	void PumpS4pgSocket() noexcept
	{
		bool active = false;
		uint8_t myAns = 0;
		uint8_t peerAns = 0;
		uint32_t measuredMs = 0;
		std::chrono::steady_clock::time_point openedAt{};
		{
			std::lock_guard lk(g_mtx);
			active = g_pingCheckActive;
			myAns = g_pingCheckMyAnswer;
			peerAns = g_pingCheckPeerAnswer;
			measuredMs = g_pingCheckMeasuredMs;
			openedAt = g_pingCheckOpenedAt;
		}
		if (!active)
			return;

		static std::chrono::steady_clock::time_point s_lastPgSend{};
		const auto now = std::chrono::steady_clock::now();
		if (myAns != 0 && now >= s_lastPgSend)
		{
			SendS4pgAnswer(myAns, measuredMs);
			s_lastPgSend = now + std::chrono::milliseconds(50);
		}

		{
			std::lock_guard slk(g_s4pgMtx);
			if (g_s4pgSock.IsOpen())
			{
				for (int iter = 0; iter < 16; ++iter)
				{
					PingProbePacket rx{};
					Online::UdpEndpoint from{};
					const int n = g_s4pgSock.RecvFrom(&rx, sizeof(rx), &from);
					if (n != static_cast<int>(sizeof(rx)))
						break;
					if (std::memcmp(rx.magic, "S4PG", 4) != 0 || rx.version != 1 || rx.matchIdHash != g_s4pgMatchHash)
						continue;
					if (rx.kind == 0)
					{
						PingProbePacket pong = rx;
						pong.kind = 1;
						pong.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
						g_s4pgSock.SendTo(&pong, sizeof(pong), from);
					}
					else if (rx.kind == 2 && rx.slot != static_cast<uint8_t>(g_s4pgLocalSlot) && (rx.answer == 1 || rx.answer == 2))
					{
						peerAns = rx.answer;
						std::lock_guard lk(g_mtx);
						g_pingCheckPeerAnswer = rx.answer;
					}
				}
			}
		}

		if (myAns == 0 && std::chrono::duration_cast<std::chrono::seconds>(now - openedAt).count() >= 15)
		{
			myAns = 2;
			std::lock_guard lk(g_mtx);
			g_pingCheckMyAnswer = 2;
		}

		if (myAns == 2 || peerAns == 2)
		{
			for (int k = 0; k < 3; ++k)
				SendS4pgAnswer(myAns ? myAns : 2u, measuredMs);
			CloseS4pgSocket();
			{
				std::lock_guard lk(g_mtx);
				g_pingCheckActive = false;
				g_pingCheckMyAnswer = 0;
				g_pingCheckPeerAnswer = 0;
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
					g_pendingNativePopup.valid = false;
				g_onlineCssLock = false;
				g_hasActiveHandover = false;
				g_activeHandover = {};
				SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
			}
			if (g_nativePopupOpen.load(std::memory_order_acquire))
				g_pendingCloseNativePopup.store(true, std::memory_order_release);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::RankedOnPingDeclined();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			const bool requeued = StartMatchmaking(BrawlOnlineCore::SearchMode::Ranked, {});
			{
				std::lock_guard lk(g_mtx);
				if (requeued)
				{
					SetTransientCssErrorLocked("Match cancelled (high ping) - searching again", 4);
				}
				else
				{
					g_onlineCssLock = false;
					SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
				}
			}
			if (!requeued)
				g_state.store(State::LocalCssIdle, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match cancelled (myAns={}, peerAns={}, rtt={}ms, requeued={})",
				myAns, peerAns, measuredMs, requeued ? 1 : 0);
			return;
		}

		if (myAns == 1 && peerAns == 1)
		{
			for (int k = 0; k < 3; ++k)
				SendS4pgAnswer(1u, measuredMs);
			CloseS4pgSocket();
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			bool enableCp = false;
			bool skipStrike = false;
			{
				std::lock_guard lk(g_mtx);
				g_pingCheckActive = false;
				g_pingCheckMyAnswer = 0;
				g_pingCheckPeerAnswer = 0;
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
					g_pendingNativePopup.valid = false;
				ho = g_pingCheckHandover;
				setup = g_pingCheckSetup;
				enableCp = g_pingCheckEnableCharPick;
				skipStrike = g_pingCheckSkipStageStrike;
			}
			if (g_nativePopupOpen.load(std::memory_order_acquire))
				g_pendingCloseNativePopup.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match accepted by both peers (rtt={}ms) — proceeding", measuredMs);
			StartAfterPreMatch(ho, setup, enableCp, skipStrike);
		}
	}

	void PumpS4cpSocket() noexcept
	{
		bool active = false;
		bool shouldSend = false;
		std::chrono::steady_clock::time_point deadline{};
		{
			std::lock_guard lk(g_mtx);
			active = g_charPickActive;
			deadline = g_charPickDeadline;
		}
		if (!active)
			return;

		const auto now = std::chrono::steady_clock::now();
		{
			std::lock_guard slk(g_s4cpMtx);
			if (now >= g_s4cpNextSend)
				shouldSend = true;
		}
		if (shouldSend)
			SendS4cpPacket();

		bool peerChanged = false;
		{
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen())
			{
				for (int iter = 0; iter < 16; ++iter)
				{
					PreMatchPacket rx{};
					const int n = g_s4cpSock.RecvFrom(&rx, sizeof(rx));
					if (n != static_cast<int>(sizeof(rx)))
						break;
					if (std::memcmp(rx.magic, "S4MS", 4) != 0 || rx.version != 1 || rx.slot >= 8 || (rx.reserved[1] & 2u) == 0u)
						continue;
					std::lock_guard lk(g_mtx);
					if (rx.slot == static_cast<uint8_t>(g_charPickHandover.localSlot))
						continue;
					const bool locked = (rx.reserved[1] & 1u) != 0u;
					if (locked && (!g_charPickPeerLocked || g_charPickPeerFighter != rx.fighterId || g_charPickPeerCostume != rx.costumeId))
					{
						g_charPickPeerLocked = true;
						g_charPickPeerFighter = rx.fighterId;
						g_charPickPeerCostume = rx.costumeId;
						rx.nametag[sizeof(rx.nametag) - 1] = '\0';
						if (rx.nametag[0] != '\0')
							g_charPickPeerName = rx.nametag;
						peerChanged = true;
						cemuLog_log(LogType::Force, "[Smash4S4CP] Peer slot={} LOCKED fighter={} costume={}", rx.slot, rx.fighterId, rx.costumeId);
					}
				}
			}
		}
		if (peerChanged)
		{
			std::lock_guard lk(g_mtx);
			g_cssMsbtRefreshPending = true;
		}

		bool autoLock = false;
		bool bothLocked = false;
		BrawlOnlineCore::MatchHandover ho{};
		MatchSetup setup{};
		bool skipStrike = false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_charPickMyLocked && now >= deadline)
			{
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				g_charPickMyLocked = true;
				g_onlineCssLock = true;
				g_activeSetup.players[mySlot].fighterId = (g_rememberedFighterId != 0xFFu) ? g_rememberedFighterId : 4u;
				g_activeSetup.players[mySlot].costumeId = g_rememberedCostumeId;
				autoLock = true;
			}
			if (g_charPickMyLocked && g_charPickPeerLocked)
			{
				bothLocked = true;
				ho = g_charPickHandover;
				const int mySlot = std::clamp(ho.localSlot, 0, 7);
				for (const auto& p : ho.players)
				{
					if (!p.isLocal && p.slot >= 0 && p.slot < 8 && g_charPickPeerFighter != 0xFFu)
					{
						g_activeSetup.players[p.slot].fighterId = g_charPickPeerFighter;
						g_activeSetup.players[p.slot].costumeId = g_charPickPeerCostume;
						break;
					}
				}
				(void)mySlot;
				ResolveRandomFighters(g_activeSetup, ho.matchId);
				ResolveColorClashes(g_activeSetup, false);
				setup = g_activeSetup;
				skipStrike = g_charPickSkipStageStrike;
				g_charPickActive = false;
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_onlineCssLock = false;
			}
		}
		if (autoLock)
			SendS4cpPacket();
		if (bothLocked)
		{
			for (int k = 0; k < 3; ++k)
				SendS4cpPacket();
			CloseS4cpSocket();
			cemuLog_log(LogType::Force, "[Smash4S4CP] Both players locked — advancing to Stage Select (skipStrike={})", skipStrike ? 1 : 0);
			if (!skipStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
			{
				{
					std::lock_guard lk(g_mtx);
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
				}
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
				EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true);
			}
			else
			{
				std::vector<Rollback::GameplayNetPeer> peers;
				peers.reserve(ho.players.size());
				for (const auto& p : ho.players)
				{
					Rollback::GameplayNetPeer gp{};
					gp.slot = p.slot;
					gp.isLocal = p.isLocal;
					gp.host = p.endpointIp;
					gp.port = p.endpointPort;
					gp.host6 = p.endpointIp6;
					gp.port6 = p.endpointPort6;
					gp.name = p.displayName;
					gp.code = p.connectCode;
					peers.push_back(std::move(gp));
				}
				const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
				if (auto err = Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask))
				{
					cemuLog_log(LogType::Force, "[Smash4S4CP] Post-char-pick netplay configure failed: {}", *err);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
				}
				else
				{
					RequestMatchLaunch(setup);
				}
			}
		}
	}

	// Fast pre-match UDP pick/KeyConfig/controller exchange + S4SK 16-byte setup-key barrier
	// + optional Ranked S4PG ping-check burst on the punched localPort before GekkoNet binds it.
	PreMatchOutcome ExchangePreMatchPicks(const BrawlOnlineCore::MatchHandover& ho, MatchSetup& setup, uint8_t& gcSlotMaskOut,
	                                      bool enforceTeamColors, bool enableCharPick, bool skipPingCheck, bool skipStageStrike) noexcept
	{
		gcSlotMaskOut = 0u;
		const bool localIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
		if (ho.localSlot >= 0 && ho.localSlot < 4 && localIsGc)
			gcSlotMaskOut |= static_cast<uint8_t>(1u << ho.localSlot);

		if (ho.localPort == 0 || ho.players.size() < 2)
		{
			ResolveRandomFighters(setup, ho.matchId);
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
			return PreMatchOutcome::Ok;
		}

		bool hasRemoteHuman = false;
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.isBot &&
			    ((!p.endpointIp.empty() && p.endpointPort != 0) ||
			     (!p.endpointIp6.empty() && p.endpointPort6 != 0)))
			{
				hasRemoteHuman = true;
				break;
			}
		}
		if (!hasRemoteHuman)
		{
			ResolveRandomFighters(setup, ho.matchId);
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
			return PreMatchOutcome::Ok;
		}

		PreMatchPacket localPkt{};
		std::memcpy(localPkt.magic, "S4MS", 4);
		localPkt.version = 1;
		localPkt.slot = static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7));
		localPkt.fighterId = setup.players[localPkt.slot].fighterId;
		localPkt.costumeId = setup.players[localPkt.slot].costumeId;
		localPkt.hasKeyConfig = setup.players[localPkt.slot].hasKeyConfig ? 1u : 0u;
		localPkt.stageVote = setup.stageId;
		localPkt.reserved[0] = localIsGc ? 1u : 0u;
		if (localPkt.hasKeyConfig)
			std::memcpy(localPkt.keyConfig, setup.players[localPkt.slot].keyConfig.data(), 60);
		std::strncpy(localPkt.nametag, setup.players[localPkt.slot].nametag.c_str(), sizeof(localPkt.nametag) - 1);

		Online::PeerUdpSocket sock;
		if (!sock.OpenDualStack(ho.localPort))
		{
			ResolveRandomFighters(setup, ho.matchId);
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
			return PreMatchOutcome::Ok;
		}
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
		for (const auto& p : ho.players)
		{
			if (p.isLocal || p.isBot)
				continue;
			std::vector<Online::UdpEndpoint> eps;
			AppendPlayerEndpoints(p, sock.IsV6(), eps);
			for (auto& ep : eps)
				remotes.emplace_back(p.slot, ep);
		}

		std::array<bool, 8> received{};
		received[localPkt.slot] = true;
		cemuLog_log(LogType::Force, "[Smash4S4MS] Starting pick exchange on UDP {} (localSlot={}, fighter={}, costume={}, kc={}, ctrl={}, name='{}', remotes={})",
			ho.localPort, localPkt.slot, localPkt.fighterId, localPkt.costumeId, localPkt.hasKeyConfig,
			localPkt.reserved[0], localPkt.nametag, remotes.size());
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
		auto nextSend = std::chrono::steady_clock::now();

		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto now = std::chrono::steady_clock::now();
			if (now >= nextSend)
			{
				for (const auto& [rslot, ra] : remotes)
					sock.SendTo(&localPkt, sizeof(localPkt), ra);
				nextSend = now + std::chrono::milliseconds(50);
			}

			bool allGot = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8 && !received[rslot])
				{
					allGot = false;
					break;
				}
			}
			if (allGot)
			{
				// Send 3 final courtesy packets so the peer never times out waiting on ours.
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&localPkt, sizeof(localPkt), ra);
				cemuLog_log(LogType::Force, "[Smash4S4MS] Pick exchange COMPLETE (P1 f={}/c={} kc={}, P2 f={}/c={} kc={}, gcMask=0x{:x})",
					setup.players[0].fighterId, setup.players[0].costumeId, setup.players[0].hasKeyConfig ? 1 : 0,
					setup.players[1].fighterId, setup.players[1].costumeId, setup.players[1].hasKeyConfig ? 1 : 0,
					gcSlotMaskOut);
				break;
			}

			PreMatchPacket rx{};
			const int n = sock.RecvFrom(&rx, sizeof(rx));
			if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4MS", 4) == 0 && rx.version == 1 && rx.slot < 8)
			{
				if (!received[rx.slot])
				{
					received[rx.slot] = true;
					auto& dst = setup.players[rx.slot];
					dst.active = true;
					if (rx.fighterId != 0xFF)
						dst.fighterId = rx.fighterId;
					dst.costumeId = rx.costumeId;
					if (rx.reserved[0] == 1u && rx.slot < 4)
						gcSlotMaskOut |= static_cast<uint8_t>(1u << rx.slot);
					if (rx.hasKeyConfig)
					{
						dst.hasKeyConfig = true;
						std::memcpy(dst.keyConfig.data(), rx.keyConfig, 60);
					}
					rx.nametag[sizeof(rx.nametag) - 1] = '\0';
					if (rx.nametag[0] != '\0')
						dst.nametag = rx.nametag;
					cemuLog_log(LogType::Force, "[Smash4S4MS] Received peer slot={} fighter={} costume={} kc={} ctrl={} name='{}'",
						rx.slot, dst.fighterId, dst.costumeId, rx.hasKeyConfig, rx.reserved[0], dst.nametag);
				}
			}
			else
			{
				sock.WaitReadable(20);
			}
		}

		// Canonicalize Random picks, padSlots (GC -> 9+s, VPAD -> 0, KPAD -> s+1), and color clashes before computing S4SK!
		ResolveRandomFighters(setup, ho.matchId);
		for (int s = 0; s < 4; ++s)
		{
			auto& p = setup.players[s];
			if (!p.active || p.isCpu)
				continue;
			if ((gcSlotMaskOut & (1u << s)) != 0u)
				p.padSlot = static_cast<int8_t>(9 + s);
			else
				p.padSlot = (s == 0) ? 0 : static_cast<int8_t>(s + 1);
		}
		ResolveColorClashes(setup, enforceTeamColors);
		g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);

		// S4SK 16-byte setup-key pre-Frame-0 confirmation barrier (closes the socket BEFORE GekkoNet binds localPort).
		struct alignas(8) SetupKeyPacket
		{
			char magic[4];    // "S4SK"
			uint8_t version;  // 1
			uint8_t slot;     // 0..7
			uint8_t reserved[2];
			uint64_t setupKey;
		};
		static_assert(sizeof(SetupKeyPacket) == 16);

		const uint64_t localKey = ComputeMatchSetupKey(setup, gcSlotMaskOut);
		SetupKeyPacket localSk{};
		std::memcpy(localSk.magic, "S4SK", 4);
		localSk.version = 1;
		localSk.slot = localPkt.slot;
		localSk.setupKey = localKey;

		std::array<bool, 8> skGot{};
		skGot[localPkt.slot] = true;
		bool mismatch = false;
		const auto skDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
		auto nextSkSend = std::chrono::steady_clock::now();

		while (std::chrono::steady_clock::now() < skDeadline && !mismatch)
		{
			const auto now = std::chrono::steady_clock::now();
			if (now >= nextSkSend)
			{
				for (const auto& [rslot, ra] : remotes)
					sock.SendTo(&localSk, sizeof(localSk), ra);
				nextSkSend = now + std::chrono::milliseconds(50);
			}

			bool allSk = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8 && !skGot[rslot])
				{
					allSk = false;
					break;
				}
			}
			if (allSk)
			{
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&localSk, sizeof(localSk), ra);
				cemuLog_log(LogType::Force, "[Smash4S4SK] Setup key matched: 0x{:016x}", static_cast<unsigned long long>(localKey));
				break;
			}

			SetupKeyPacket rxSk{};
			const int n = sock.RecvFrom(&rxSk, sizeof(rxSk));
			if (n == static_cast<int>(sizeof(rxSk)) && std::memcmp(rxSk.magic, "S4SK", 4) == 0 && rxSk.version == 1 && rxSk.slot < 8)
			{
				if (rxSk.setupKey != localKey)
				{
					cemuLog_log(LogType::Force, "[Smash4S4SK] SETUP KEY MISMATCH! local=0x{:016x} peer[slot={}]=0x{:016x}",
						static_cast<unsigned long long>(localKey), rxSk.slot, static_cast<unsigned long long>(rxSk.setupKey));
					mismatch = true;
					break;
				}
				skGot[rxSk.slot] = true;
			}
			else
			{
				sock.WaitReadable(20);
			}
		}

		if (!mismatch && ho.mode == BrawlOnlineCore::SearchMode::Ranked && !skipPingCheck && !remotes.empty())
		{
			const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
			std::array<std::chrono::steady_clock::time_point, 8> sentAt{};
			std::array<bool, 8> gotPong{};
			std::vector<uint32_t> rtts;
			rtts.reserve(8);
			uint32_t nextSeq = 0;
			auto nextPing = std::chrono::steady_clock::now();
			const auto burstDeadline = nextPing + std::chrono::milliseconds(600);
			while (std::chrono::steady_clock::now() < burstDeadline)
			{
				const auto now = std::chrono::steady_clock::now();
				if (nextSeq < 8 && now >= nextPing)
				{
					PingProbePacket pg{};
					std::memcpy(pg.magic, "S4PG", 4);
					pg.version = 1;
					pg.kind = 0;
					pg.slot = localPkt.slot;
					pg.matchIdHash = matchHash;
					pg.seq = nextSeq;
					sentAt[nextSeq] = now;
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&pg, sizeof(pg), ra);
					++nextSeq;
					nextPing = now + std::chrono::milliseconds(35);
				}
				if (rtts.size() >= 8)
					break;
				PingProbePacket rx{};
				Online::UdpEndpoint from{};
				const int n = sock.RecvFrom(&rx, sizeof(rx), &from);
				if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4PG", 4) == 0 &&
				    rx.version == 1 && rx.matchIdHash == matchHash)
				{
					if (rx.kind == 0)
					{
						PingProbePacket pong = rx;
						pong.kind = 1;
						pong.slot = localPkt.slot;
						sock.SendTo(&pong, sizeof(pong), from);
					}
					else if (rx.kind == 1 && rx.seq < 8 && !gotPong[rx.seq])
					{
						gotPong[rx.seq] = true;
						const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
							std::chrono::steady_clock::now() - sentAt[rx.seq]).count();
						const uint32_t rttMs = std::max<uint32_t>(1u, static_cast<uint32_t>((us + 999) / 1000));
						rtts.push_back(rttMs);
					}
				}
				else
				{
					sock.WaitReadable(10);
				}
			}
			uint32_t myRtt = 0;
			if (!rtts.empty())
			{
				std::sort(rtts.begin(), rtts.end());
				myRtt = rtts[rtts.size() / 2];
			}
			uint32_t peerRtt = 0;
			bool gotPeerSummary = false;
			PingProbePacket sum{};
			std::memcpy(sum.magic, "S4PG", 4);
			sum.version = 1;
			sum.kind = 2;
			sum.slot = localPkt.slot;
			sum.answer = 0;
			sum.matchIdHash = matchHash;
			sum.reportedRttMs = myRtt;
			auto nextSum = std::chrono::steady_clock::now();
			const auto sumDeadline = nextSum + std::chrono::milliseconds(250);
			while (std::chrono::steady_clock::now() < sumDeadline)
			{
				const auto now = std::chrono::steady_clock::now();
				if (now >= nextSum)
				{
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&sum, sizeof(sum), ra);
					nextSum = now + std::chrono::milliseconds(40);
				}
				if (gotPeerSummary)
					break;
				PingProbePacket rx{};
				Online::UdpEndpoint from{};
				const int n = sock.RecvFrom(&rx, sizeof(rx), &from);
				if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4PG", 4) == 0 &&
				    rx.version == 1 && rx.matchIdHash == matchHash)
				{
					if (rx.kind == 0)
					{
						PingProbePacket pong = rx;
						pong.kind = 1;
						pong.slot = localPkt.slot;
						sock.SendTo(&pong, sizeof(pong), from);
					}
					else if (rx.kind == 2 && rx.slot != localPkt.slot)
					{
						peerRtt = rx.reportedRttMs;
						gotPeerSummary = true;
						for (int k = 0; k < 2; ++k)
							for (const auto& [rslot, ra] : remotes)
								sock.SendTo(&sum, sizeof(sum), ra);
					}
				}
				else
				{
					sock.WaitReadable(10);
				}
			}
			const uint32_t agreedRtt = std::max(myRtt, peerRtt);
			const uint32_t threshMs = g_pingCheckThresholdMs.load(std::memory_order_acquire);
			cemuLog_log(LogType::Force, "[Smash4S4PG] Ranked ping check: my={}ms peer={}ms agreed={}ms threshold={}ms (samples={})",
				myRtt, peerRtt, agreedRtt, threshMs, rtts.size());
			if (agreedRtt >= threshMs)
			{
				CloseS4pgSocket();
				{
					std::lock_guard slk(g_s4pgMtx);
					g_s4pgSock = std::move(sock);
					g_s4pgRemotes.clear();
					for (const auto& [rslot, ra] : remotes)
						g_s4pgRemotes.push_back(ra);
					g_s4pgMatchHash = matchHash;
					g_s4pgLocalSlot = localPkt.slot;
				}
				{
					std::lock_guard lk(g_mtx);
					g_pingCheckActive = true;
					g_pingCheckMeasuredMs = agreedRtt;
					g_pingCheckMyAnswer = 0;
					g_pingCheckPeerAnswer = 0;
					g_pingCheckOpenedAt = std::chrono::steady_clock::now();
					g_pingCheckHandover = ho;
					g_pingCheckSetup = setup;
					g_pingCheckEnableCharPick = enableCharPick;
					g_pingCheckSkipStageStrike = skipStageStrike;
				}
				if (g_hasNativePopup)
					QueueNativePopup(1u, "High Ping (" + std::to_string(agreedRtt) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
				else
					OpenCodePrompt(CodePromptKind::RankedPingPopup);
				return PreMatchOutcome::PendingPingCheck;
			}
		}

		sock.Close();
		return mismatch ? PreMatchOutcome::Mismatch : PreMatchOutcome::Ok;
	}

} // namespace Smash4Online::Detail
