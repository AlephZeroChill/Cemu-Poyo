#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	void EnsureBrawlOnlineCoreInit()
	{
		if (g_coreInited || !BrawlOnlineCore::IsAvailable())
			return;
		g_coreInited = true;

		std::string onlineDir;
		if (const char* envDir = std::getenv("CEMU_BRAWL_ONLINE_DIR"); envDir && envDir[0])
			onlineDir = envDir;
		else if (auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value() && !cliDir->empty())
			onlineDir = cliDir->string();
		else
			onlineDir = ActiveSettings::GetUserDataPath("brawlonline").string();

		std::string mmHost = "mm.brawlonline.net";
		if (const char* envHost = std::getenv("CEMU_BRAWL_ONLINE_MM_HOST"); envHost && envHost[0])
			mmHost = envHost;

		uint16_t mmPort = 43114;
		if (const char* envPort = std::getenv("CEMU_BRAWL_ONLINE_MM_PORT"); envPort && envPort[0])
		{
			const unsigned long p = std::strtoul(envPort, nullptr, 10);
			if (p > 0 && p <= 65535)
				mmPort = static_cast<uint16_t>(p);
		}

		std::string accountsUrl = "https://accounts.brawlonline.net";
		if (const char* envAcc = std::getenv("CEMU_BRAWL_ONLINE_ACCOUNTS_URL"); envAcc && envAcc[0])
			accountsUrl = envAcc;

		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [](const std::string& text, uint32_t, uint32_t) {
			cemuLog_log(LogType::Force, "[BrawlOnlineCore] {}", text);
		};
		{
			std::lock_guard lk(g_mtx);
			g_onlineDir = onlineDir;
		}
		BrawlOnlineCore::Init(onlineDir, mmHost, mmPort, accountsUrl, std::move(cb));
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		EnsurePersistedPickLoaded(acc.uid);
	}


	bool IsSelfTestEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_TEST");
		return v && v[0] && v[0] != '0';
	}

	bool IsGameplayRollbackEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
		if (v && std::strcmp(v, "0") == 0)
			return false;
		return Rollback::IsEnabled() || (v && v[0] && v[0] != '0') || IsSelfTestEnvSet();
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool IsGameplayRollbackEnabled()
	{
		return g_enabled.load(std::memory_order_relaxed);
	}

	bool IsGameplayRollbackEligible()
	{
		return g_eligible.load(std::memory_order_relaxed);
	}

	State GetState()
	{
		return g_state.load(std::memory_order_acquire);
	}

	const char* StateToString(State s)
	{
		switch (s)
		{
		case State::Disabled:        return "disabled";
		case State::Booting:         return "booting";
		case State::LocalCssIdle:    return "local_css_idle";
		case State::Searching:       return "searching";
		case State::RankedCharPick:  return "ranked_char_pick";
		case State::StageStriking:   return "stage_striking";
		case State::LaunchingMatch:  return "launching_match";
		case State::InMatchRollback: return "in_match_rollback";
		case State::ReturningToCss:  return "returning_to_css";
		}
		return "unknown";
	}


	std::string GetCurrentSceneName()
	{
		std::lock_guard lk(g_mtx);
		return g_currentScene;
	}


	uint8_t GetActiveHumanSlotMask()
	{
		return g_activeHumanSlotMask.load(std::memory_order_acquire);
	}

	uint8_t GetGcSlotMask()
	{
		return g_gcSlotMask.load(std::memory_order_acquire);
	}

	bool IsLocalPreferringGcAdapter()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube;
	}

	void SetLocalInputDelay(int delay)
	{
		Rollback::SetUserInputDelay(std::clamp(delay, 0, 9));
	}

	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc)
	{
		std::lock_guard lk(g_mtx);
		g_testKeyConfigOverride = enabled;
		if (enabled)
		{
			g_testKeyConfig = kc;
			g_hasRememberedKeyConfig = true;
			g_rememberedKeyConfig = kc;
		}
		else
		{
			g_testKeyConfig.fill(0);
		}
	}

	LocalPadSource GetActiveLocalPadSource()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
	}

	uint32_t GetActiveLocalGcPort()
	{
		return g_activeLocalGcPort.load(std::memory_order_acquire);
	}


	bool RequestMatchLaunch(const MatchSetup& setup)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
			return false;
		MatchSetup resolved = setup;
		ResolveColorClashes(resolved);
		std::lock_guard lk(g_mtx);
		g_queuedSetup = std::move(resolved);
		g_activeMatchSeedAtomic.store(g_queuedSetup.matchSeed, std::memory_order_release);
		g_pendingLaunch = true;
		return true;
	}

	void RequestReturnToCss()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			g_abortingToCss.store(true, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
			const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
			if (bc >= 0x10000000u)
				ApplyMeleeAbortFlags(bc);
		}
		std::lock_guard lk(g_mtx);
		g_pendingReturnToCss = true;
		g_abortReturnDeadlineFrame = Rollback::GetBootSwapCount() + 300;
	}

	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		bool inRoomNow = false;
		bool canPracticeQueue = false;
		{
			std::lock_guard lk(g_mtx);
			g_activeSearchMode = mode;
			g_activeConnectCode = connectCode;
			g_searchStartedAt = std::chrono::steady_clock::now();
			g_onlineCssSession = true;
			g_onlineCssLock = true;
			g_onlineCssTransientError.clear();
			inRoomNow = g_inRoomSessionMode;
			canPracticeQueue = !inRoomNow &&
			                   !g_inPracticeQueue.load(std::memory_order_acquire) &&
			                   (mode == BrawlOnlineCore::SearchMode::Unranked || mode == BrawlOnlineCore::SearchMode::Ranked) &&
			                   Rollback::HasBaseSnapshot() &&
			                   g_hasPracticeUpdateMatchState &&
			                   g_hasPracticeActivateHelpers &&
			                   g_hasBuildMatchFromCss &&
			                   g_hasStateQueueClear &&
			                   g_hasStateQueuePush &&
			                   g_hasReplaceSceneIfNamed &&
			                   g_hasScenePush &&
			                   g_hasSceneReqSetName;
		}
		if (!BrawlOnlineCore::StartSearch(mode, connectCode))
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Could not start matchmaking (sign in via launcher)");
			return false;
		}
		g_state.store(State::Searching, std::memory_order_release);
		if (canPracticeQueue)
			g_pendingEnterPractice.store(true, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
		return true;
	}

	void CancelMatchmaking()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::CancelSearch();
		g_pendingEnterPractice.store(false, std::memory_order_release);
		const bool wasInPractice = g_inPracticeQueue.load(std::memory_order_acquire) ||
		                           g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
		if (wasInPractice)
			g_pendingExitPracticeToCss.store(true, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssLock = wasInPractice;
			g_onlineCssTransientError.clear();
		}
		if (g_state.load(std::memory_order_acquire) == State::Searching)
			g_state.store(Rollback::HasBaseSnapshot() ? State::LocalCssIdle : State::Booting, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
	}


	OverlayHudState GetOverlayHudState()
	{
		OverlayHudState out{};
		if (!g_enabled.load(std::memory_order_relaxed))
			return out;
		out.active = true;
		out.state = g_state.load(std::memory_order_acquire);

		const auto netHud = (out.state == State::InMatchRollback) ? Rollback::GetNetHudMetrics() : Rollback::NetHudMetrics{};
		const auto now = std::chrono::steady_clock::now();
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		std::string code;
		std::chrono::steady_clock::time_point searchStart{};
		std::string transientErr;
		{
			std::lock_guard lk(g_mtx);
			sm = g_activeSearchMode;
			code = g_activeConnectCode;
			searchStart = g_searchStartedAt;
			out.searchMode = sm;
			out.onlineCssSession = g_onlineCssSession;
			out.onOnlineCss = g_onlineCssSession && g_onCssLive &&
				!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				(out.state != State::LaunchingMatch && out.state != State::InMatchRollback && out.state != State::StageStriking);
			out.inRoomMode = g_inRoomSessionMode;
			out.inPracticeQueue = g_inPracticeQueue.load(std::memory_order_acquire);
			out.cssLocked = g_onlineCssLock || (out.state == State::Searching) || g_roomLocalReady;
			out.localCoinPlaced = g_localCoinPlaced;
			out.localFighterId = g_localLiveFighterId;
			out.localCostumeId = g_localLiveCostumeId;
			out.targetCode = code;
			out.codePrompt = g_codePrompt;
			out.codePromptError = g_codePromptError;
			out.roomLocalReady = g_roomLocalReady;
			out.roomBarFocused = g_roomBarFocused;
			out.roomBarFocusIdx = g_roomBarFocusIdx;
			if (g_directKickHoldSlot >= 0)
			{
				out.roomKickHoldSlot = g_directKickHoldSlot;
				out.roomKickHoldProgress = std::min(1.0f, static_cast<float>(g_directKickHoldFrames) / 48.0f);
			}
			else
			{
				out.roomKickHoldSlot = g_roomKickHoldSlot;
				out.roomKickHoldProgress = (g_roomKickHoldSlot >= 0) ? std::min(1.0f, static_cast<float>(g_roomKickHoldFrames) / 48.0f) : 0.0f;
			}
			out.roomRules = g_roomRules;
			out.roomRulesTab = g_roomRulesTab;
			out.roomStageSwitchCursor = g_roomStageSwitchCursor;
			if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
				out.roomRulesToast = g_roomRulesToast;
			out.availableRulesets = g_availableRulesets;
			out.selectedRulesetIdx = g_selectedRulesetIdx;
			out.localInputDelay = Rollback::GetEffectiveInputDelay();
			out.withFriendsCursor = g_withFriendsCursor;
			out.roomRulesCursor = g_roomRulesCursor;
			out.pingPopupCursor = g_pingPopupCursor;
			out.pingCheckMySubmitted = (g_pingCheckActive && g_pingCheckMyAnswer != 0u);
			out.pingCheckWaitingPeer = (g_pingCheckActive && g_pingCheckMyAnswer == 1u && g_pingCheckPeerAnswer == 0u);
			out.keypadText = g_keypadText;
			out.keypadGhostSuffix = g_keypadGhostSuffix;
			out.keypadSuggestionFull = g_keypadSuggestionFull;
			out.keypadCursorRow = g_keypadRow;
			out.keypadCursorCol = g_keypadCol;
			out.recentCodes = g_recentCodes;
			out.recentCodeIdx = g_recentCodeIdx;
			if (g_onlineMenuBlockedNotice && now < g_onlineMenuBannerUntil)
			{
				out.onlineMenuBlockedNotice = true;
				out.onlineMenuBannerText = g_onlineMenuBannerText;
			}
			if (out.roomBarFocused)
			{
				static constexpr const char* kBarTips[4] = {
					"Room Rules & Set Format",
					"Cycle Teams Mode (Host)",
					"Cycle Room Visibility (Host)",
					"Toggle Sit Out / Play",
				};
				if (out.roomBarFocusIdx >= 0 && out.roomBarFocusIdx < 4)
					out.roomBarHoverTooltip = kBarTips[out.roomBarFocusIdx];
				else if (out.roomBarFocusIdx >= 4 && out.roomBarFocusIdx < 8)
					out.roomBarHoverTooltip = "P" + std::to_string(out.roomBarFocusIdx - 3) + ": Hold A to Kick / Click to Toggle";
			}
			out.inMatchNet = (out.state == State::InMatchRollback && g_activeSetup.startNetSession);
			out.setGameNumber = std::max<uint32_t>(1u, g_activeGameNumber);
			out.setWinsP1 = g_setWins[0];
			out.setWinsP2 = g_setWins[1];
			out.peerDisconnected = g_peerDisconnectedLatched || netHud.peerDisconnected;
			out.disconnectCountdownFrames = g_disconnectCountdownFrames;
			out.inTwosPartyMode = g_inTwosPartyMode;
			out.directPeerConnected = g_directPeerConnected;
			out.pingCheckRttMs = g_pingCheckMeasuredMs;
			if (g_pingCheckActive)
			{
				const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_pingCheckOpenedAt).count();
				out.pingCheckSecondsLeft = static_cast<int>(std::clamp<long long>(15 - elapsed, 0, 15));
			}
			out.charPickActive = g_charPickActive;
			out.charPickMyLocked = g_charPickMyLocked;
			out.charPickPeerLocked = g_charPickPeerLocked;
			if (g_charPickActive)
			{
				const int mySlot = g_charPickHandover.localSlot;
				out.charPickTurnSlot = (g_charPickWinnerSlot < 0) ? mySlot
					: ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot);
				const auto rem = std::chrono::duration_cast<std::chrono::seconds>(g_charPickDeadline - now).count();
				out.charPickSeconds = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				if (g_charPickPeerFighter != 0xFFu)
					out.charPickWinnerFighter = Smash4FighterName(g_charPickPeerFighter);
			}
			out.desyncDetectedInGame = g_desyncDetectedInGame;
			out.desyncRecoveryCount = g_desyncRecoveryCount;
			out.desyncCountdownFrames = g_desyncCountdownFrames;
			out.pauseQuitHintFrames = g_pauseQuitHintFrames.load(std::memory_order_acquire);
			out.localPadIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
				out.quickChatBanner = g_quickChatBanner;
			if (!g_onlineCssTransientError.empty() && now < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
		}
		if (out.inMatchNet)
		{
			if (!netHud.remoteName.empty())
				out.opponentName = netHud.remoteName;
			if (!netHud.remoteCode.empty())
				out.opponentCode = netHud.remoteCode;
			out.opponentPingMs = netHud.avgPingMs;
			out.rollbackDepth = static_cast<int>(netHud.maxRollbackDepth);
			out.inputDelay = netHud.inputDelay;
		}

		if (out.codePrompt == CodePromptKind::WithFriendsMenu)
		{
			out.codePromptTitle = "BrawlOnline - With Friends";
			out.codePromptHint = "Choose Direct 1v1, Create Room, or Join Room (2-4P Rollback)";
		}
		else if (out.codePrompt == CodePromptKind::DirectConnectCode)
		{
			out.codePromptTitle = "DIRECT 1V1 - CONNECT CODE";
			out.codePromptHint = "Enter opponent connect code (e.g. ABCD#123)";
		}
		else if (out.codePrompt == CodePromptKind::JoinRoomCode)
		{
			out.codePromptTitle = "JOIN ROOM - 4-LETTER CODE";
			out.codePromptHint = "Enter 4-letter room code (no vowels or Y, e.g. KFQB)";
		}
		else if (out.codePrompt == CodePromptKind::RoomRulesModal)
		{
			out.codePromptTitle = "ROOM RULES & SET FORMAT";
			out.codePromptHint = "Configure set format, stage choice, stocks & timer";
		}
		else if (out.codePrompt == CodePromptKind::RankedPingPopup)
		{
			out.codePromptTitle = "HIGH PING WARNING";
			out.codePromptHint = "Connection ping is high. Play anyway or cancel without penalty?";
		}
		else if (out.codePrompt == CodePromptKind::RulesetCode)
		{
			out.codePromptTitle = "RULESET CODE";
			out.codePromptHint = "Enter 6-letter ruleset code (consonants only)";
		}

		BrawlOnlineCore::SearchStatus st{};
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			out.loggedIn = acc.loggedIn;
			out.accountName = acc.displayName;
			out.connectCode = acc.connectCode;
			out.rankedRating = acc.rankedRating;
			out.showRank = acc.showRank;
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			out.rankedSetsPlayed = rk.setsPlayed;
			out.rankedRatingReady = (rk.state == 2u);
			if (rk.state == 2u)
			{
				if (rk.rating > 0.0f)
					out.rankedRating = rk.rating;
				out.hasRankedRatingChange = rk.hasChange;
				out.rankedRatingChange = rk.change;
			}
			if (acc.loggedIn)
			{
				out.accountTag = acc.displayName;
				if (!acc.connectCode.empty())
					out.accountTag += " (" + acc.connectCode + ")";
				if (acc.rankedRating > 0.0f)
					out.accountTag += "  " + std::to_string(static_cast<int>(acc.rankedRating + 0.5f)) + " Elo";
			}
			else
			{
				out.accountTag = "BrawlOnline (Sign in via launcher)";
			}

			st = BrawlOnlineCore::GetSearchStatus();
			if (!st.errorMessage.empty())
				out.errorLine = st.errorMessage;
			if (st.match.has_value())
			{
				for (const auto& p : st.match->players)
				{
					if (!p.isLocal)
					{
						out.opponentName = p.displayName;
						out.opponentCode = p.connectCode;
						break;
					}
				}
			}

			// Milestone 3: Room summary (matches docs/design/rooms.md — hides code when Invite-only)
			const auto room = GetEffectiveRoomSnapshot();
			out.roomSnapshot = room;
			if (room.inRoom || room.joining)
			{
				int occ = 0, rdy = 0, openCnt = 0;
				for (const auto& sl : room.slots)
				{
					if (sl.open) ++openCnt;
					if (sl.occupied) { ++occ; if (sl.ready) ++rdy; }
				}
				if (room.inRoom)
				{
					const std::string codeStr = (!room.inviteOnly && !room.code.empty()) ? (" " + room.code) : " (Invite Only)";
					out.roomSummary = "Room" + codeStr + " [" + std::to_string(occ) + "/" + std::to_string(std::max(openCnt, 2)) + ", " + std::to_string(rdy) + " ready]";
					if (!room.statusText.empty())
						out.roomSummary += " — " + room.statusText;
				}
				else
				{
					out.roomSummary = room.statusText.empty() ? "Connecting to room..." : room.statusText;
				}
				if (room.error && !room.statusText.empty())
					out.errorLine = room.statusText;
			}

			// Milestone 3: Stage Striking & Counterpicking line
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (ss.active)
			{
				std::string line = !ss.text.empty() ? ss.text : (ss.myTurn ? "Your turn" : "Opponent's turn");
				if (ss.seconds > 0)
					line += " (" + std::to_string(ss.seconds) + "s)";
				if (!ss.selectable.empty())
				{
					line += " [";
					for (size_t i = 0; i < ss.selectable.size(); ++i)
					{
						if (i > 0) line += ", ";
						line += Smash4StageShortName(ss.selectable[i]);
					}
					line += "]";
				}
				out.stageStrikeLine = std::move(line);
				std::lock_guard lk(g_mtx);
				for (int s = 0; s < 4; ++s)
				{
					const auto& ps = g_activeSetup.players[s];
					if (!ps.active)
						continue;
					out.sssSlotActive[s] = true;
					out.sssPlayerNames[s] = !ps.nametag.empty() ? ps.nametag : ("P" + std::to_string(s + 1));
					out.sssFighterNames[s] = (ps.fighterId != 0xFFu) ? Smash4FighterName(ps.fighterId) : "Random";
				}
				if (!ss.dsrLocked.empty())
				{
					std::string dsr;
					for (size_t i = 0; i < ss.dsrLocked.size(); ++i)
					{
						if (i > 0) dsr += ", ";
						dsr += Smash4StageShortName(ss.dsrLocked[i]);
					}
					out.sssDsrLockedText = "DSR Locked: " + dsr;
				}
				out.sssDsrLockedStages = ss.dsrLocked;
				out.sssStruckStages = ss.struck;
				out.sssRemoteHoverStageId = -1;
				out.sssRemoteHoverSlot = -1;
				std::string hov;
				const int mySssSlot = g_hasActiveHandover ? g_activeHandover.localSlot : -1;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid || g_s4ssRemoteHover[s].stageId == 0xFFu)
						continue;
					if (out.sssRemoteHoverStageId < 0 && s != mySssSlot)
					{
						out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
						out.sssRemoteHoverSlot = s;
					}
					if (!hov.empty()) hov += "  |  ";
					hov += "P" + std::to_string(s + 1) + ": " + Smash4StageShortName(g_s4ssRemoteHover[s].stageId) +
						(g_s4ssRemoteHover[s].isOmega ? " [Ω]" : "");
				}
				if (out.sssRemoteHoverStageId < 0)
				{
					for (int s = 0; s < 4; ++s)
					{
						if (g_s4ssRemoteHover[s].valid && g_s4ssRemoteHover[s].stageId != 0xFFu)
						{
							out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
							out.sssRemoteHoverSlot = s;
							break;
						}
					}
				}
				out.sssRemoteHoverText = std::move(hov);
				out.sssLegendText = ss.myTurn
					? (ss.isStriking ? "A: Strike Starter" : (ss.type == BrawlOnlineCore::StageStepType::Ban ? "A: Ban Stage" : "A: Pick Stage"))
					: "Waiting for opponent...";
				if (ss.alternateStages)
					out.sssLegendText += "  |  X: Omega";
			}

			// Milestone 3: QuickChat wheel state & recent chat feed
			std::string sentQc;
			const auto qc = BrawlOnlineCore::QuickChatTick(sentQc);
			out.quickChatSinceMs = qc.sinceMs;
			out.quickChatLastPressMs = qc.lastPressMs;
			out.quickChatNowMs = qc.nowMs;
			out.quickChatOpenMs = qc.openMs;
			out.quickChatPortSlot = static_cast<uint8_t>(std::clamp(out.roomSnapshot.inRoom ? out.roomSnapshot.localSlot : 0, 0, 3));
			out.quickChatErrorNotice = qc.errorNotice;
			if (qc.open && qc.group >= 0 && qc.group < 4 && qc.messages.size() >= 16)
			{
				out.quickChatOpen = true;
				out.quickChatGroup = qc.group;
				for (int i = 0; i < 4; ++i)
					out.quickChatGroupPhrases[i] = qc.messages[static_cast<size_t>(qc.group) * 4 + i];
			}
			{
				bool chatChangedDummy = false;
				const auto cv = BrawlOnlineCore::ChatGetView(0, chatChangedDummy);
				out.recentChatLines = cv.recentLines;
			}

			// Milestone 3: Spectate / RoomWatch status
			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			if (!sp.summary.empty())
				out.spectateLine = sp.summary;
		}
		else
		{
			out.accountTag = "BrawlOnline Rollback";
		}

		if (out.errorLine.empty() && !transientErr.empty())
			out.errorLine = transientErr;

		if (out.inRoomMode)
		{
			out.modeLabel = "ROOM";
		}
		else
		{
			switch (sm)
			{
			case BrawlOnlineCore::SearchMode::Ranked:   out.modeLabel = "RANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Unranked: out.modeLabel = "UNRANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Direct:   out.modeLabel = "DIRECT 1V1"; break;
			case BrawlOnlineCore::SearchMode::Teams:    out.modeLabel = "ROOM"; break;
			default:                                    out.modeLabel = "ONLINE"; break;
			}
		}

		// Exact BrawlOnline unified status line strings (docs/game-code.md §6 & §14)
		if (out.state == State::LaunchingMatch)
		{
			out.statusLine = "Loading match...";
		}
		else if (out.state == State::InMatchRollback)
		{
			out.statusLine = "Gameplay Rollback Active";
		}
		else if (out.inRoomMode)
		{
			const auto& rm = out.roomSnapshot;
			out.roomSetActive = rm.set.active;
			out.roomSetPaused = rm.set.paused;
			out.roomSetCanResume = rm.set.canResume;
			out.roomSetFinished = rm.set.finished;
			out.roomSetWinner = rm.set.winner;
			out.roomSetScore = { rm.set.score[0], rm.set.score[1] };
			out.roomSetGame = rm.set.game;
			for (int s = 0; s < 4; ++s)
			{
				if (s < static_cast<int>(rm.slots.size()))
				{
					const auto& sl = rm.slots[s];
					out.roomSlotWins[s] = sl.wins;
					out.roomSlotReady[s] = (s == rm.localSlot) ? out.roomLocalReady : sl.ready;
					out.roomSlotSitOut[s] = sl.sittingOut;
					out.roomSlotWatching[s] = sl.watching;
					out.roomSlotTeams[s] = sl.team;
					out.roomSlotOccupied[s] = sl.occupied;
					out.roomSlotOpen[s] = sl.open;
					out.roomSlotIsHost[s] = sl.host;
					out.roomPanelNames[s] = BuildPanelDisplayName(rm, s, out.roomLocalReady);
					out.roomPanelBadges[s] = BuildPanelStatusText(rm, s, out.roomLocalReady, out.localCoinPlaced);
				}
				else
				{
					out.roomPanelNames[s] = "OPEN";
					out.roomPanelBadges[s] = "OPEN";
				}
			}
			const char* boLbl = (out.roomRules.bestOf == 3) ? "Bo3" : (out.roomRules.bestOf == 5 ? "Bo5" : (out.roomRules.bestOf == 7 ? "Bo7" : "Free Play"));
			out.roomRulesSummaryTag = std::string(boLbl) + " · " + std::to_string(out.roomRules.stocks) + "st " +
				std::to_string(out.roomRules.timeMinutes) + "m" +
				(!rm.ruleset.name.empty() ? (" · " + rm.ruleset.name) : "");
			if (rm.hostSlot >= 0 && rm.hostSlot < static_cast<int>(rm.slots.size()) && !rm.slots[rm.hostSlot].name.empty())
				out.roomHostTag = "Host: " + rm.slots[rm.hostSlot].name;
			else if (rm.isHost)
				out.roomHostTag = "Host: You";

			if (!rm.inRoom)
				out.statusLine = rm.statusText.empty() ? "Connecting to room..." : rm.statusText;
			else if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) && rm.slots[rm.localSlot].sittingOut)
				out.statusLine = "Sitting out - Press START to play";
			else if (out.roomLocalReady)
				out.statusLine = "Ready - Waiting for players (B/Z: Cancel)";
			else if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (!rm.statusText.empty() && !rm.error)
				out.statusLine = rm.statusText;
			else
				out.statusLine = "Press START to ready";
		}
		else if (out.state == State::Searching)
		{
			const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - searchStart).count();
			out.searchElapsedSecs = static_cast<uint32_t>(std::max<long long>(0, secs));
			const long long m = out.searchElapsedSecs / 60;
			const long long s = out.searchElapsedSecs % 60;
			char tbuf[32]{};
			std::snprintf(tbuf, sizeof(tbuf), " (%lld:%02lld)", m, s);
			if (st.state == BrawlOnlineCore::SearchState::OpponentConnecting)
				out.statusLine = !out.opponentName.empty() ? ("Connecting to " + out.opponentName + "...") : "Connecting to opponent...";
			else if (sm == BrawlOnlineCore::SearchMode::Direct && !code.empty())
				out.statusLine = "Searching for " + code + tbuf;
			else
				out.statusLine = std::string("Searching for opponent") + tbuf;
		}
		else if (out.onOnlineCss)
		{
			if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
				out.statusLine = "Press START to enter code";
			else
				out.statusLine = "Press START to search";
		}
		else if (out.state == State::LocalCssIdle)
		{
			out.statusLine = "Local CSS ready";
		}
		return out;
	}


	void RespondRankedPingCheck(bool accept)
	{
		bool pgActive = false;
		uint32_t measuredMs = 0;
		bool closeNative = false;
		{
			std::lock_guard lk(g_mtx);
			pgActive = g_pingCheckActive;
			measuredMs = g_pingCheckMeasuredMs;
			if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
				g_pendingNativePopup.valid = false;
			if (g_nativePopupOpen.load(std::memory_order_acquire) &&
			    g_activeNativePopupPurpose == NativePopupPurpose::RankedPingCheck)
				closeNative = true;
			if (pgActive)
			{
				g_pingCheckMyAnswer = accept ? 1u : 2u;
				if (!accept || g_pingCheckPeerAnswer != 0u)
				{
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
				}
			}
			else
			{
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (!accept)
				{
					g_onlineCssLock = false;
					SetTransientCssErrorLocked("Match cancelled due to high ping", 3);
				}
			}
		}
		if (closeNative)
			g_pendingCloseNativePopup.store(true, std::memory_order_release);
		if (pgActive)
		{
			SendS4pgAnswer(accept ? 1u : 2u, measuredMs);
			cemuLog_log(LogType::Force, "[Smash4S4PG] Local player chose {} (rtt={}ms)", accept ? "PLAY" : "CANCEL", measuredMs);
		}
	}

	void SetPingCheckThresholdMs(uint32_t ms)
	{
		g_pingCheckThresholdMs.store(ms, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4S4PG] Ping check threshold set to {}ms", ms);
	}

	void TriggerTestDesync(bool enabled)
	{
		g_testDesyncTrigger.store(enabled, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] Test desync trigger set to {}", enabled ? 1 : 0);
	}

	bool SendChatText(const std::string& text)
	{
		if (text.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		return BrawlOnlineCore::ChatSend(text);
	}


	// ---- Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate APIs ----
	void EnsureOnlineCoreInit()
	{
		EnsureBrawlOnlineCoreInit();
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		return BrawlOnlineCore::RoomCreate(isPublic, teams);
	}

	bool RoomJoin(const std::string& roomCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		std::string err;
		if (!BrawlOnlineCore::RoomJoin(roomCode, &err))
			return false;
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		return true;
	}

	bool RoomLeave()
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_roomBarFocused = false;
			g_inRoomSessionMode = false;
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			g_pendingOpenNativeRules.store(false, std::memory_order_release);
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_directKickHoldSlot = -1;
			g_directKickHoldFrames = 0;
		}
		return BrawlOnlineCore::IsAvailable() ? BrawlOnlineCore::RoomLeave() : false;
	}

	void RoomSetReady(bool ready)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = ready;
			g_onlineCssLock = ready;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto snap = BrawlOnlineCore::GetRoomSnapshot();
			BrawlOnlineCore::RoomSetLocalLock(ready, snap.gameNumber, g_rememberedFighterId, g_rememberedCostumeId, g_roomRules.stocks);
		}
		UpdateOnlineCssMsbtOverrides();
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				auto& sl = g_mockRoomSnapshot.slots[slot0to3];
				if (!open && sl.occupied)
				{
					sl.occupied = false;
					sl.ready = false;
					sl.sittingOut = false;
					sl.watching = false;
					sl.fighterId = 0xFF;
					sl.name.clear();
				}
				sl.open = open;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetSlot(slot0to3, open) : false;
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasVis = true;
			g_roomOptVisibility = vis;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.visibility = vis;
				g_mockRoomSnapshot.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
				g_mockRoomSnapshot.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
				g_mockRoomSnapshot.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				UpdateOnlineCssMsbtOverrides();
				return true;
			}
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetVisibility(vis) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleVisibility()
	{
		BrawlOnlineCore::RoomVisibility cur = BrawlOnlineCore::RoomVisibility::Public;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.visibility;
			else if (g_roomOptHasVis)
				cur = g_roomOptVisibility;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().visibility;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomVisibility>((static_cast<uint8_t>(cur) + 1u) % 4u);
		return Smash4Online::RoomSetVisibility(next);
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasTeams = true;
			g_roomOptTeamsMode = mode;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.teamsMode = mode;
				g_mockRoomSnapshot.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				UpdateOnlineCssMsbtOverrides();
				return true;
			}
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamsMode(mode) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleTeamsMode()
	{
		BrawlOnlineCore::RoomTeamsMode cur = BrawlOnlineCore::RoomTeamsMode::Ffa;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.teamsMode;
			else if (g_roomOptHasTeams)
				cur = g_roomOptTeamsMode;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().teamsMode;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomTeamsMode>((static_cast<uint8_t>(cur) + 1u) % 5u);
		return Smash4Online::RoomSetTeamsMode(next);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
			{
				const int ls = (g_mockRoomSnapshot.localSlot >= 0 && g_mockRoomSnapshot.localSlot < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					? g_mockRoomSnapshot.localSlot : 0;
				if (ls < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					g_mockRoomSnapshot.slots[ls].team = static_cast<uint8_t>(team0to2 % 3u);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamColor(team0to2) : false;
	}

	bool RoomSetSitOut(int slot0to3, bool sitOut)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				g_mockRoomSnapshot.slots[slot0to3].sittingOut = sitOut;
				if (sitOut && slot0to3 == g_mockRoomSnapshot.localSlot)
					g_roomLocalReady = false;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto snap = BrawlOnlineCore::GetRoomSnapshot();
		if (sitOut && slot0to3 == snap.localSlot)
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
		}
		return BrawlOnlineCore::RoomSetSitOut(slot0to3, sitOut);
	}

	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap)
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = true;
			g_mockRoomSnapshot = snap;
			g_inRoomSessionMode = true;
			g_roomOptHasTeams = false;
			g_roomOptHasVis = false;
			g_cssLastTeamModeApplied = -1;
			++g_cssMockVersion;
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state injected (code='{}', teamsMode={}, vis={}, slots={})",
			snap.code, static_cast<int>(snap.teamsMode), static_cast<int>(snap.visibility), snap.slots.size());
	}

	void ClearMockRoomState()
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = false;
			g_mockRoomSnapshot = {};
			g_cssLastTeamModeApplied = -1;
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state cleared");
	}


	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::QuickChatSendDirect(group, dir, sentTextOut))
			return false;
		{
			std::lock_guard lk(g_mtx);
			g_quickChatBanner = sentTextOut;
			g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] QuickChat sent (g={}, d={}): '{}'", group, dir, sentTextOut);
		return true;
	}

	void AbortSpectate()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::SpectateAbortWatch();
	}

	void TriggerLras()
	{
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			return;
		g_loggedUnpausedAbort.store(false, std::memory_order_release);
		g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
		g_pendingLrasAbort.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] LRAS requested (queued clean abort to CSS)");
	}

	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike,
	                        bool enableCharPick, bool skipPingCheck)
	{
		std::lock_guard lk(g_mtx);
		g_injectedTestHandover = ho;
		g_injectedSkipStageStrike = skipStageStrike;
		g_injectedEnableCharPick = enableCharPick;
		g_injectedSkipPingCheck = skipPingCheck;
		g_hasInjectedTestHandover = true;
		g_activeSearchMode = ho.mode;
		g_inRoomSessionMode = (ho.mode == BrawlOnlineCore::SearchMode::Teams);
		cemuLog_log(LogType::Force, "[Smash4Online] Injected test handover (matchId='{}', mode={}, localSlot={}, localPort={}, players={}, skipStrike={}, charPick={}, skipPing={})",
			ho.matchId, static_cast<int>(ho.mode), ho.localSlot, ho.localPort, ho.players.size(),
			skipStageStrike ? 1 : 0, enableCharPick ? 1 : 0, skipPingCheck ? 1 : 0);
	}

	uint32_t GetSyntheticPrincipalId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn && !acc.uid.empty())
			{
				const uint32_t h = static_cast<uint32_t>(Fnv1a64(acc.uid) & 0x7FFFFFFFu);
				return h ? h : 0x424F0001u;
			}
		}
		return 0x424F0001u;
	}

	std::string GetSyntheticAccountId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn)
			{
				if (!acc.connectCode.empty())
					return acc.connectCode.substr(0, 16);
				if (!acc.displayName.empty())
					return acc.displayName.substr(0, 16);
			}
		}
		return "BrawlOnline";
	}


	void FillHarnessStatusJson(picojson::object& out)
	{
		out["eligible"] = picojson::value(g_eligible.load(std::memory_order_acquire));
		out["enabled"] = picojson::value(g_enabled.load(std::memory_order_acquire));
		out["state"] = picojson::value(std::string(StateToString(GetState())));
		out["scene"] = picojson::value(GetCurrentSceneName());
		out["has_base_snapshot"] = picojson::value(Rollback::HasBaseSnapshot());
		out["in_practice_queue"] = picojson::value(g_inPracticeQueue.load(std::memory_order_acquire));
		out["mm_available"] = picojson::value(BrawlOnlineCore::IsAvailable());
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto st = BrawlOnlineCore::GetSearchStatus();
			out["mm_logged_in"] = picojson::value(acc.loggedIn);
			out["mm_display_name"] = picojson::value(acc.displayName);
			out["mm_code"] = picojson::value(acc.connectCode);
			out["mm_state"] = picojson::value(static_cast<double>(static_cast<int>(st.state)));
			out["mm_error"] = picojson::value(st.errorMessage);
			out["mm_local_port"] = picojson::value(static_cast<double>(st.localPort));

			// Milestone 3 telemetry: Room (full docs/design/rooms.md fields), Stage Striking, QuickChat & Spectate
			const auto room = GetEffectiveRoomSnapshot();
			picojson::object roomObj;
			roomObj["in_room"] = picojson::value(room.inRoom);
			roomObj["joining"] = picojson::value(room.joining);
			roomObj["code"] = picojson::value(room.inviteOnly ? "" : room.code);
			roomObj["is_host"] = picojson::value(room.isHost);
			roomObj["visibility"] = picojson::value(static_cast<double>(static_cast<int>(room.visibility)));
			roomObj["teams_mode"] = picojson::value(static_cast<double>(static_cast<int>(room.teamsMode)));
			roomObj["invite_only"] = picojson::value(room.inviteOnly);
			roomObj["local_slot"] = picojson::value(static_cast<double>(room.localSlot));
			roomObj["host_slot"] = picojson::value(static_cast<double>(room.hostSlot));
			roomObj["game_number"] = picojson::value(static_cast<double>(room.gameNumber));
			roomObj["status_text"] = picojson::value(room.statusText);
			roomObj["ready"] = picojson::value(g_roomLocalReady);
			picojson::array rSlotsArr;
			for (const auto& sl : room.slots)
			{
				picojson::object so;
				so["open"] = picojson::value(sl.open);
				so["occupied"] = picojson::value(sl.occupied);
				so["host"] = picojson::value(sl.host);
				so["ready"] = picojson::value(sl.ready);
				so["sitting_out"] = picojson::value(sl.sittingOut);
				so["watching"] = picojson::value(sl.watching);
				so["in_game"] = picojson::value(sl.inGame);
				so["team"] = picojson::value(static_cast<double>(sl.team));
				so["fighter_id"] = picojson::value(static_cast<double>(sl.fighterId));
				so["costume_id"] = picojson::value(static_cast<double>(sl.costumeId));
				so["wins"] = picojson::value(static_cast<double>(sl.wins));
				so["display_name"] = picojson::value(sl.name);
				rSlotsArr.emplace_back(so);
			}
			roomObj["slots"] = picojson::value(rSlotsArr);
			picojson::object rRulesObj;
			rRulesObj["valid"] = picojson::value(room.rules.valid);
			rRulesObj["stocks"] = picojson::value(static_cast<double>(room.rules.stocks));
			rRulesObj["time_minutes"] = picojson::value(static_cast<double>(room.rules.timeMinutes));
			rRulesObj["team_attack"] = picojson::value(room.rules.teamAttack);
			rRulesObj["best_of"] = picojson::value(static_cast<double>(room.ruleset.bestOf));
			roomObj["rules"] = picojson::value(rRulesObj);
			out["room"] = picojson::value(roomObj);

			bool chatDummy = false;
			const auto chatView = BrawlOnlineCore::ChatGetView(0, chatDummy);
			picojson::array chatArr;
			for (const auto& ln : chatView.recentLines)
				chatArr.emplace_back(ln.sender.empty() ? ln.text : (ln.sender + ": " + ln.text));
			out["chat_lines"] = picojson::value(chatArr);
			out["recent_chat_count"] = picojson::value(static_cast<double>(chatView.recentLines.size()));
			out["show_rank"] = picojson::value(acc.showRank);
			const auto rkStat = BrawlOnlineCore::GetRankedRankInfo();
			out["ranked_sets_played"] = picojson::value(static_cast<double>(rkStat.setsPlayed));
			out["room_local_slot"] = picojson::value(static_cast<double>(room.localSlot));

			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			picojson::object ssObj;
			ssObj["active"] = picojson::value(ss.active);
			ssObj["step_type"] = picojson::value(static_cast<double>(static_cast<int>(ss.type)));
			ssObj["my_turn"] = picojson::value(ss.myTurn);
			ssObj["is_striking"] = picojson::value(ss.isStriking);
			ssObj["actor_slot"] = picojson::value(static_cast<double>(ss.actorSlot));
			ssObj["count"] = picojson::value(static_cast<double>(ss.count));
			ssObj["seconds"] = picojson::value(static_cast<double>(ss.seconds));
			ssObj["decided_stage"] = picojson::value(static_cast<double>(ss.decidedStage));
			ssObj["text"] = picojson::value(FormatSssHeaderText(ss));
			picojson::array selArr;
			for (uint8_t sid : ss.selectable)
				selArr.emplace_back(static_cast<double>(sid));
			ssObj["selectable"] = picojson::value(selArr);
			picojson::array pageArr;
			for (uint8_t sid : ss.page)
				pageArr.emplace_back(static_cast<double>(sid));
			ssObj["page"] = picojson::value(pageArr);
			picojson::array struckArr;
			for (uint8_t sid : ss.struck)
				struckArr.emplace_back(static_cast<double>(sid));
			ssObj["struck"] = picojson::value(struckArr);
			out["stage_setup"] = picojson::value(ssObj);

			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			picojson::object spObj;
			spObj["watching"] = picojson::value(sp.watching);
			spObj["uploading"] = picojson::value(sp.uploading);
			spObj["summary"] = picojson::value(sp.summary);
			out["spectate"] = picojson::value(spObj);
		}
		const auto netHud = Rollback::GetNetHudMetrics();
		const uint64_t ramHash = Rollback::GetCachedMatchRamHash();
		char ramHashBuf[32]{};
		std::snprintf(ramHashBuf, sizeof(ramHashBuf), "0x%016llx", static_cast<unsigned long long>(ramHash));
		char bcBuf[32]{};
		std::snprintf(bcBuf, sizeof(bcBuf), "0x%08x", g_battleCtrlThis.load(std::memory_order_acquire));
		const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		const uint32_t liveMatchFrame = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x314u, 4))
			? ReadBE32(matchCtrl + 0x314u)
			: 0u;
		const uint32_t liveRemainingFrames = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 4))
			? ReadBE32(matchCtrl + 0x310u)
			: 0u;

		{
			std::lock_guard lk(g_mtx);
			out["in_match_net"] = picojson::value(GetState() == State::InMatchRollback && g_activeSetup.startNetSession);
			out["sim_frame"] = picojson::value(static_cast<double>(netHud.simFrame > 0 ? netHud.simFrame : Rollback::GetSimFrame()));
			out["live_match_frame"] = picojson::value(static_cast<double>(liveMatchFrame));
			out["live_remaining_frames"] = picojson::value(static_cast<double>(liveRemainingFrames));
			out["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
			out["gc_slot_mask"] = picojson::value(static_cast<double>(g_gcSlotMask.load(std::memory_order_acquire)));
			out["has_key_config"] = picojson::value(g_hasRememberedKeyConfig);
			out["key_config_crc32"] = picojson::value(static_cast<double>(g_hasRememberedKeyConfig ? Crc32Bytes(g_rememberedKeyConfig.data(), g_rememberedKeyConfig.size()) : 0u));
			picojson::array ptArr;
			picojson::array ppArr;
			for (int i = 0; i < 4; ++i)
			{
				ptArr.emplace_back(g_panelTexts[i]);
				ppArr.emplace_back(static_cast<double>(g_panelPortraits[i]));
			}
			out["panel_texts"] = picojson::value(ptArr);
			out["panel_portraits"] = picojson::value(ppArr);
			out["ram_hash"] = picojson::value(std::string(ramHashBuf));
			out["desyncs"] = picojson::value(static_cast<double>(netHud.desyncs));
			out["rollbacks"] = picojson::value(static_cast<double>(netHud.rollbacksTriggered));
			out["max_rollback_depth"] = picojson::value(static_cast<double>(netHud.maxRollbackDepth));
			out["ping_ms"] = picojson::value(static_cast<double>(netHud.avgPingMs));
			out["stall_ms"] = picojson::value(static_cast<double>(netHud.stallMs));
			out["peer_disconnected"] = picojson::value(g_peerDisconnectedLatched || netHud.peerDisconnected);
			out["disconnect_countdown_frames"] = picojson::value(static_cast<double>(g_disconnectCountdownFrames));
			out["lras_hold_frames"] = picojson::value(static_cast<double>(g_lrasHoldFrames));
			out["battle_ctrl_ptr"] = picojson::value(std::string(bcBuf));
			out["game_number"] = picojson::value(static_cast<double>(g_activeGameNumber));

			picojson::array winsArr;
			winsArr.emplace_back(static_cast<double>(g_setWins[0]));
			winsArr.emplace_back(static_cast<double>(g_setWins[1]));
			out["set_wins"] = picojson::value(winsArr);

			picojson::array afArr;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& p = g_activeSetup.players[s];
				if (!p.active)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["fighter_id"] = picojson::value(static_cast<double>(p.fighterId));
				po["costume_id"] = picojson::value(static_cast<double>(p.costumeId));
				po["is_cpu"] = picojson::value(p.isCpu);
				po["stage_id"] = picojson::value(static_cast<double>(g_activeSetup.stageId));
				po["nametag"] = picojson::value(p.nametag);
				afArr.emplace_back(po);
			}
			out["active_setup_fighters"] = picojson::value(afArr);

			picojson::object mrObj;
			mrObj["valid"] = picojson::value(g_lastMatchResult.valid);
			mrObj["is_team_battle"] = picojson::value(g_lastMatchResult.isTeamBattle);
			mrObj["num_winners"] = picojson::value(static_cast<double>(g_lastMatchResult.numWinners));
			mrObj["winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerSlot));
			mrObj["winner_team"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerTeam));
			mrObj["display_winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.displayWinnerSlot));
			mrObj["last_place_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.lastPlaceSlot));
			mrObj["game_number"] = picojson::value(static_cast<double>(g_lastMatchResult.gameNumber));
			picojson::array mrPlayers;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& pr = g_lastMatchResult.players[s];
				if (pr.kind == 2)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["kind"] = picojson::value(static_cast<double>(pr.kind));
				po["stocks"] = picojson::value(static_cast<double>(pr.stocks));
				po["rank"] = picojson::value(static_cast<double>(pr.rank));
				po["kos"] = picojson::value(static_cast<double>(pr.kos));
				po["falls"] = picojson::value(static_cast<double>(pr.falls));
				po["sds"] = picojson::value(static_cast<double>(pr.sds));
				po["elim_frame"] = picojson::value(static_cast<double>(pr.elimFrame));
				mrPlayers.emplace_back(po);
			}
			mrObj["players"] = picojson::value(mrPlayers);
			out["last_match_result"] = picojson::value(mrObj);

			out["stage_select_ctor_hits"] = picojson::value(static_cast<double>(g_stageSelectCtorHits));
			out["friend_list_ctor_hits"] = picojson::value(static_cast<double>(g_friendListCtorHits));
			out["disabled_btn_blocks"] = picojson::value(static_cast<double>(g_disabledBtnBlockHits));
			out["css_offline_btn_suppressed"] = picojson::value(static_cast<double>(g_cssOfflineBtnSuppressedHits));
			out["css_offline_exit_blocked"] = picojson::value(static_cast<double>(g_cssOfflineExitBlockedHits));
			out["online_css_session"] = picojson::value(g_onlineCssSession);
			out["on_css_live"] = picojson::value(g_onCssLive);
			out["css_locked"] = picojson::value(g_onlineCssLock);
			out["mock_room_active"] = picojson::value(g_mockRoomActive);
			out["panel_bindings"] = picojson::value(static_cast<double>(g_panelLumenBindings.size()));
			out["coin_placed"] = picojson::value(g_localCoinPlaced);
			out["local_fighter"] = picojson::value(static_cast<double>(g_localLiveFighterId));
			out["local_costume"] = picojson::value(static_cast<double>(g_localLiveCostumeId));
			out["room_bar_focused"] = picojson::value(g_roomBarFocused);
			out["room_bar_focus_idx"] = picojson::value(static_cast<double>(g_roomBarFocusIdx));
			out["with_friends_cursor"] = picojson::value(static_cast<double>(g_withFriendsCursor));
			out["keypad_text"] = picojson::value(g_keypadText);
			out["keypad_ghost"] = picojson::value(g_keypadGhostSuffix);
			out["keypad_suggestion"] = picojson::value(g_keypadSuggestionFull);
			out["code_prompt"] = picojson::value(static_cast<double>(static_cast<int>(g_codePrompt)));
			out["code_prompt_error"] = picojson::value(g_codePromptError);
			out["quickchat_banner"] = picojson::value(g_quickChatBanner);
			const auto nowToast = std::chrono::steady_clock::now();
			out["room_rules_toast"] = picojson::value((!g_roomRulesToast.empty() && nowToast < g_roomRulesToastUntil) ? g_roomRulesToast : std::string());
			out["room_stage_switch_cursor"] = picojson::value(static_cast<double>(g_roomStageSwitchCursor));
			out["room_rulesets_count"] = picojson::value(static_cast<double>(g_availableRulesets.size()));
			out["online_menu_blocked"] = picojson::value(g_onlineMenuBlockedNotice && nowToast < g_onlineMenuBannerUntil);
			out["in_native_rules"] = picojson::value(g_inNativeRuleFlow.load(std::memory_order_acquire));
			out["native_popup_open"] = picojson::value(g_nativePopupOpen.load(std::memory_order_acquire));
			out["menu_view_id"] = picojson::value(static_cast<double>(g_activeMenuViewId.load(std::memory_order_acquire)));
			out["on_online_menu"] = picojson::value(g_currentScene == "MenuButtonSequenceScene" &&
				g_activeMenuViewVtbl.load(std::memory_order_acquire) == 0x1010F20Cu);
			picojson::array stArr, cpArr, strkArr;
			for (uint16_t id : g_roomRules.starters) stArr.emplace_back(static_cast<double>(id));
			for (uint16_t id : g_roomRules.counterpicks) cpArr.emplace_back(static_cast<double>(id));
			for (uint8_t k : g_roomRules.strikes) strkArr.emplace_back(static_cast<double>(k));
			out["room_starters"] = picojson::value(stArr);
			out["room_counterpicks"] = picojson::value(cpArr);
			out["room_bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			out["room_dsr"] = picojson::value(g_roomRules.dsr);
			out["room_style"] = picojson::value(static_cast<double>(g_roomRules.style));
			out["room_damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			out["room_item_freq"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			picojson::object rrObj;
			rrObj["style"] = picojson::value(static_cast<double>(g_roomRules.style));
			rrObj["stocks"] = picojson::value(static_cast<double>(g_roomRules.stocks));
			rrObj["time_minutes"] = picojson::value(static_cast<double>(g_roomRules.timeMinutes));
			rrObj["damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			rrObj["team_attack"] = picojson::value(g_roomRules.teamAttack);
			rrObj["pause_normal"] = picojson::value(g_roomRules.pauseNormal);
			rrObj["score_display"] = picojson::value(g_roomRules.scoreDisplay);
			rrObj["damage_gauge"] = picojson::value(g_roomRules.damageGauge);
			rrObj["item_frequency"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			rrObj["hazards"] = picojson::value(g_roomRules.hazards);
			rrObj["stock_control"] = picojson::value(g_roomRules.stockControl);
			rrObj["best_of"] = picojson::value(static_cast<double>(g_roomRules.bestOf));
			rrObj["stage_choice"] = picojson::value(static_cast<double>(g_roomRules.stageChoice));
			rrObj["bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			rrObj["dsr"] = picojson::value(g_roomRules.dsr);
			rrObj["alternate_stages"] = picojson::value(g_roomRules.alternateStages);
			rrObj["starters"] = picojson::value(stArr);
			rrObj["counterpicks"] = picojson::value(cpArr);
			rrObj["strikes"] = picojson::value(strkArr);
			rrObj["ruleset_code"] = picojson::value(g_roomRules.rulesetCode);
			rrObj["ruleset_name"] = picojson::value(g_roomRules.rulesetName);
			out["room_rules"] = picojson::value(rrObj);
			out["in_online_stage_strike"] = picojson::value(g_inOnlineStageStrike.load(std::memory_order_acquire));
			out["sss_illegal_click_rejects"] = picojson::value(static_cast<double>(g_sssIllegalClickRejects));
			out["offline_rules_saved"] = picojson::value(g_savedOfflineRules.saved);
			out["app_rule_stocks"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x02u)));
			out["app_rule_minutes"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x01u)));
			out["ping_check_active"] = picojson::value(g_pingCheckActive);
			out["ping_check_rtt_ms"] = picojson::value(static_cast<double>(g_pingCheckMeasuredMs));
			out["char_pick_active"] = picojson::value(g_charPickActive);
			{
				const int mySlot = g_charPickHandover.localSlot;
				const int cpTurn = !g_charPickActive ? -1
					: ((g_charPickWinnerSlot < 0) ? mySlot : ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot));
				out["char_pick_turn_slot"] = picojson::value(static_cast<double>(cpTurn));
				int cpSecs = 0;
				if (g_charPickActive)
				{
					const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
						g_charPickDeadline - std::chrono::steady_clock::now()).count();
					cpSecs = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				}
				out["char_pick_seconds"] = picojson::value(static_cast<double>(cpSecs));
			}
			out["char_pick_my_locked"] = picojson::value(g_charPickMyLocked);
			out["char_pick_peer_locked"] = picojson::value(g_charPickPeerLocked);
			out["desync_detected_in_game"] = picojson::value(g_desyncDetectedInGame);
			out["desync_recovery_count"] = picojson::value(static_cast<double>(g_desyncRecoveryCount));
			out["pause_quit_hint_frames"] = picojson::value(static_cast<double>(g_pauseQuitHintFrames.load(std::memory_order_acquire)));
			out["direct_peer_connected"] = picojson::value(g_directPeerConnected);
			out["in_twos_party_mode"] = picojson::value(g_inTwosPartyMode);
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				picojson::array dsrArr;
				for (uint8_t sid : ss.dsrLocked)
					dsrArr.emplace_back(static_cast<double>(sid));
				out["sss_dsr_locked"] = picojson::value(dsrArr);
			}
			{
				picojson::array hovArr;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid)
						continue;
					picojson::object ho;
					ho["slot"] = picojson::value(static_cast<double>(s));
					ho["stage"] = picojson::value(static_cast<double>(g_s4ssRemoteHover[s].stageId));
					ho["omega"] = picojson::value(g_s4ssRemoteHover[s].isOmega != 0);
					hovArr.emplace_back(ho);
				}
				out["sss_remote_hovers"] = picojson::value(hovArr);
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				const auto rk = BrawlOnlineCore::GetRankedRankInfo();
				out["ranked_rating"] = picojson::value(static_cast<double>(rk.state == 2u ? rk.rating : acc.rankedRating));
				out["ranked_change"] = picojson::value(static_cast<double>(rk.hasChange ? rk.change : 0.0f));
			}
			{
				bool repRec = false;
				std::string repPath;
				uint32_t repFrames = 0;
				uint32_t specChunks = 0;
				BrawlOnlineCore::ReplayGetStats(repRec, repPath, repFrames, specChunks);
				bool repPlay = false;
				uint32_t repPlayFrames = 0;
				uint32_t repMis = 0;
				Rollback::GetReplayPlaybackStats(repPlay, repPlayFrames, repMis);
				out["last_replay_path"] = picojson::value(repPath);
				out["replay_recording"] = picojson::value(repRec);
				out["replay_playback"] = picojson::value(repPlay);
				out["replay_frames_recorded"] = picojson::value(static_cast<double>(repFrames));
				out["replay_playback_frames"] = picojson::value(static_cast<double>(repPlayFrames));
				out["replay_checksum_mismatches"] = picojson::value(static_cast<double>(repMis));
				out["spectate_chunks_uploaded"] = picojson::value(static_cast<double>(specChunks));
			}
		}
	}


	void SetSaltyRunback(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.saltyRunback = enabled;
	}

	void SetAutoSkipResults(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.autoSkipResults = enabled;
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;

		const uint64_t bootFrame = Rollback::GetBootSwapCount();

		// 1. Capture BaseSnapshot once after CSS settles (~30 frames after EnterState(1)).
		bool doCaptureBase = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingBaseCapture && !Rollback::HasBaseSnapshot() && bootFrame >= g_cssEnteredBootFrame + 30)
			{
				g_pendingBaseCapture = false;
				doCaptureBase = true;
			}
		}
		if (doCaptureBase)
		{
			if (Rollback::CaptureBaseSnapshot(coreIndex))
			{
				{
					std::lock_guard lk(g_mtx);
					g_baseSnapshotSeqSceneThis = g_seqSceneThis;
					g_baseSnapshotSceneMgrThis = g_sceneMgrThis;
					g_baseSnapshotCssSceneThis = g_cssSceneThis;
				}
				// Preserve State::Searching if the user entered CSS from Online -> Ranked/Unranked/Direct!
				State expected = State::Booting;
				g_state.compare_exchange_strong(expected, State::LocalCssIdle, std::memory_order_acq_rel);
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot captured at bootFrame={} (scene={}, state={}, seq=0x{:08x}) — ready",
					bootFrame, GetCurrentSceneName(), StateToString(g_state.load(std::memory_order_acquire)), g_baseSnapshotSeqSceneThis);
			}
		}

		// Decrement pause-quit hint toast once per frame.
		if (int pf = g_pauseQuitHintFrames.load(std::memory_order_acquire); pf > 0)
			g_pauseQuitHintFrames.store(pf - 1, std::memory_order_release);

		auto exitPracticeToCss = [&](int32_t& ci) -> bool {
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_awaitingEnterState3.store(false, std::memory_order_release);
			g_practiceFighterActivated.store(false, std::memory_order_release);
			if (!Rollback::RestoreBaseSnapshot(ci))
			{
				g_inPracticeQueue.store(false, std::memory_order_release);
				return false;
			}
			Rollback::DisengageGameplayMatchRollback();
			WriteBE32(kVaGlobalModeId, 0x01u);
			uint8_t fid = 4u;
			uint8_t cid = 0u;
			{
				std::lock_guard lk(g_mtx);
				if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
					g_seqSceneThis = g_baseSnapshotSeqSceneThis;
				if (g_baseSnapshotSceneMgrThis >= 0x10000000u)
					g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
				g_cssSceneThis = g_baseSnapshotCssSceneThis;
				fid = (g_rememberedFighterId != 0xFFu && !IsRandomFighterId(g_rememberedFighterId)) ? g_rememberedFighterId : 4u;
				cid = g_rememberedCostumeId;
				const uint32_t sb0 = kVaCssSelectionBlock;
				WriteU8(sb0 + 0x18u + 0x02u, fid);
				WriteU8(sb0 + 0x18u + 0x04u, cid);
				WriteU8(sb0 + 0x18u + 0x05u, 0u);
				WriteU8(sb0 + 0x18u + 0x06u, 2u);
				WriteU8(sb0 + 0x18u + 0x07u, fid);
				WriteU8(sb0 + 0x18u + 0x08u, cid);
				g_onlineCssSession = true;
				g_onCssLive = true;
				g_onlineCssLock = false;
				g_localCoinPlaced = true;
				g_localLiveFighterId = fid;
				g_localLiveCostumeId = cid;
				g_cssUpdateFrame = 0u;
				g_cssMsbtRefreshPending = true;
				g_currentScene = "CharacterSelectNormalScene";
				g_pendingLocalCommit = true;
				g_pendingLocalCommitSlot = 0;
				g_pendingLocalCommitFid = fid;
				g_pendingLocalCommitCid = cid;
				g_pendingLocalCommitTeam = 0u;
				g_panelNothingCtrWidgets.fill(0u);
				g_panelNothingCtrCount = 0u;
				g_panelWinWidgets.fill(0u);
				g_panelWinCount = 0u;
				g_panelNametagObj.fill(0u);
				g_panelLumenDoc = 0u;
				g_cssBoundLumenTexts.clear();
				g_panelLumenBindings.clear();
				g_lastCommittedPanel.fill({});
			}
			g_btn08Widget.store(0u, std::memory_order_release);
			g_inPracticeQueue.store(false, std::memory_order_release);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4Online] Exited PracticeScene waiting room -> restored CSS (fid={}, cid={})",
				static_cast<unsigned>(fid), static_cast<unsigned>(cid));
			return true;
		};

		if (g_pendingExitPracticeToCss.exchange(false, std::memory_order_acq_rel))
		{
			if (g_inPracticeQueue.load(std::memory_order_acquire) || !g_onCssLive)
				exitPracticeToCss(coreIndex);
		}

		// Remember local CSS pick & live NameTag KeyConfig while idling, searching on CSS, or in Ranked char-pick
		const State curState = g_state.load(std::memory_order_relaxed);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		if (!inPractice && (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick))
		{
			uint8_t fid = 0xFF, cid = 0;
			if (ReadLocalCssPick(fid, cid))
			{
				g_rememberedFighterId = fid;
				g_rememberedCostumeId = cid;
			}
			bool testOverride = false;
			{
				std::lock_guard lk(g_mtx);
				testOverride = g_testKeyConfigOverride;
			}
			if (!testOverride)
			{
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				const bool hasKc = ReadLocalCssKeyConfig(liveKc, liveTag);
				std::lock_guard lk(g_mtx);
				g_hasRememberedKeyConfig = hasKc;
				if (hasKc)
					g_rememberedKeyConfig = liveKc;
				if (!liveTag.empty())
					g_rememberedNameTag = liveTag;
			}
		}

		// Pump active S4PG high-ping popup and S4CP Ranked character-first pick sockets.
		PumpS4pgSocket();
		if (curState == State::RankedCharPick)
			PumpS4cpSocket();

		// Flush throttled persisted CSS pick and reload if user logged in after initial boot.
		FlushPendingSavedPick();
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto accNow = BrawlOnlineCore::GetAccountInfo();
			if (accNow.loggedIn && !accNow.uid.empty())
				EnsurePersistedPickLoaded(accNow.uid);
		}

		// Milestone 3: Sync Rooms scene/screen + local CSS lock + QuickChat + StageSelectScene striking
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::GameAliveBeat();
			const std::string curScene = GetCurrentSceneName();
			if (curScene != g_lastReportedRoomScene)
			{
				g_lastReportedRoomScene = curScene;
				BrawlOnlineCore::RoomSetScene(curScene);
			}
			bool onCssLiveFlag = false;
			{
				std::lock_guard lk(g_mtx);
				onCssLiveFlag = g_onCssLive;
			}
			const bool onCss = !inPractice &&
			                   (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick) &&
			                   (curScene == "CharacterSelectNormalScene" || onCssLiveFlag);
			const auto room = BrawlOnlineCore::GetRoomSnapshot();
			SyncGuestRulesFromRoomSnapshot(room, true);
			if (room.inRoom && !g_mockRoomActive && onCss)
				RefreshAvailableRulesets();
			const bool inRoomOrJoining = (room.inRoom || room.joining || g_inRoomSessionMode);
			// Screen enum matches Online::Rooms::Screen (1=Menus, 2=OnlineCss, 3=Room, 4=OnlineBusy, 5=Match).
			const bool inNativeRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
			uint8_t screenCode = 1u;
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
				screenCode = 5u;
			else if ((onCss || inNativeRules) && inRoomOrJoining)
				screenCode = 3u;
			else if (curState == State::Searching)
				screenCode = 4u;
			else if (onCss)
				screenCode = 2u;
			if (screenCode != g_lastReportedRoomScreen)
			{
				g_lastReportedRoomScreen = screenCode;
				BrawlOnlineCore::RoomSetScreen(screenCode);
			}

			if (onCss)
				g_wasOnCss = true;
			// Leaving Online CSS back to menus automatically cancels search, unlocks CSS, and leaves active room.
			if (g_wasOnCss && curScene == "MenuButtonSequenceScene" &&
			    g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u &&
			    !g_pendingMenuSeqToCss.load(std::memory_order_acquire) &&
			    !g_pendingMenuViewExit.load(std::memory_order_acquire))
			{
				g_wasOnCss = false;
				ClearOnlineCssMsbtOverrides();
				RestoreOfflineRulesIfSaved();
				CloseS4pgSocket();
				CloseS4cpSocket();
				{
					std::lock_guard lk(g_mtx);
					g_onlineCssSession = false;
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_rulesSigInitialized = false;
					g_lastSyncedRulesSig.clear();
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_inTwosPartyMode = false;
					g_directPeerConnected = false;
					g_directOpponentName.clear();
					g_rankedOpponentName.clear();
					g_charPickActive = false;
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_pingCheckActive = false;
					g_mockRoomActive = false;
					if (g_codePrompt == CodePromptKind::RoomRulesModal ||
					    g_codePrompt == CodePromptKind::RankedPingPopup ||
					    (g_codePrompt == CodePromptKind::DirectConnectCode && g_keypadOpenedFromCss))
					{
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
					}
				}
				if (curState == State::Searching)
					CancelMatchmaking();
				if (room.inRoom || room.joining)
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Returned to menus — leaving active BrawlOnline room");
					RoomLeave();
				}
			}

			// Launcher hand-off (join-room.json): room join, room create, Direct invite, or Play Unranked/Ranked!
			if (!g_launcherSeqInitialized)
			{
				g_launcherSeqInitialized = true;
				g_lastLauncherJoinSeq = room.launcherJoinSeq;
				g_lastLauncherCreateSeq = room.launcherCreateSeq;
				g_lastLauncherDirectSeq = room.launcherDirectSeq;
			}
			else if (curState != State::InMatchRollback && curState != State::LaunchingMatch && curState != State::StageStriking)
			{
				if (room.launcherJoinSeq != g_lastLauncherJoinSeq || room.launcherCreateSeq != g_lastLauncherCreateSeq)
				{
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					{
						std::lock_guard lk(g_mtx);
						g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
						g_onlineCssSession = true;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_panelP1McForced = false;
						g_rulesSigInitialized = false;
						g_lastSyncedRulesSig.clear();
						g_lastCommittedPanel.fill({});
						g_cssBoundLumenTexts.clear();
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_inRoomSessionMode = true;
						g_codePrompt = CodePromptKind::None;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				}
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
					const uint8_t q = room.launcherDirectQueue & 0x7Fu;
					BrawlOnlineCore::SearchMode lmode = BrawlOnlineCore::SearchMode::Direct;
					std::string lcode = room.launcherDirectCode;
					if (q == 1u) { lmode = BrawlOnlineCore::SearchMode::Unranked; lcode.clear(); }
					else if (q == 2u) { lmode = BrawlOnlineCore::SearchMode::Ranked; lcode.clear(); }
					{
						std::lock_guard lk(g_mtx);
						g_onlineCssSession = true;
						g_cssAutoJoinedThisEntry = false;
						g_inRoomSessionMode = false;
						g_codePrompt = CodePromptKind::None;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					StartMatchmaking(lmode, lcode);
					if (!onCss)
						g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				}
			}

			// Poll Online::Chat / QuickChat wire messages for toast banner.
			{
				bool chatChanged = false;
				const auto chatSnap = BrawlOnlineCore::ChatGetView(g_lastChatSerial, chatChanged);
				if (chatChanged)
				{
					g_lastChatSerial = chatSnap.serial;
					for (auto it = chatSnap.recentLines.rbegin(); it != chatSnap.recentLines.rend(); ++it)
					{
						if (it->kind == 0u || it->kind == 1u)
						{
							if (it->id != g_lastSeenChatLineId)
							{
								g_lastSeenChatLineId = it->id;
								std::lock_guard lk(g_mtx);
								g_quickChatBanner = it->sender.empty() ? it->text : (it->sender + ": " + it->text);
								g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
							}
							break;
						}
					}
				}
			}

			BrawlOnlineCore::QuickChatSetOnCss(onCss);
			if (onCss)
			{
				std::string sentQc;
				(void)BrawlOnlineCore::QuickChatTick(sentQc);
				if (!sentQc.empty())
				{
					std::lock_guard lk(g_mtx);
					g_quickChatBanner = sentQc;
					g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				}
				if (room.inRoom && !g_mockRoomActive)
				{
					// Report both placed coin (ready=false -> "Choosing...") and locked-in ready (ready=true -> "Ready").
					uint8_t coinFid = 0xFF, coinCid = 0;
					const bool hasCoin = ReadLocalCssPick(coinFid, coinCid);
					const uint8_t reportFid = hasCoin ? coinFid : g_rememberedFighterId;
					const uint8_t reportCid = hasCoin ? coinCid : g_rememberedCostumeId;
					BrawlOnlineCore::RoomSetLocalLock(g_roomLocalReady, room.gameNumber, reportFid, reportCid, g_roomRules.stocks);
				}
			}

			// StageSelectScene "S4SS" fallback pump if update hook hasn't ticked yet (no blind hover-submitting!)
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) && g_sssSceneThis == 0)
			{
				if (PumpS4ssSocket())
				{
					g_sssLocksDirty.store(true, std::memory_order_release);
					const auto ss = BrawlOnlineCore::StageSetupCurrent();
					if (ss.decidedStage != 0xFFFF)
						FinishOnlineStageStrike(ss.decidedStage);
				}
			}
		}

		// 1b. Poll BrawlOnlineCore (or harness test injection) for a completed matchmaking OR 2-4P room handover!
		const bool canTakeHandover = (curState == State::Searching || curState == State::LocalCssIdle) && !g_pingCheckActive;
		if (canTakeHandover && Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::MatchHandover ho{};
			bool gotHandover = false;
			bool skipStageStrike = false;
			bool enableCharPick = false;
			bool skipPingCheck = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_hasInjectedTestHandover)
				{
					ho = std::move(g_injectedTestHandover);
					g_hasInjectedTestHandover = false;
					skipStageStrike = g_injectedSkipStageStrike;
					g_injectedSkipStageStrike = false;
					enableCharPick = g_injectedEnableCharPick;
					g_injectedEnableCharPick = false;
					skipPingCheck = g_injectedSkipPingCheck;
					g_injectedSkipPingCheck = false;
					gotHandover = true;
				}
			}
			if (!gotHandover && BrawlOnlineCore::IsAvailable())
				gotHandover = BrawlOnlineCore::TakeCompletedMatch(ho);

			if (gotHandover)
			{
				{
					std::lock_guard lk(g_mtx);
					g_activeMatchId = ho.matchId;
					g_activeGameNumber = 0;
					g_recordedResultForGame = 0;
					g_setWins = {};
					g_lastMatchResult = {};
					g_activeHandover = ho;
					g_hasActiveHandover = true;
					g_pendingBo3NextGame = false;
					g_pendingClearHandoverOnReturn = false;
					g_pendingReenterStageSelectAfterCss = false;
					g_peerDisconnectedLatched = false;
					g_disconnectCountdownFrames = 0;
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_desyncRecoveryCount = 0;
					g_lrasHoldFrames = 0;
					g_lrasLastSimFrame = UINT64_MAX;
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					g_onlineCssTransientError.clear();
				}
				if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RankedOnSessionStart(ho);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingLrasAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_matchCtrlThis.store(0u, std::memory_order_release);

				MatchSetup setup = BuildSetupFromHandover(ho);
				bool enforceTeamColors = false;
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode)
					{
						const auto rmNow = g_mockRoomActive ? g_mockRoomSnapshot
							: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
						enforceTeamColors = (rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                     rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					}
				}
				uint8_t gcMask = 0u;
				const PreMatchOutcome pm = ExchangePreMatchPicks(ho, setup, gcMask, enforceTeamColors,
					enableCharPick, skipPingCheck, skipStageStrike);
				if (pm == PreMatchOutcome::Mismatch)
				{
					if (g_inPracticeQueue.load(std::memory_order_acquire))
						exitPracticeToCss(coreIndex);
					std::lock_guard lk(g_mtx);
					SetTransientCssErrorLocked("Match setup mismatch", 5);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
					return;
				}
				if (pm == PreMatchOutcome::PendingPingCheck)
				{
					if (g_inPracticeQueue.load(std::memory_order_acquire))
						exitPracticeToCss(coreIndex);
					return;
				}
				if (g_inPracticeQueue.load(std::memory_order_acquire))
				{
					const bool needsCharPick = (ho.mode == BrawlOnlineCore::SearchMode::Ranked && enableCharPick);
					const bool needsStrike = !skipStageStrike && (ho.mode == BrawlOnlineCore::SearchMode::Ranked);
					if (needsCharPick)
					{
						exitPracticeToCss(coreIndex);
						StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike);
					}
					else if (needsStrike && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
					{
						if (exitPracticeToCss(coreIndex))
						{
							std::lock_guard lk(g_mtx);
							g_activeSetup = setup;
							g_pendingReenterStageSelectAfterCss = true;
							g_state.store(State::LocalCssIdle, std::memory_order_release);
						}
						else
						{
							StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike);
						}
					}
					else
					{
						exitPracticeToCss(coreIndex);
						StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike);
					}
				}
				else
				{
					StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike);
				}
			}
		}

		// 1c. Bo3 Game 2/3 counterpick: once CSS settles after returning from Game 1/2, re-enter native StageSelectScene!
		{
			bool doReenterStrike = false;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingReenterStageSelectAfterCss && g_hasActiveHandover &&
				    curState == State::LocalCssIdle && g_onCssLive &&
				    g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
				{
					g_pendingReenterStageSelectAfterCss = false;
					ho = g_activeHandover;
					setup = g_activeSetup;
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
					doReenterStrike = true;
				}
			}
			if (doReenterStrike)
			{
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
				cemuLog_log(LogType::Force, "[Smash4Online] Bo3 advancing -> re-entering native StageSelectScene for next game (matchId={})", ho.matchId);
				EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, false);
			}
		}

		// 1d. In-Match LRAS (L+R+A+START held 15f) & Peer Disconnect 90f Banner -> clean abort to CSS
		if (curState == State::InMatchRollback && !g_abortingToCss.load(std::memory_order_acquire))
		{
			bool startNet = false;
			std::array<bool, 4> activeHuman{};
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
				for (int s = 0; s < 4; ++s)
					activeHuman[s] = g_activeSetup.players[s].active && !g_activeSetup.players[s].isCpu;
			}

			bool fireAbort = g_pendingLrasAbort.exchange(false, std::memory_order_acq_rel);
			const char* abortReason = fireAbort ? "harness LRAS" : nullptr;

			if (!fireAbort && !Rollback::IsResimulating())
			{
				const uint64_t simF = Rollback::GetSimFrame();
				bool lrasHeldNow = false;
				if (startNet)
				{
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					constexpr uint16_t kGcLrasMask = GameCube::BTN_L | GameCube::BTN_R | GameCube::BTN_A | GameCube::BTN_START;
					for (int s = 0; s < 4; ++s)
					{
						if (!activeHuman[s])
							continue;
						if ((gcMaskNow & (1u << s)) != 0u)
						{
							GameCube::PadStatus gc{};
							if (Rollback::TryGetRollbackGCInput(s, gc) && (gc.buttons & kGcLrasMask) == kGcLrasMask)
							{
								lrasHeldNow = true;
								break;
							}
						}
						else
						{
							Rollback::PadInput p{};
							if (Rollback::TryGetRollbackInput(s, p) && (p.buttons & kBtnLrasMask) == kBtnLrasMask)
							{
								lrasHeldNow = true;
								break;
							}
						}
					}
				}
				else
				{
					lrasHeldNow = (g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed) & kBtnLrasMask) == kBtnLrasMask ||
					              (g_lastInMatchVpadHold.load(std::memory_order_relaxed) & kBtnLrasMask) == kBtnLrasMask;
				}
				std::lock_guard lk(g_mtx);
				if (startNet && !g_activeSetup.pauseEnabled && !lrasHeldNow)
				{
					const int ls = std::clamp(g_activeHandover.localSlot, 0, 3);
					bool plusNow = false;
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					if ((gcMaskNow & (1u << ls)) != 0u)
					{
						GameCube::PadStatus gc{};
						plusNow = Rollback::TryGetRollbackGCInput(ls, gc) && (gc.buttons & GameCube::BTN_START) != 0u;
					}
					else
					{
						Rollback::PadInput p{};
						plusNow = Rollback::TryGetRollbackInput(ls, p) && (p.buttons & 0x0008u) != 0u;
					}
					if (plusNow && !g_prevLocalNetPlus)
						g_pauseQuitHintFrames.store(180, std::memory_order_release);
					g_prevLocalNetPlus = plusNow;
				}
				else if (lrasHeldNow)
				{
					g_prevLocalNetPlus = true;
				}
				if (!startNet || simF != g_lrasLastSimFrame)
				{
					g_lrasLastSimFrame = simF;
					if (lrasHeldNow)
						++g_lrasHoldFrames;
					else
						g_lrasHoldFrames = 0;
					if (g_lrasHoldFrames >= 15)
					{
						fireAbort = true;
						abortReason = "L+R+A+START held 15 frames";
					}
				}
			}

			bool isDesyncAbort = false;
			if (!fireAbort && startNet)
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				const bool testDesync = g_testDesyncTrigger.exchange(false, std::memory_order_acq_rel);
				const bool desyncNow = (netHud.desyncs > 0) || testDesync;
				{
					std::lock_guard lk(g_mtx);
					if (desyncNow && !g_desyncDetectedInGame)
					{
						g_desyncDetectedInGame = true;
						g_desyncCountdownFrames = 90;
						++g_desyncRecoveryCount;
						cemuLog_log(LogType::Force, "[Smash4Online] In-game desync detected (netDesyncs={}, test={}, recoveryCount={}) — displaying banner for 90 frames",
							static_cast<unsigned long long>(netHud.desyncs), testDesync ? 1 : 0, g_desyncRecoveryCount);
					}
					if (g_desyncDetectedInGame)
					{
						if (g_desyncCountdownFrames > 0)
							--g_desyncCountdownFrames;
						if (g_desyncCountdownFrames <= 0)
						{
							fireAbort = true;
							isDesyncAbort = true;
							abortReason = "in-game desync detected (90f banner elapsed)";
						}
					}
				}
				if (!fireAbort)
				{
					const bool disc = netHud.peerDisconnected || (netHud.stallMs > 5000);
					std::lock_guard lk(g_mtx);
					if (disc && !g_peerDisconnectedLatched)
					{
						g_peerDisconnectedLatched = true;
						g_disconnectCountdownFrames = 90;
						cemuLog_log(LogType::Force, "[Smash4Online] Opponent disconnected (peerDisc={}, stallMs={}) — displaying banner for 90 frames",
							netHud.peerDisconnected ? 1 : 0, netHud.stallMs);
					}
					if (g_peerDisconnectedLatched)
					{
						if (g_disconnectCountdownFrames > 0)
							--g_disconnectCountdownFrames;
						if (g_disconnectCountdownFrames <= 0)
						{
							fireAbort = true;
							abortReason = "opponent disconnect timeout (90f banner elapsed)";
						}
					}
				}
			}

			if (fireAbort)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Clean match abort triggered ({}) — setting MeleePause abort flags & returning to CSS",
					abortReason ? abortReason : "abort");
				g_abortingToCss.store(true, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_loggedLrasFadeAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				if (bc >= 0x10000000u)
					ApplyMeleeAbortFlags(bc);
				bool replayStage = false;
				uint16_t curStageId = 1u;
				bool rankedNow = false;
				uint32_t gameNumNow = 1u;
				uint32_t recCount = 0u;
				{
					std::lock_guard lk(g_mtx);
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					curStageId = g_activeSetup.stageId;
					rankedNow = g_activeSetup.rankedMode;
					gameNumNow = std::max<uint32_t>(1u, g_activeGameNumber);
					recCount = g_desyncRecoveryCount;
					replayStage = isDesyncAbort && (rankedNow || g_inRoomSessionMode) && (recCount < 3u);
					if (replayStage)
					{
						g_pendingBo3NextGame = true;
						g_pendingClearHandoverOnReturn = false;
					}
					else
					{
						g_pendingBo3NextGame = false;
						g_pendingClearHandoverOnReturn = true;
					}
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + 300;
				}
				if (isDesyncAbort && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (replayStage)
					{
						BrawlOnlineCore::StageSetupOnGameDesyncRestart(curStageId);
					}
					else if (rankedNow)
					{
						BrawlOnlineCore::ReportedGameResult rep{};
						rep.end = 3u;
						rep.game = gameNumNow;
						rep.stageId = curStageId;
						rep.frames = static_cast<uint32_t>(Rollback::GetSimFrame());
						rep.cancelled = (recCount >= 3u);
						BrawlOnlineCore::RankedOnGameResult(rep);
					}
				}
			}
		}

		// Safety fallback: if LRAS/disconnect abort hasn't reached CSS within 300 frames, force scene replace!
		if (curState == State::ReturningToCss && g_abortingToCss.load(std::memory_order_acquire))
		{
			bool forceReplace = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_abortReturnDeadlineFrame > 0 && bootFrame >= g_abortReturnDeadlineFrame)
				{
					g_abortReturnDeadlineFrame = 0;
					forceReplace = true;
				}
			}
			if (forceReplace)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Abort return fallback: forcing scene replace to MeleeLocalSequenceScene");
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			}
		}

		// 2. Automated self-test driver (CEMU_SMASH4_GP_TEST=1):
		//    Game 1 -> BaseSnapshot restore -> LaunchMelee -> OnSimStart -> 60f hash ->
		//    Game 2 (Salty Runback) -> BaseSnapshot restore -> identical MatchSetup -> 60f hash == Game 1 hash!
		if (g_selfTest.enabled)
		{
			if (g_selfTest.stage == 0 && g_state.load(std::memory_order_relaxed) == State::LocalCssIdle && Rollback::HasBaseSnapshot())
			{
				g_selfTest.stage = 1;
				cemuLog_log(LogType::Force, "[Smash4OnlineTest] Stage 1: Launching Game 1 via BaseSnapshot restore + LaunchMelee");
				RequestMatchLaunch(BuildSelfTestSetup());
			}
			else if (g_selfTest.stage == 2 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game1HashAt60 = Rollback::GetCurrentMatchRamHash();
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 reached simFrame={} (liveFrame={}) RAM hash=0x{:016x} — triggering Salty Runback (Game 2)",
						simF, liveFrame, g_selfTest.game1HashAt60);
					g_selfTest.stage = 3;
					RequestMatchLaunch(BuildSelfTestSetup());
				}
			}
			else if (g_selfTest.stage == 4 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game2HashAt60 = Rollback::GetCurrentMatchRamHash();
					const bool exactMatch = (g_selfTest.game1HashAt60 == g_selfTest.game2HashAt60);
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] COMPLETE: Game 1 hash=0x{:016x} vs Game 2 hash=0x{:016x} -> {}!",
						g_selfTest.game1HashAt60, g_selfTest.game2HashAt60,
						exactMatch ? "BIT-EXACT MATCH (0 DRIFT ACROSS SALTY RUNBACK)" : "MISMATCH");
					g_selfTest.stage = 5;
					Rollback::DisengageGameplayMatchRollback();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
					{
						cemuLog_waitForFlush();
						std::_Exit(exactMatch ? 0 : 1);
					}
				}
			}
		}

		// 3. Process pending Match Launch (or Salty Runback) via atomic BaseSnapshot restore!
		bool doLaunch = false;
		MatchSetup nextSetup{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingLaunch)
			{
				g_pendingLaunch = false;
				nextSetup = g_queuedSetup;
				doLaunch = true;
			}
			else if (g_pendingSaltyRunback)
			{
				g_pendingSaltyRunback = false;
				g_activeSetup.matchSeed += 0x9E3779B97F4A7C15ULL;
				nextSetup = g_activeSetup;
				doLaunch = true;
			}
		}
		if (doLaunch)
		{
			if (Rollback::RestoreBaseSnapshot(coreIndex))
			{
				{
					std::lock_guard lk(g_mtx);
					if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
						g_seqSceneThis = g_baseSnapshotSeqSceneThis;
					if (g_baseSnapshotSceneMgrThis >= 0x10000000u)
						g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
					g_cssSceneThis = g_baseSnapshotCssSceneThis;
					g_panelNothingCtrWidgets.fill(0u);
					g_panelNothingCtrCount = 0u;
					g_panelWinWidgets.fill(0u);
					g_panelWinCount = 0u;
					g_panelNametagObj.fill(0u);
					g_panelLumenDoc = 0u;
					g_activeSetup = nextSetup;
					g_activeMatchSeedAtomic.store(nextSetup.matchSeed, std::memory_order_release);
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_pendingOnSimStartEngage = false;
					g_unpausedTickCount = 0;
					g_pendingReturnToCss = false;
				}
				g_btn08Widget.store(0u, std::memory_order_release);
				g_inNativeRuleFlow.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_pendingForceLaunchGuest.store(true, std::memory_order_release);
				g_state.store(State::LaunchingMatch, std::memory_order_release);
				if (g_selfTest.enabled)
				{
					const uint64_t prThr = coreinit::Rollback_HashThreads();
					if (g_selfTest.stage == 1)
						g_selfTest.game1ThrPostRestore = prThr;
					else if (g_selfTest.stage == 3)
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Post-RestoreBaseSnapshot: thr=0x{:016x} (g1=0x{:016x}) {}",
							prThr, g_selfTest.game1ThrPostRestore, prThr == g_selfTest.game1ThrPostRestore ? "EXACT" : "DIFF!");
				}
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot restored — armed guest LaunchMelee transition (stage={}, seed=0x{:016x})",
					nextSetup.stageId, nextSetup.matchSeed);
			}
			return;
		}

		// 4. Process BattleScene::OnSimStart -> Engage Frame-0 Gameplay Rollback!
		bool doEngage = false;
		bool startNet = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingOnSimStartEngage)
			{
				g_pendingOnSimStartEngage = false;
				doEngage = true;
				startNet = g_activeSetup.startNetSession;
			}
		}
		if (doEngage)
		{
			if (Rollback::EngageGameplayMatchRollback(coreIndex, startNet))
			{
				g_state.store(State::InMatchRollback, std::memory_order_release);
				if (g_selfTest.enabled)
				{
					const uint64_t h0 = Rollback::GetCurrentMatchRamHash();
					const uint64_t th0 = coreinit::Rollback_HashThreads();
					const uint64_t vc0 = Rollback::GetVirtualCycles();
					if (g_selfTest.stage == 1)
					{
						g_selfTest.stage = 2;
						g_selfTest.game1HashAt0 = h0;
						g_selfTest.game1ThrAt0 = th0;
						g_selfTest.game1VcycAt0 = vc0;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 OnSimStart: ram=0x{:016x} thr=0x{:016x} vcyc={}",
							h0, th0, vc0);
					}
					else if (g_selfTest.stage == 3)
					{
						g_selfTest.stage = 4;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 OnSimStart: ram=0x{:016x} (g1=0x{:016x}) thr=0x{:016x} (g1=0x{:016x}) vcyc={} (g1={}) {}",
							h0, g_selfTest.game1HashAt0, th0, g_selfTest.game1ThrAt0, vc0, g_selfTest.game1VcycAt0,
							(h0 == g_selfTest.game1HashAt0 && th0 == g_selfTest.game1ThrAt0 && vc0 == g_selfTest.game1VcycAt0) ? "EXACT" : "DIFF!");
					}
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback ENGAGED (net={}, liveFrame={})",
					startNet ? 1 : 0, ReadBE32(kVaLiveMatchFrame));
				if (startNet && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					std::string mid;
					uint32_t gnum = 1;
					MatchSetup curSetup{};
					{
						std::lock_guard lk(g_mtx);
						mid = g_activeMatchId.empty() ? "smash4-match" : g_activeMatchId;
						gnum = ++g_activeGameNumber;
						curSetup = g_activeSetup;
					}
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					picojson::object info;
					info["matchId"] = picojson::value(mid);
					info["game"] = picojson::value(static_cast<double>(gnum));
					info["stageId"] = picojson::value(static_cast<double>(curSetup.stageId));
					info["stockCount"] = picojson::value(static_cast<double>(curSetup.stockCount));
					info["timeMinutes"] = picojson::value(static_cast<double>(curSetup.timeMinutes));
					BrawlOnlineCore::ReplaySessionMeta rmeta{};
					rmeta.matchId = mid;
					rmeta.gameNumber = gnum;
					rmeta.infoJson = picojson::value(info).serialize();
					rmeta.setupJson = SerializeMatchSetupJson(curSetup, gcMaskNow);
					rmeta.listed = true;
					if (!BrawlOnlineCore::ReplayBeginGame(rmeta))
						BrawlOnlineCore::SpectateBeginGame(mid, gnum, true);
				}
			}
			return;
		}

		// 5. Process clean Return-to-CSS disengage!
		bool doReturn = false;
		bool bo3NextGame = false;
		bool clearHandover = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingReturnToCss)
			{
				g_pendingReturnToCss = false;
				doReturn = true;
				bo3NextGame = g_pendingBo3NextGame && (!g_abortingToCss.load(std::memory_order_relaxed) || g_desyncDetectedInGame);
				clearHandover = g_pendingClearHandoverOnReturn || (g_abortingToCss.load(std::memory_order_relaxed) && !bo3NextGame);
				g_pendingBo3NextGame = false;
				g_pendingClearHandoverOnReturn = false;
			}
		}
		if (doReturn)
		{
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				picojson::object endObj;
				endObj["aborted"] = picojson::value(g_abortingToCss.load(std::memory_order_relaxed));
				endObj["lastFrame"] = picojson::value(static_cast<double>(lastF));
				BrawlOnlineCore::ReplayEndGame(picojson::value(endObj).serialize(), lastF);
				BrawlOnlineCore::SpectateEndGame();
				if (!bo3NextGame)
					BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			const auto netMetricsRet = Rollback::GetNetHudMetrics();
			{
				std::lock_guard lk(g_mtx);
				g_roomLocalReady = false;
				if (g_peerDisconnectedLatched && !g_inRoomSessionMode)
				{
					const std::string oppName = !g_directOpponentName.empty() ? g_directOpponentName
						: (!g_rankedOpponentName.empty() ? g_rankedOpponentName
						: (!netMetricsRet.remoteName.empty() ? netMetricsRet.remoteName : "Opponent"));
					SetTransientCssErrorLocked(oppName + " quit", 5);
				}
				if (bo3NextGame)
				{
					g_pendingReenterStageSelectAfterCss = true;
				}
				else if (clearHandover)
				{
					g_hasActiveHandover = false;
					g_activeHandover = {};
					g_pendingReenterStageSelectAfterCss = false;
				}
			}
			if (!bo3NextGame && clearHandover && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::StageSetupEnd();
			Rollback::DisengageGameplayMatchRollback();
			g_state.store(State::ReturningToCss, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay Rollback DISENGAGED — returning to CSS (bo3Next={}, clearHo={})",
				bo3NextGame ? 1 : 0, clearHandover ? 1 : 0);
		}
	}

	void Shutdown()
	{
		FlushPendingSavedPick();
		CloseS4ssSocket();
		CloseS4pgSocket();
		CloseS4cpSocket();
		RestoreOfflineRulesIfSaved();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_awaitingPracticeLaunch.store(false, std::memory_order_release);
		g_inPracticeQueue.store(false, std::memory_order_release);
		g_practiceFighterActivated.store(false, std::memory_order_release);
		g_pendingExitPracticeToCss.store(false, std::memory_order_release);
		g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_nativePopupOpen.store(false, std::memory_order_release);
		g_pendingCloseNativePopup.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		if (g_coreInited)
		{
			BrawlOnlineCore::Shutdown();
			g_coreInited = false;
		}
		g_enabled.store(false, std::memory_order_release);
		g_eligible.store(false, std::memory_order_release);
		g_state.store(State::Disabled, std::memory_order_release);
	}

} // namespace Smash4Online
