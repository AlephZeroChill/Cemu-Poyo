#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	int RoomSlotToPanelIdx(const BrawlOnlineCore::RoomSnapshot&, int roomSlot) noexcept
	{
		return (roomSlot >= 0 && roomSlot < 4) ? roomSlot : -1;
	}

	int PanelIdxToRoomSlot(const BrawlOnlineCore::RoomSnapshot&, int panelIdx) noexcept
	{
		return (panelIdx >= 0 && panelIdx < 4) ? panelIdx : -1;
	}

	std::string BuildPanelDisplayName(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady)
	{
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
			return "OPEN";
		const auto& sl = rm.slots[rslot];
		if (!sl.occupied)
			return sl.open ? "OPEN" : "CLOSED";
		std::string baseName;
		if (!sl.name.empty())
			baseName = sl.name.substr(0, 10);
		else if (rslot == rm.localSlot)
		{
			const auto acc = (BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetAccountInfo() : BrawlOnlineCore::AccountInfo{};
			if (acc.loggedIn && !acc.displayName.empty())
				baseName = acc.displayName.substr(0, 10);
		}
		if (baseName.empty())
			baseName = "Player " + std::to_string(rslot + 1);
		if (sl.sittingOut)
			return baseName + " (SIT OUT)";
		if (sl.watching)
			return baseName + " (WATCH)";
		const bool isRdy = (rslot == rm.localSlot) ? localReady : sl.ready;
		if (isRdy)
			return baseName + " [RDY]";
		if (sl.host)
			return baseName + " \xE2\x98\x85";
		return baseName;
	}

	std::string BuildPanelStatusText(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady, bool localCoinPlaced)
	{
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
			return "OPEN";
		const auto& sl = rm.slots[rslot];
		if (!sl.occupied)
			return sl.open ? "OPEN" : "CLOSED";
		if (sl.sittingOut)
			return "SIT OUT";
		if (sl.watching)
			return "WATCHING";
		if (sl.inGame)
			return "BRAWLING...";
		if (rslot == rm.localSlot)
			return localReady ? "READY" : (localCoinPlaced ? "CHOOSING..." : "PICK FIGHTER");
		return sl.ready ? "READY" : "CHOOSING...";
	}


	std::string BuildNonRoomPanelDisplayName(int panelIdx)
	{
		if (panelIdx == 0)
		{
			std::string tag;
			{
				std::lock_guard lk(g_mtx);
				tag = g_rememberedNameTag;
			}
			if (!tag.empty())
				return tag;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				if (acc.loggedIn && !acc.displayName.empty())
					return acc.displayName;
			}
			return "Player 1";
		}
		if (panelIdx == 1)
		{
			std::lock_guard lk(g_mtx);
			if (g_inTwosPartyMode)
				return "A: Enter Code";
			if (g_charPickActive && !g_charPickPeerName.empty())
				return g_charPickPeerName;
			if (g_directPeerConnected && !g_directOpponentName.empty())
				return g_directOpponentName;
			if (!g_rankedOpponentName.empty())
				return g_rankedOpponentName;
			return {};
		}
		return {};
	}

	void EnsurePersistedPickLoaded(const std::string& uid)
	{
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_loadedPickAttempted && g_loadedPickUid == uid)
				return;
			g_loadedPickAttempted = true;
			g_loadedPickUid = uid;
			onlineDir = g_onlineDir;
		}
		if (onlineDir.empty())
			return;
		Smash4Persistence::SavedCssPick saved{};
		if (Smash4Persistence::LoadCssPick(onlineDir, uid, saved) && saved.fighterId != 0xFFu)
		{
			const uint8_t cid = saved.costumeId % CostumeCountForFighter(saved.fighterId);
			std::lock_guard lk(g_mtx);
			g_hasRememberedPick = true;
			g_rememberedFighterId = saved.fighterId;
			g_rememberedCostumeId = cid;
			g_lastSavedPickFid = saved.fighterId;
			g_lastSavedPickCid = cid;
			g_lastSavedPickUid = uid;
			cemuLog_log(LogType::Force, "[Smash4Online] Loaded persisted CSS pick (uid='{}', fighter={}, costume={})",
				uid, static_cast<unsigned>(saved.fighterId), static_cast<unsigned>(cid));
		}
		if (!BrawlOnlineCore::IsAvailable())
		{
			auto codes = Smash4Persistence::LoadDirectCodes(onlineDir, uid);
			if (!codes.empty())
			{
				std::lock_guard lk(g_mtx);
				g_recentCodes = std::move(codes);
			}
		}
	}

	void FlushPendingSavedPick()
	{
		bool doSave = false;
		uint8_t fid = 0xFFu;
		uint8_t cid = 0u;
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingSavePick && g_pendingSavePickFid != 0xFFu && !g_onlineDir.empty())
			{
				doSave = true;
				fid = g_pendingSavePickFid;
				cid = g_pendingSavePickCid;
				onlineDir = g_onlineDir;
				g_pendingSavePick = false;
			}
		}
		if (!doSave)
			return;
		std::string uid;
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			uid = BrawlOnlineCore::GetAccountInfo().uid;
		{
			std::lock_guard lk(g_mtx);
			if (fid == g_lastSavedPickFid && cid == g_lastSavedPickCid && uid == g_lastSavedPickUid)
				return;
			g_lastSavedPickFid = fid;
			g_lastSavedPickCid = cid;
			g_lastSavedPickUid = uid;
		}
		Smash4Persistence::SavedCssPick pick{};
		pick.fighterId = fid;
		pick.costumeId = cid;
		(void)Smash4Persistence::SaveCssPick(onlineDir, uid, pick);
	}


	void SetTransientCssErrorLocked(const std::string& msg, int seconds)
	{
		g_onlineCssTransientError = msg;
		g_onlineCssErrorUntil = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		g_cssMsbtRefreshPending = true;
	}

	void PushRecentCodeLocked(const std::string& code)
	{
		if (code.empty())
			return;
		g_recentCodes.erase(std::remove(g_recentCodes.begin(), g_recentCodes.end(), code), g_recentCodes.end());
		g_recentCodes.insert(g_recentCodes.begin(), code);
		if (g_recentCodes.size() > 8)
			g_recentCodes.resize(8);
		g_recentCodeIdx = 0;
	}

	// Write locked BrawlOnline competitive rules into appState (0x10488240).
	// Note: Do NOT overwrite slot 0 in 0x1048BDCC directly before Smash 4 binds VPAD 0 —
	// P1 joins cleanly via Smash 4's native controller join so it gets a real red P1 panel & hand cursor!
	void SaveOfflineRulesIfNeeded() noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_savedOfflineRules.saved)
			return;
		if (!memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u) ||
		    !memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u) ||
		    !memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
			return;
		std::memcpy(g_savedOfflineRules.live.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff), 0x18u);
		std::memcpy(g_savedOfflineRules.backup.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff), 0x18u);
		std::memcpy(g_savedOfflineRules.items.data(), memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u), 0x10u);
		g_savedOfflineRules.globalMode = ReadBE32(kVaGlobalModeId);
		g_savedOfflineRules.saved = true;
	}

	void RestoreOfflineRulesIfSaved() noexcept
	{
		std::lock_guard lk(g_mtx);
		if (!g_savedOfflineRules.saved)
			return;
		if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u))
			std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff), g_savedOfflineRules.live.data(), 0x18u);
		if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u))
			std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff), g_savedOfflineRules.backup.data(), 0x18u);
		if (memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
			std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u), g_savedOfflineRules.items.data(), 0x10u);
		WriteBE32(kVaGlobalModeId, g_savedOfflineRules.globalMode);
		g_savedOfflineRules.saved = false;
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Restored saved offline rules on Online CSS exit");
	}

	void ApplyOnlineCssRulesAndAutoJoin(bool clearRemoteSlots) noexcept
	{
		bool saveNow = false;
		{
			std::lock_guard lk(g_mtx);
			saveNow = g_onlineCssSession;
		}
		if (saveNow)
			SaveOfflineRulesIfNeeded();
		RoomRulesConfig rules{};
		bool isRoom = false;
		{
			std::lock_guard lk(g_mtx);
			rules = g_roomRules;
			isRoom = g_inRoomSessionMode;
		}
		const uint8_t style = isRoom ? rules.style : 1u;
		const uint8_t stocks = isRoom ? rules.stocks : 2u;
		const uint8_t mins = isRoom ? rules.timeMinutes : 6u;
		const uint8_t dmgRatio = isRoom ? rules.damageRatio : 10u;
		const bool teamAtk = isRoom ? rules.teamAttack : true;
		const bool pauseNorm = isRoom ? rules.pauseNormal : false;
		const bool scoreDisp = isRoom ? rules.scoreDisplay : false;
		const bool dmgGauge = isRoom ? rules.damageGauge : true;
		const uint8_t itemFreq = isRoom ? rules.itemFrequency : 0u;

		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, style);
			WriteU8(r + 0x01u, mins);
			WriteU8(r + 0x02u, stocks);
			WriteU8(r + 0x03u, 0u); // Custom Fighters Off
			WriteU8(r + 0x04u, dmgRatio);
			WriteU8(r + 0x05u, 0u); // Stage choice: Choose
			WriteU8(r + 0x06u, 0u); // Handicap Off
			WriteU8(r + 0x0Au, mins);
			WriteU8(r + 0x0Bu, teamAtk ? 1u : 0u);
			WriteU8(r + 0x0Cu, pauseNorm ? 1u : 0u);
			WriteU8(r + 0x0Du, scoreDisp ? 1u : 0u);
			WriteU8(r + 0x0Fu, dmgGauge ? 1u : 0u);
			WriteU8(r + 0x10u, 0xFFu); // SD penalty -1
		}
		// Items (cleared when Off)
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		if (itemFreq == 0u)
		{
			WriteBE32(kVaAppState + 0xE8u, 0u);
			WriteBE32(kVaAppState + 0xECu, 0u);
			WriteBE32(kVaAppState + 0xF0u, 0u);
		}
		WriteBE32(kVaGlobalModeId, 0x01u);
		WriteCssRuleBlock(!isRoom, false, stocks, mins, teamAtk, pauseNorm, style, dmgRatio, scoreDisp, dmgGauge);

		if (clearRemoteSlots)
		{
			// Ensure P2..P4 start empty (no offline CPUs)
			for (uint32_t slot = 1; slot < 8; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				WriteU8(sb + 0x18u + 0x02u, 0xFFu);
				WriteU8(sb + 0x18u + 0x04u, 0u);
				WriteU8(sb + 0x18u + 0x06u, 1u); // Empty
				WriteU8(sb + 0x18u + 0x07u, 0xFFu);
				WriteU8(sb + 0x18u + 0x08u, 0u);
			}
		}
	}

	// Sync native Smash 4 MSBT labels used by ui/lumen/chara, ui/lumen/chara_base, and ui/lumen/chara_ready
	// so the in-game CSS header, buttons, empty slots, and banner reflect live BrawlOnline state natively!
	void UpdateOnlineCssMsbtOverrides()
	{
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool locked = false;
		bool roomReady = false;
		RoomRulesConfig rules{};
		std::string transientErr;
		bool hasOptTeams = false;
		BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
		bool hasOptVis = false;
		BrawlOnlineCore::RoomVisibility optVis = BrawlOnlineCore::RoomVisibility::Public;
		{
			std::lock_guard lk(g_mtx);
			if (!g_onlineCssSession)
				return;
			sm = g_activeSearchMode;
			inRoom = g_inRoomSessionMode;
			locked = g_onlineCssLock;
			roomReady = g_roomLocalReady;
			rules = g_roomRules;
			hasOptTeams = g_roomOptHasTeams;
			optTeams = g_roomOptTeamsMode;
			hasOptVis = g_roomOptHasVis;
			optVis = g_roomOptVisibility;
			if (!g_onlineCssTransientError.empty() && std::chrono::steady_clock::now() < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
		}

		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
			const auto activeVis = (rm.inRoom && !hasOptVis) ? rm.visibility : (hasOptVis ? optVis : rm.visibility);
			const char* tmStr = "FFA";
			switch (activeTeams)
			{
			case BrawlOnlineCore::RoomTeamsMode::Ffa:           tmStr = "FFA"; break;
			case BrawlOnlineCore::RoomTeamsMode::Teams:         tmStr = "Teams"; break;
			case BrawlOnlineCore::RoomTeamsMode::RainbowTeams:  tmStr = "Rainbow"; break;
			case BrawlOnlineCore::RoomTeamsMode::RandomTeams:   tmStr = "Random"; break;
			case BrawlOnlineCore::RoomTeamsMode::RainbowRandom: tmStr = "R.Random"; break;
			}
			const char* visStr = "Public";
			switch (activeVis)
			{
			case BrawlOnlineCore::RoomVisibility::Public:  visStr = "Public"; break;
			case BrawlOnlineCore::RoomVisibility::Friends: visStr = "Friends"; break;
			case BrawlOnlineCore::RoomVisibility::Invite:  visStr = "Invite"; break;
			case BrawlOnlineCore::RoomVisibility::Private: visStr = "Private"; break;
			}
			std::string roomRuleTitle = "Room Setup";
			const bool hideCode = rm.inviteOnly || activeVis == BrawlOnlineCore::RoomVisibility::Invite;
			if (rm.inRoom)
				roomRuleTitle = (!hideCode && !rm.code.empty()) ? ("Room " + rm.code) : "Room (Invite)";
			else if (rm.joining)
				roomRuleTitle = "Joining...";

			const std::string subLabel = !transientErr.empty()
				? transientErr
				: (roomReady ? "READY - B/Z TO CANCEL" : "PRESS START TO READY");

			// Verified live CSS Lumen bindings (re-queried every frame at 0x02892064!):
			// - MmelChara_36 / 38 -> btn_02 (left red pill: FFA/Teams/Rainbow/Random)
			// - MmelRule_3        -> btn_08 line 1 (top-right: Room Code / Invite)
			// - MmelChara_9       -> btn_08 line 2 (top-right bold: Public/Friends/Invite/Private)
			// - MmelChara_46      -> empty panel bottom pill ("Open Slot")
			// - MmelChara_57/176  -> empty panel controller & GamePad sub-label
			SetMsbtOverride("MmelChara_36", tmStr);
			SetMsbtOverride("MmelChara_37", tmStr);
			SetMsbtOverride("MmelChara_38", tmStr);
			SetMsbtOverride("MmelRule_3", roomRuleTitle);
			SetMsbtOverride("MmelChara_9", visStr);
			SetMsbtOverride("MmelChara_10", visStr);
			SetMsbtOverride("MmelChara_46", "Open Slot");
			SetMsbtOverride("MmelChara_57", subLabel);
			SetMsbtOverride("MmelChara_176", subLabel);
		}
		else
		{
			bool inTwos = false;
			bool directConn = false;
			std::string directOpp;
			bool cpActive = false;
			bool cpMyLock = false;
			int cpWinSlot = -1;
			uint8_t cpPeerFid = 0xFF;
			std::string cpPeerName;
			int cpSecs = 0;
			{
				std::lock_guard lk(g_mtx);
				inTwos = g_inTwosPartyMode;
				directConn = g_directPeerConnected;
				directOpp = g_directOpponentName;
				cpActive = g_charPickActive;
				cpMyLock = g_charPickMyLocked;
				cpWinSlot = g_charPickWinnerSlot;
				cpPeerFid = g_charPickPeerFighter;
				cpPeerName = g_charPickPeerName;
				if (cpActive)
				{
					const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
						g_charPickDeadline - std::chrono::steady_clock::now()).count();
					cpSecs = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				}
			}
			const char* modeTitle = inTwos ? "2v2 Queue"
				: ((sm == BrawlOnlineCore::SearchMode::Ranked) ? "Ranked 1v1"
				: ((sm == BrawlOnlineCore::SearchMode::Direct) ? "Direct 1v1" : "Unranked 1v1"));
			char ruleBuf[48]{};
			std::snprintf(ruleBuf, sizeof(ruleBuf), "%u Stock \xC2\xB7 %u:00",
				static_cast<unsigned>(rules.stocks), static_cast<unsigned>(rules.timeMinutes));

			std::string btn08Line1 = ruleBuf;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				if (sm == BrawlOnlineCore::SearchMode::Ranked)
				{
					const auto rk = BrawlOnlineCore::GetRankedRankInfo();
					const float rating = (rk.state == 2u && rk.rating > 0.0f) ? rk.rating : acc.rankedRating;
					if (rating > 0.0f)
					{
						char ebuf[48]{};
						if (rk.state == 2u && rk.hasChange)
						{
							const int chg = static_cast<int>(rk.change >= 0.0f ? rk.change + 0.5f : rk.change - 0.5f);
							std::snprintf(ebuf, sizeof(ebuf), "ELO %d (%+d)", static_cast<int>(rating + 0.5f), chg);
						}
						else
						{
							std::snprintf(ebuf, sizeof(ebuf), "ELO %d", static_cast<int>(rating + 0.5f));
						}
						btn08Line1 = ebuf;
					}
					else
					{
						btn08Line1 = "ELO ????";
					}
				}
				else if (acc.loggedIn && !acc.connectCode.empty())
				{
					btn08Line1 = "Code: " + acc.connectCode;
				}
			}

			std::string btn08Line2;
			std::string bannerTxt;
			if (!transientErr.empty())
			{
				bannerTxt = transientErr;
				btn08Line2 = transientErr;
			}
			else if (cpActive)
			{
				const int mySlot = g_charPickHandover.localSlot;
				char cbuf[128]{};
				if (cpMyLock)
					std::snprintf(cbuf, sizeof(cbuf), "LOCKED - Waiting on %s (%ds)", cpPeerName.empty() ? "opponent" : cpPeerName.c_str(), cpSecs);
				else if (cpWinSlot >= 0 && cpWinSlot != mySlot && cpPeerFid == 0xFF)
					std::snprintf(cbuf, sizeof(cbuf), "Waiting for %s to pick (%ds)", cpPeerName.empty() ? "winner" : cpPeerName.c_str(), cpSecs);
				else if (cpWinSlot >= 0 && cpWinSlot != mySlot && cpPeerFid != 0xFF)
					std::snprintf(cbuf, sizeof(cbuf), "Your turn: %s picked - START (%ds)", cpPeerName.empty() ? "winner" : cpPeerName.c_str(), cpSecs);
				else
					std::snprintf(cbuf, sizeof(cbuf), "Opponent: %s - Press START (%ds)", cpPeerName.empty() ? "opponent" : cpPeerName.c_str(), cpSecs);
				bannerTxt = cbuf;
				btn08Line2 = "Pick Fighter (" + std::to_string(cpSecs) + "s)";
			}
			else if (locked)
			{
				std::chrono::steady_clock::time_point startedAt{};
				{
					std::lock_guard lk(g_mtx);
					startedAt = g_searchStartedAt;
				}
				const uint32_t sec = (startedAt.time_since_epoch().count() > 0)
					? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startedAt).count())
					: 0u;
				char sbuf[80]{};
				std::snprintf(sbuf, sizeof(sbuf), "SEARCHING... (%u:%02u)  B/Z: CANCEL", sec / 60u, sec % 60u);
				bannerTxt = sbuf;
				char s2buf[48]{};
				std::snprintf(s2buf, sizeof(s2buf), "Searching %u:%02u", sec / 60u, sec % 60u);
				btn08Line2 = s2buf;
			}
			else if (inTwos)
			{
				bannerTxt = "A ON P2: PARTNER CODE | START: QUEUE";
				btn08Line2 = "Press START";
			}
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
			{
				bannerTxt = directConn ? ("PLAYING: " + directOpp + " - START") : "PRESS START FOR CODE";
				btn08Line2 = directConn ? directOpp : "Direct Ready";
			}
			else
			{
				bannerTxt = "PRESS START TO SEARCH";
				btn08Line2 = "Press START";
			}
			SetMsbtOverride("MmelChara_9", btn08Line2);
			SetMsbtOverride("MmelChara_10", btn08Line2);
			SetMsbtOverride("MmelRule_3", btn08Line1);
			SetMsbtOverride("MmelRule_2", ruleBuf);
			SetMsbtOverride("MmelChara_4", ruleBuf);
			SetMsbtOverride("MmelChara_5", ruleBuf);
			SetMsbtOverride("MmelChara_36", modeTitle);
			SetMsbtOverride("MmelChara_37", modeTitle);
			SetMsbtOverride("MmelChara_38", modeTitle);
			SetMsbtOverride("MmelChara_46", inTwos ? "A: Enter Code" : (locked ? "Searching..." : (cpActive && !cpPeerName.empty() ? cpPeerName : (directConn && !directOpp.empty() ? directOpp : ""))));
			const bool showP2SubText = inTwos || locked || cpActive || directConn || !transientErr.empty();
			SetMsbtOverride("MmelChara_57", showP2SubText ? bannerTxt : std::string{});
			SetMsbtOverride("MmelChara_176", showP2SubText ? bannerTxt : std::string{});
		}
		{
			std::lock_guard lk(g_mtx);
			g_cssLumenTextDirty = true;
			g_cssMsbtRefreshPending = false;
			g_cssHadTransientErrRendered = !transientErr.empty();
		}
	}

	void ClearOnlineCssMsbtOverrides()
	{
		ClearMsbtOverride("MmelChara_9");
		ClearMsbtOverride("MmelChara_10");
		ClearMsbtOverride("MmelRule_3");
		ClearMsbtOverride("MmelRule_2");
		ClearMsbtOverride("MmelChara_4");
		ClearMsbtOverride("MmelChara_5");
		ClearMsbtOverride("MmelChara_36");
		ClearMsbtOverride("MmelChara_37");
		ClearMsbtOverride("MmelChara_38");
		ClearMsbtOverride("MmelChara_46");
		ClearMsbtOverride("MmelChara_57");
		ClearMsbtOverride("MmelChara_176");
		std::lock_guard lk(g_mtx);
		g_cssBoundLumenTexts.clear();
		g_panelLumenBindings.clear();
		g_loggedCssTextCalls.clear();
		g_lastPanelNameText.fill({});
		g_lastPanelStatusText.fill({});
		g_activePanelWidgetSlot = -1;
		g_cssLastTeamModeApplied = -1;
		g_lastReportedRoomCoinFid = 0xFF;
		g_lastReportedRoomCoinCid = 0;
		g_lastReportedRoomCoinPlaced = false;
		g_lastReportedRoomReady = false;
		g_cssLumenTextDirty = false;
		g_cssMsbtRefreshPending = false;
		g_cssReadyBannerShown = false;
		g_cssLastSearchSecRendered = UINT32_MAX;
		g_cssHadTransientErrRendered = false;
		g_roomOptHasTeams = false;
		g_roomOptHasVis = false;
		g_cssLastRoomRenderKey.clear();
	}

	bool IsLocalCoinHeldInHand() noexcept
	{
		if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4))
			return false;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr + 0x18u, 4))
			return false;
		const uint32_t cursor0 = ReadBE32(cursorMgr + 0x14u);
		if (cursor0 < 0x10000000u || !memory_isAddressRangeAccessible(cursor0 + 0x24u, 4))
			return false;
		return ReadBE32(cursor0 + 0x20u) != 0u;
	}


	PoyoBridge::GuestHookAction HookCursorIdxToSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::cursorIdxToSlot(cursorIdx) at 0x0290953C.
		// In Room mode with true 1:1 room-slot ordering (entry[slot].field9 == slot), swap cursor 0 <-> localSlot
		// so the single local hand cursor (cursor 0) always drives the local player's true room slot!
		bool inRoom = false;
		bool onCss = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode && g_onlineCssSession;
			onCss = g_onCssLive;
		}
		if (!inRoom || !onCss)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		if (localSlot == 0)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t idx = ctx.gpr[3];
		if (idx == 0u)
		{
			ctx.gpr[3] = static_cast<uint32_t>(localSlot);
			return PoyoBridge::GuestHookAction::Return;
		}
		if (idx == static_cast<uint32_t>(localSlot))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssOnClickFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::onClickFighterIcon(r3=cssThis, r4=cursorObj, r5=actionType, r6=playerIdx, r7=fighterId) at 0x0204CC08.
		// Remap cursor 0's playerIdx (r6=0) -> localSlot so clicking a fighter updates entry[localSlot] & drops coin[localSlot].
		bool inRoom = false;
		bool onCss = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode && g_onlineCssSession;
			onCss = g_onCssLive;
		}
		if (inRoom && onCss && ctx.gpr[6] == 0u)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.localSlot > 0 && rm.localSlot < 4)
				ctx.gpr[6] = static_cast<uint32_t>(rm.localSlot);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssUnselectFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::unselectFighter(r3=cssThis, r4=slot, r5=cursorIdx) at 0x0204CD6C.
		// Inside 0x0204CD6C, holderSlot = sub_0290953C(r5). Pass r5=localSlot when unselecting localSlot via cursor 0
		// so sub_0290953C(localSlot) returns 0 -> CursorManager (0x0289FF94) places coin[localSlot] into cursors[0]!
		bool inRoom = false;
		bool onCss = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode && g_onlineCssSession;
			onCss = g_onCssLive;
		}
		if (inRoom && onCss && ctx.gpr[5] == 0u)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.localSlot > 0 && rm.localSlot < 4 && ctx.gpr[4] == static_cast<uint32_t>(rm.localSlot))
				ctx.gpr[5] = static_cast<uint32_t>(rm.localSlot);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCssNormalSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CharacterSelectNormalScene::onSetupLayout(r3=cssThis) at 0x020469A0.
		// When entered via BrawlOnline (For Fun / For Glory / Direct / Room), build a genuine native
		// Smash 4 Online CSS inside ui/lumen/chara + ui/lumen/chara_base instead of offline Smash!
		bool isOnlineCss = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnlineCss = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnlineCss)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t cssThis = ctx.gpr[3];
		if (cssThis < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		g_inNativeRuleFlow.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		g_btn08Widget.store(0u, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_panelNothingCtrWidgets.fill(0u);
			g_panelNothingCtrCount = 0u;
			g_panelWinWidgets.fill(0u);
			g_panelWinCount = 0u;
			g_panelLastWins.fill(0xFFFFu);
			g_panelNametagObj.fill(0u);
		}

		ApplyOnlineCssRulesAndAutoJoin(true);
		UpdateOnlineCssMsbtOverrides();

		// Set native 4P Smash sound/mode tag at this + 964 (matching 0x02046A74)
		WriteBE32(cssThis + 964u, 0x00370017u);

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];

		// Switch title_group/bg_mc to native Online header background ("bg_2")!
		PoyoBridge::CallGuest(ctx, 0x020499B8u, cssThis);

		if (inRoom)
		{
			// 4-Panel Room CSS: 1 local hand cursor (P1), 4 player panels (type_1), native Online bg_2 header,
			// clickable FFA/Teams (btn_02), Room Rules (btn_03 -> native RuleSequenceScene), Room Visibility (btn_08); stepper hidden natively!
			WriteBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only!)
			WriteBE32(cssThis + 0x158u, 4u); // 4 panels (Room slots 1-4)
			PoyoBridge::CallGuest(ctx, 0x02047658u, cssThis, 1u); // btn_02 -> Teams mode toggle (hooked in 0x028AD898)
			PoyoBridge::CallGuest(ctx, 0x020479C4u, cssThis);     // btn_03 -> native Smash 4 Rules (hooked in 0x02049DF0)
			PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis);     // btn_08 -> Room visibility toggle (hooked in 0x028AB1B8)
			PoyoBridge::CallGuest(ctx, 0x0204959Cu, cssThis, 0u); // type_1 -> native 4-panel Room layout!
			{
				std::lock_guard lk(g_mtx);
				g_cssOfflineBtnSuppressedHits += 1; // stepper hidden natively
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native Room CSS layout built (bg_2 + btn_02/03/08 + type_1 4-panel)");
		}
		else
		{
			// 1v1 Modes (Unranked / Ranked / Direct 1v1):
			// Match CharacterSelectInternetScene::ctor (1 local cursor, 2 panels: type_3 P1 + P2),
			// native display-only mode & rules badges (0x0204772C / 0x02047C54), stepper & Customs omitted!
			WriteBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only!)
			WriteBE32(cssThis + 0x158u, 2u); // 2 panels (P1 + P2 Opponent)
			WriteU8(cssThis + 0x360u, 1u);
			PoyoBridge::CallGuest(ctx, 0x0204772Cu, cssThis, 1u); // non-clickable btn_02 (Smash)
			PoyoBridge::CallGuest(ctx, 0x02047C54u, cssThis);     // non-clickable btn_03 (Stock)
			PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis);     // visible top-right btn_08 (Elo/Code + Status; click blocked in HookCssBtn08Click, wrench hidden!)
			PoyoBridge::CallGuest(ctx, 0x0204964Cu, cssThis, 0u); // type_3 -> native 2-panel 1v1 layout (NO P3/P4!)
			{
				std::lock_guard lk(g_mtx);
				g_cssOfflineBtnSuppressedHits += 3; // offline btn_02/03 click, stepper & Custom Fighters all omitted natively
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native 1v1 Online CSS layout built (bg_2 + display-only badges + type_3 2-panel)");
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		return PoyoBridge::GuestHookAction::Return;
	}

	// Sync native Smash 4 isTeamBattle (appState + 0x458) via Smash 4's own sub_0290D068 helper
	// so all 4 CSS panels & team flags repaint with native Red/Blue/Green backgrounds immediately!
	void SyncNativeTeamMode(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle) noexcept
	{
		if (!g_hasGetGameState || !g_hasResolveAppState || !g_hasSetTeamRules)
			return;
		if (!memory_isAddressRangeAccessible(kVaTeamRulesScratch, 24))
			return;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t gs = PoyoBridge::CallGuest(ctx, kVaGetGameState, kVaGlobalGameStateArg);
		const uint32_t appSt = (gs >= 0x10000000u) ? PoyoBridge::CallGuest(ctx, kVaResolveAppState, gs) : 0u;
		if (appSt >= 0x10000000u)
		{
			if (g_liveAppStateVa != appSt)
			{
				g_liveAppStateVa = appSt;
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Resolved live appState=0x{:08x} (kVaAppState=0x{:08x}, kVaCssSelectionBlock=0x{:08x})",
					appSt, kVaAppState, kVaCssSelectionBlock);
			}
		}
		if (appSt >= 0x10000000u && memory_isAddressRangeAccessible(appSt + 0x458u, 24))
		{
			const uint8_t curTeam = ReadU8(appSt + 0x458u);
			const uint8_t wantByte = wantTeamBattle ? 1u : 0u;
			const uint8_t* src = memory_getPointerFromVirtualOffset(appSt + 0x458u);
			uint8_t* dst = memory_getPointerFromVirtualOffset(kVaTeamRulesScratch);
			std::memcpy(dst, src, 24);
			dst[0] = wantByte;
			PoyoBridge::CallGuest(ctx, kVaSetTeamRules, kVaTeamRulesScratch);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native team mode synced via sub_0290D068: {} -> {} (appSt=0x{:08x})",
				curTeam, wantByte, appSt);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
	}

	PoyoBridge::GuestHookAction HookCssBtn02Click(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && (!rm.isHost || rm.roomStatus != 0u))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}
			RoomCycleTeamsMode();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			const auto rmAfter = GetEffectiveRoomSnapshot();
			bool hasOpt = false;
			BrawlOnlineCore::RoomTeamsMode opt = BrawlOnlineCore::RoomTeamsMode::Ffa;
			{
				std::lock_guard lk(g_mtx);
				hasOpt = g_roomOptHasTeams;
				opt = g_roomOptTeamsMode;
			}
			const auto activeTeams = (rmAfter.inRoom && !hasOpt) ? rmAfter.teamsMode : (hasOpt ? opt : rmAfter.teamsMode);
			const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
			SyncNativeTeamMode(ctx, wantTeams);
			{
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
			}
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_02 clicked -> cycled Room teams mode (teams={})",
				wantTeams ? 1 : 0);
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssBtn08Click(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}
			RoomCycleVisibility();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_08 clicked -> cycled Room visibility");
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssBtn03ClickRules(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
		{
			std::lock_guard lk(g_mtx);
			++g_cssOfflineExitBlockedHits;
			return PoyoBridge::GuestHookAction::Return;
		}
		PrepareAndEnterNativeRules();
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_03 (0x02049DF0) clicked -> launching native RuleSequenceScene");
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssBlockOfflineExitReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession)
		{
			++g_cssOfflineExitBlockedHits;
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssBlockOfflineExitVoid(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// 0x020523B8 is the native Go Back (Hold) exit back to MeleeLocalSequenceScene state 5 -> menus!
		// Never block it unconditionally; cleanly cancel search/ready and let Smash 4 exit back to menus.
		bool wasOnline = false;
		bool wasLocked = false;
		bool wasInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			wasOnline = g_onlineCssSession;
			wasLocked = g_onlineCssLock || g_roomLocalReady;
			wasInRoom = g_inRoomSessionMode;
		}
		if (!wasOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Go Back (Hold) executed (0x020523B8) -> exiting Online CSS cleanly (wasLocked={}, wasInRoom={})",
			wasLocked ? 1 : 0, wasInRoom ? 1 : 0);
		if (wasLocked)
		{
			if (wasInRoom) RoomSetReady(false);
			else CancelMatchmaking();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// ---- Layer C Phase 2: Native 4-Panel Room CSS click handlers & per-slot text/team hooks ----
	PoyoBridge::GuestHookAction HookCssPanelNameClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "name" widget onClick(widgetThis, cursorObj) at 0x028BB95C, slot = *(int8_t*)(widgetThis + 0x18).
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
		{
			const auto& sl = rm.slots[rslot];
			if (rslot == localSlot)
			{
				RoomSetSitOut(rslot, !sl.sittingOut);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
			}
			else if (rm.isHost && sl.occupied && rm.roomStatus == 0)
			{
				RoomSetSitOut(rslot, !sl.sittingOut);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Host force sitOut P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
			}
			else if (rm.isHost && !sl.occupied && rm.roomStatus == 0)
			{
				int openCount = 0;
				for (const auto& s : rm.slots) if (s.open) ++openCount;
				if (!sl.open || openCount > 2)
				{
					RoomSetSlot(rslot, !sl.open);
					g_pendingCssSfx.store(1u, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel {} (slot {}) name clicked -> open={}",
						panelIdx + 1, rslot, !sl.open ? 1 : 0);
				}
				else
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
				}
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssTeamFlagClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "team_flag" widget onClick(widgetThis, cursorObj) at 0x028BCD28, slot = *(int8_t*)(widgetThis + 0x18).
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		if (panelIdx == localSlot && rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
		{
			const int rslot = PanelIdxToRoomSlot(rm, localSlot);
			if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
			{
				const uint8_t nextTeam = static_cast<uint8_t>((rm.slots[rslot].team + 1u) % 3u);
				RoomSetTeamColor(nextTeam);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room team_flag clicked -> team={}", nextTeam);
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssFace2CollideClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "face2_rep/collide_area" widget onClick(widgetThis, cursorObj) at 0x028B191C.
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
		{
			const auto& sl = rm.slots[rslot];
			if (rslot == localSlot && rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
			{
				const uint8_t nextTeam = static_cast<uint8_t>((sl.team + 1u) % 3u);
				RoomSetTeamColor(nextTeam);
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else if (rslot != localSlot && rm.isHost && sl.occupied && rm.roomStatus == 0)
			{
				std::lock_guard lk(g_mtx);
				g_directKickHoldSlot = rslot;
				g_directKickHoldFrames = 1;
			}
			else if (rslot != localSlot && rm.isHost && !sl.occupied && rm.roomStatus == 0)
			{
				int openCount = 0;
				for (const auto& s : rm.slots) if (s.open) ++openCount;
				if (!sl.open || openCount > 2)
				{
					RoomSetSlot(rslot, !sl.open);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
				else
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
				}
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssPanelWidgetDispatch(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssRegisterSlotNametag(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelNameRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Track which panel slot (0..3) is currently refreshing its "name" widget.
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssTeamFlagUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelFrameUpdateTeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelFrameBuildLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Per-panel MSBT pool slots are declared above (kPanelNamePoolSlotBase = 96u, kPanelStatusPoolSlotBase = 100u).

	PoyoBridge::GuestHookAction HookCssLumenSetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Lumen::SetTextByLabel(r3=node, r4=fieldNamePtr, r5=msbtLabelPtr) at 0x0309A41C.
		bool inRoom = false;
		int8_t activeSlot = -1;
		{
			std::lock_guard lk(g_mtx);
			if (!g_onlineCssSession)
				return PoyoBridge::GuestHookAction::RunOriginal;
			inRoom = g_inRoomSessionMode;
			activeSlot = g_activePanelWidgetSlot;
		}
		const uint32_t node = ctx.gpr[3];
		const uint32_t fieldPtr = ctx.gpr[4];
		const uint32_t labelPtr = ctx.gpr[5];
		if (g_logMsbtLabels && node >= 0x10000000u && fieldPtr >= 0x02000000u && labelPtr >= 0x02000000u)
		{
			char fbuf[48]{}, lbuf[48]{};
			if (memory_isAddressRangeAccessible(fieldPtr, 4))
				std::strncpy(fbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(fieldPtr)), sizeof(fbuf) - 1);
			if (memory_isAddressRangeAccessible(labelPtr, 4))
				std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr)), sizeof(lbuf) - 1);
			const uint32_t doc = memory_isAddressRangeAccessible(node + 44u, 4) ? ReadBE32(node + 44u) : 0u;
			std::string key = std::to_string(doc) + ":" + fbuf + ":" + lbuf;
			std::lock_guard lk(g_mtx);
			if (g_loggedCssTextCalls.size() < 64 && g_loggedCssTextCalls.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4CssText] slot={} doc=0x{:08x} field='{}' label='{}'",
					static_cast<int>(activeSlot), doc, fbuf, lbuf);
		}
		if (inRoom && node >= 0x10000000u && memory_isAddressRangeAccessible(node + 44u, 4) &&
		    labelPtr >= 0x02000000u && memory_isAddressRangeAccessible(labelPtr, 12))
		{
			const char* lbl = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
			const bool isNameLbl = (std::strncmp(lbl, "MmelChara_46", 12) == 0);
			const bool isStatusLbl = (std::strncmp(lbl, "MmelChara_57", 12) == 0 ||
			                          std::strncmp(lbl, "MmelChara_176", 13) == 0 ||
			                          std::strncmp(lbl, "MmelChara_47", 12) == 0);
			if ((isNameLbl || isStatusLbl) && activeSlot >= 0 && activeSlot < 4)
			{
				const uint32_t doc = ReadBE32(node + 44u);
				if (doc >= 0x10000000u)
				{
					std::lock_guard lk(g_mtx);
					bool found = false;
					for (auto& b : g_panelLumenBindings)
					{
						if (b.lumenDoc == doc && b.isStatus == isStatusLbl)
						{
							b.panelSlot = activeSlot;
							found = true;
							break;
						}
					}
					if (!found && g_panelLumenBindings.size() < 32)
						g_panelLumenBindings.push_back({ doc, 0u, 0u, activeSlot, isStatusLbl });
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void TriggerOnlineCssStart()
	{
		bool coinPlaced = false;
		bool inRoom = false;
		bool locked = false;
		bool charPick = false;
		bool inTwos = false;
		int cpWinSlot = -1;
		int cpMySlot = 0;
		uint8_t cpPeerFid = 0xFF;
		uint8_t liveFid = 0xFF;
		uint8_t liveCid = 0;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			coinPlaced = g_localCoinPlaced;
			inRoom = g_inRoomSessionMode;
			locked = g_onlineCssLock || g_roomLocalReady;
			charPick = g_charPickActive;
			inTwos = g_inTwosPartyMode;
			cpWinSlot = g_charPickWinnerSlot;
			cpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			cpPeerFid = g_charPickPeerFighter;
			liveFid = g_localLiveFighterId;
			liveCid = g_localLiveCostumeId;
			mode = g_activeSearchMode;
		}
		if (locked)
			return;

		// Selection entries stay 1:1 with room slots (localSlot = rm.localSlot in Room mode, 0 in 1v1).
		BrawlOnlineCore::RoomSnapshot rm{};
		int localSlot = 0;
		if (inRoom)
		{
			rm = GetEffectiveRoomSnapshot();
			if (rm.localSlot >= 0 && rm.localSlot < 4)
				localSlot = rm.localSlot;
		}
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		if (memory_isAddressRangeAccessible(sb + 0x18u + 0x08u, 1))
		{
			const uint8_t memFid = ReadU8(sb + 0x18u + 0x02u);
			const uint8_t memCid = ReadU8(sb + 0x18u + 0x04u);
			if (memFid != 0xFFu)
			{
				liveFid = memFid;
				liveCid = memCid;
			}
		}

		bool autoDropped = false;
		if (IsLocalCoinHeldInHand() && liveFid != 0xFFu)
		{
			uint8_t team = 0u;
			if (inRoom)
			{
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
				const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
				const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
				if (wantTeams && localSlot < static_cast<int>(rm.slots.size()))
					team = rm.slots[localSlot].team;
				if (enforceTeamColors)
					liveCid = PickTeamColorCostume(team, liveCid, CostumeCountForFighter(liveFid));
			}
			WriteU8(sb + 0x18u + 0x02u, liveFid);
			WriteU8(sb + 0x18u + 0x04u, liveCid);
			WriteU8(sb + 0x18u + 0x05u, team);
			WriteU8(sb + 0x18u + 0x06u, 2u);
			WriteU8(sb + 0x18u + 0x07u, liveFid);
			WriteU8(sb + 0x18u + 0x08u, liveCid);
			{
				std::lock_guard lk(g_mtx);
				g_localCoinPlaced = true;
				g_localLiveFighterId = liveFid;
				g_localLiveCostumeId = liveCid;
				g_hasRememberedPick = true;
				g_rememberedFighterId = liveFid;
				g_rememberedCostumeId = liveCid;
				g_restoredPickActive = true;
				g_restoredPickThisVisit = true;
				g_pendingSavePick = true;
				g_pendingSavePickFid = liveFid;
				g_pendingSavePickCid = liveCid;
				g_pendingLocalCommit = true;
				g_pendingLocalCommitSlot = localSlot;
				g_pendingLocalCommitFid = liveFid;
				g_pendingLocalCommitCid = liveCid;
				g_pendingLocalCommitTeam = team;
			}
			coinPlaced = true;
			autoDropped = true;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] START auto-dropped coin onto slot={} fighter={} costume={} team={}",
				localSlot, static_cast<unsigned>(liveFid), static_cast<unsigned>(liveCid), static_cast<unsigned>(team));
		}
		else if (liveFid == 0xFFu)
		{
			std::lock_guard lk(g_mtx);
			liveFid = g_rememberedFighterId;
			liveCid = g_rememberedCostumeId;
		}

		if (!coinPlaced)
		{
			std::lock_guard lk(g_mtx);
			SetTransientCssErrorLocked("Select your character first", 2);
			return;
		}
		if (charPick)
		{
			if (cpWinSlot >= 0 && cpWinSlot != cpMySlot && cpPeerFid == 0xFFu)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("Wait for winner to pick", 2);
				return;
			}
			{
				std::lock_guard lk(g_mtx);
				g_charPickMyLocked = true;
				g_onlineCssLock = true;
				g_activeSetup.players[cpMySlot].fighterId = (liveFid != 0xFFu) ? liveFid : 4u;
				g_activeSetup.players[cpMySlot].costumeId = liveCid;
				g_cssMsbtRefreshPending = true;
			}
			SendS4cpPacket();
			UpdateOnlineCssMsbtOverrides();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			return;
		}
		if (inTwos)
		{
			StartMatchmaking(BrawlOnlineCore::SearchMode::Twos, {});
			return;
		}
		if (inRoom)
		{
			if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) &&
			    rm.slots[rm.localSlot].sittingOut)
			{
				RoomSetSitOut(rm.localSlot, false);
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				if (!autoDropped && (IsLocalCoinHeldInHand() || ReadU8(sb + 0x1Eu) != 2u))
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				RoomSetReady(true);
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
		}
		else if (mode == BrawlOnlineCore::SearchMode::Direct)
		{
			{
				std::lock_guard lk(g_mtx);
				g_keypadOpenedFromCss = true;
			}
			OpenCodePrompt(CodePromptKind::DirectConnectCode);
		}
		else
		{
			StartMatchmaking(mode, {});
		}
	}

	PoyoBridge::GuestHookAction HookCssOnReadyBannerPressed(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// CharacterSelectBaseScene::onReadyBannerPressed(r3=cssThis) at 0x02051A58.
		// When P1 clicks Smash 4's flaming READY TO FIGHT! banner directly with their hand cursor on Online CSS,
		// trigger BrawlOnline matchmaking / Room Ready instead of launching offline Stage Select!
		bool isOnline = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		TriggerOnlineCssStart();
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssIsReadyToFight(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::isReadyToFight() at 0x0290CD88 (queried every frame by readyObj::updateDisplay at 0x028AED58).
		// In Online CSS, return 1 as soon as P1 drops their coin (and is not locked/searching) so Smash 4
		// natively animates its flaming READY TO FIGHT! banner in & out with zero manual guest calls!
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession)
		{
			const bool wantBanner = g_localCoinPlaced && !g_onlineCssLock && !g_roomLocalReady;
			ctx.gpr[3] = wantBanner ? 1u : 0u;
			g_cssReadyBannerShown = wantBanner;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssSetReadyBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CharacterSelectBaseScene::setReadyBanner(r3=cssThis, r4=visible) at 0x02049BC0.
		// In Online CSS, show Smash 4's native flaming banner when P1 has placed their coin and is NOT locked/searching!
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession)
		{
			const bool wantBanner = g_localCoinPlaced && !g_onlineCssLock && !g_roomLocalReady;
			ctx.gpr[4] = wantBanner ? 1u : 0u;
			g_cssReadyBannerShown = wantBanner;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCssUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t cssThis = ctx.gpr[3];
		bool isOnlineCss = false;
		bool inRoom = false;
		bool firstFrame = false;
		bool lockedNow = false;
		uint32_t cssF = 0;
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = cssThis;
			isOnlineCss = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			lockedNow = g_onlineCssLock || g_roomLocalReady;
			if (isOnlineCss)
			{
				g_onCssLive = true;
				cssF = ++g_cssUpdateFrame;
				if (!g_cssAutoJoinedThisEntry)
				{
					g_cssAutoJoinedThisEntry = true;
					firstFrame = true;
				}
			}
		}
		if (!isOnlineCss || g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (firstFrame)
		{
			{
				std::lock_guard lk(g_mtx);
				g_currentScene = "CharacterSelectNormalScene";
				g_restoredPickThisVisit = false;
				g_restoredPickActive = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
			}
			ApplyOnlineCssRulesAndAutoJoin(true);
			UpdateOnlineCssMsbtOverrides();
			if (inRoom && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::RoomRequestRulesetList();
		}

		// Refresh native Lumen MSBT strings whenever search timer, transient error, or async room state changes!
		bool needMsbtRefresh = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_cssMsbtRefreshPending)
				needMsbtRefresh = true;
			const bool errAlive = !g_onlineCssTransientError.empty() && std::chrono::steady_clock::now() < g_onlineCssErrorUntil;
			if (errAlive != g_cssHadTransientErrRendered)
				needMsbtRefresh = true;
			if (!inRoom && lockedNow)
			{
				const uint32_t sec = (g_searchStartedAt.time_since_epoch().count() > 0)
					? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - g_searchStartedAt).count())
					: 0u;
				if (sec != g_cssLastSearchSecRendered)
				{
					g_cssLastSearchSecRendered = sec;
					needMsbtRefresh = true;
				}
			}
		}
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			char rkey[192]{};
			std::snprintf(rkey, sizeof(rkey), "%d:%d:%s:%u:%u:%d:%u",
				rm.inRoom ? 1 : 0, rm.joining ? 1 : 0, rm.code.c_str(),
				static_cast<unsigned>(rm.teamsMode), static_cast<unsigned>(rm.visibility),
				rm.inviteOnly ? 1 : 0, static_cast<unsigned>(rm.roomStatus));
			std::lock_guard lk(g_mtx);
			if (g_cssLastRoomRenderKey != rkey)
			{
				g_cssLastRoomRenderKey = rkey;
				if (rm.inRoom && !g_mockRoomActive)
				{
					if (g_roomOptHasTeams && rm.teamsMode == g_roomOptTeamsMode) g_roomOptHasTeams = false;
					if (g_roomOptHasVis && rm.visibility == g_roomOptVisibility) g_roomOptHasVis = false;
				}
				needMsbtRefresh = true;
			}
		}
		if (needMsbtRefresh)
			UpdateOnlineCssMsbtOverrides();

		if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
			PlayUiSfx(ctx, sfx);

		DrainAndPollNativePopup(ctx);
		if (g_nativePopupOpen.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;

		if (inRoom && g_pendingOpenNativeRules.exchange(false, std::memory_order_acq_rel) &&
		    g_hasCssBtn03ClickRules && cssThis >= 0x10000000u && !g_inNativeRuleFlow.load(std::memory_order_acquire))
		{
			const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
			PrepareAndEnterNativeRules();
			PoyoBridge::CallGuest(ctx, kVaCssBtn03ClickRules, cssThis);
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
		}

		// Read live local selection & coin placement state from 0x1048BDCC + CursorManager (0x102F72C4)
		// In Room mode, use true room slot ordering (localSlot = rm.localSlot).
		int localSlotIdx = 0;
		BrawlOnlineCore::RoomSnapshot rmSlotProbe{};
		bool mockActiveTop = false;
		bool hasOptTeamsTop = false;
		BrawlOnlineCore::RoomTeamsMode optTeamsTop = BrawlOnlineCore::RoomTeamsMode::Ffa;
		if (inRoom)
		{
			rmSlotProbe = GetEffectiveRoomSnapshot();
			if (rmSlotProbe.localSlot >= 0 && rmSlotProbe.localSlot < 4)
				localSlotIdx = rmSlotProbe.localSlot;
			{
				std::lock_guard lk(g_mtx);
				mockActiveTop = g_mockRoomActive;
				hasOptTeamsTop = g_roomOptHasTeams;
				optTeamsTop = g_roomOptTeamsMode;
			}
			// Guarantee joiner (localSlot 1..3) and host (0) transition cleanly on native type_1 4-panel Room CSS.
			if (rmSlotProbe.inRoom && rmSlotProbe.localSlot >= 0 && rmSlotProbe.localSlot < 4)
			{
				int oldLocalSlot = -1;
				bool transitioned = false;
				uint8_t initFid = 0xFFu;
				uint8_t initCid = 0u;
				{
					std::lock_guard lk(g_mtx);
					if (rmSlotProbe.localSlot != g_lastRoomLocalSlot)
					{
						oldLocalSlot = g_lastRoomLocalSlot;
						g_lastRoomLocalSlot = rmSlotProbe.localSlot;
						g_roomSlotTransitionFrame = cssF;
						g_restoredPickThisVisit = false;
						if (oldLocalSlot >= 0 && oldLocalSlot < 4)
							g_lastCommittedPanel[oldLocalSlot] = {};
						g_lastCommittedPanel[rmSlotProbe.localSlot] = {};
						if (g_hasRememberedPick && !mockActiveTop)
						{
							initFid = g_rememberedFighterId;
							initCid = g_rememberedCostumeId;
						}
						transitioned = true;
					}
				}
				if (transitioned)
				{
					const uint32_t sbNew = kVaCssSelectionBlock + static_cast<uint32_t>(rmSlotProbe.localSlot) * kCssSlotStride;
					const uint8_t curNewFid = ReadU8(sbNew + 0x18u + 0x02u);
					if (curNewFid != 0xFFu)
					{
						initFid = curNewFid;
						initCid = ReadU8(sbNew + 0x18u + 0x04u);
					}
					const auto activeTeamsTop = (rmSlotProbe.inRoom && !hasOptTeamsTop) ? rmSlotProbe.teamsMode
						: (hasOptTeamsTop ? optTeamsTop : rmSlotProbe.teamsMode);
					const bool wantTeamsTop = (activeTeamsTop != BrawlOnlineCore::RoomTeamsMode::Ffa);
					const bool enforceTeamsTop = (activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                              activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					const uint8_t initTeam = (wantTeamsTop && rmSlotProbe.localSlot < static_cast<int>(rmSlotProbe.slots.size()))
						? rmSlotProbe.slots[rmSlotProbe.localSlot].team : 0u;
					if (enforceTeamsTop && initFid != 0xFFu)
						initCid = PickTeamColorCostume(initTeam, initCid, CostumeCountForFighter(initFid));

					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room localSlot transitioned {} -> {}",
						oldLocalSlot, rmSlotProbe.localSlot);
					const bool localHeldEmpty = (initFid == 0xFFu);
					if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						g_inCommitSlotEntry = true;
						// Release coin[0] from cursor 0 when local player is in slot 1..3
						if (rmSlotProbe.localSlot > 0)
						{
							PrepareSlotEntry92(dst, 0, false, 1u, 0xFFu, 0u, 0u);
							PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, 0u, kVaSlotEntry92Scratch);
						}
						PrepareSlotEntry92(dst, rmSlotProbe.localSlot, localHeldEmpty, 2u, initFid, initCid, initTeam);
						PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(rmSlotProbe.localSlot), kVaSlotEntry92Scratch);
						g_inCommitSlotEntry = false;
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
					}
					else
					{
						if (rmSlotProbe.localSlot > 0)
							WriteU8(kVaCssSelectionBlock + 0x18u + 0x03u, 0xFFu);
						WriteU8(sbNew + 0x18u + 0x02u, initFid);
						WriteU8(sbNew + 0x18u + 0x03u, localHeldEmpty ? 0u : 0xFFu);
						WriteU8(sbNew + 0x18u + 0x04u, initCid);
						WriteU8(sbNew + 0x18u + 0x05u, initTeam);
						WriteU8(sbNew + 0x18u + 0x06u, 2u);
						WriteU8(sbNew + 0x18u + 0x07u, initFid);
						WriteU8(sbNew + 0x18u + 0x08u, initCid);
						WriteU8(sbNew + 0x18u + 0x09u, static_cast<uint8_t>(rmSlotProbe.localSlot));
					}
					std::lock_guard lk(g_mtx);
					g_lastCommittedPanel.fill({});
					g_lastCommittedPanel[rmSlotProbe.localSlot] = { 2u, initFid, initCid, initTeam, g_cssMockVersion };
				}
			}
		}

		// Execute any queued local kVaCommitSlotEntry (e.g. START auto-drop or X/Y team-shade cycle).
		{
			bool doCommit = false;
			int cSlot = 0;
			uint8_t cFid = 0xFFu, cCid = 0u, cTeam = 0u;
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingLocalCommit)
				{
					g_pendingLocalCommit = false;
					doCommit = true;
					cSlot = g_pendingLocalCommitSlot;
					cFid = g_pendingLocalCommitFid;
					cCid = g_pendingLocalCommitCid;
					cTeam = g_pendingLocalCommitTeam;
				}
			}
			if (doCommit && cSlot >= 0 && cSlot < 4 && g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
			    memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
				PrepareSlotEntry92(dst, cSlot, false, 2u, cFid, cCid, cTeam);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				g_inCommitSlotEntry = true;
				PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(cSlot), kVaSlotEntry92Scratch);
				g_inCommitSlotEntry = false;
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				std::lock_guard lk(g_mtx);
				g_lastCommittedPanel[cSlot] = { 2u, cFid, cCid, cTeam, g_cssMockVersion };
			}
		}

		const uint32_t sb0 = kVaCssSelectionBlock + static_cast<uint32_t>(localSlotIdx) * kCssSlotStride;
		uint8_t kind0 = ReadU8(sb0 + 0x18u + 0x06u);
		uint8_t liveFid = ReadU8(sb0 + 0x18u + 0x02u);
		uint8_t liveCid = ReadU8(sb0 + 0x18u + 0x04u);
		const bool coinHeld = IsLocalCoinHeldInHand();

		// Restore remembered fighter/costume natively on BOTH 1v1 and Room CSS re-entry (skip only if mockActive).
		bool doRestorePick = false;
		uint8_t restoreFid = 4u;
		uint8_t restoreCid = 0u;
		uint8_t restoreTeam = 0u;
		{
			std::lock_guard lk(g_mtx);
			const bool inRestoreWin = (cssF >= 26u && cssF <= 120u) ||
				(inRoom && g_roomSlotTransitionFrame > 0u && cssF >= g_roomSlotTransitionFrame && cssF <= g_roomSlotTransitionFrame + 90u);
			if (inRestoreWin && g_hasRememberedPick && !g_restoredPickThisVisit && !mockActiveTop &&
			    kind0 == 2u && (liveFid == 0xFFu || liveFid == g_rememberedFighterId) && coinHeld)
			{
				g_restoredPickThisVisit = true;
				g_restoredPickActive = true;
				doRestorePick = true;
				restoreFid = g_rememberedFighterId;
				restoreCid = g_rememberedCostumeId;
			}
			else if (g_restoredPickActive && (!coinHeld || (liveFid != 0xFFu && liveFid != g_rememberedFighterId)))
			{
				g_restoredPickActive = false;
			}
		}
		if (doRestorePick)
		{
			if (inRoom)
			{
				const auto activeTeamsTop = (rmSlotProbe.inRoom && !hasOptTeamsTop) ? rmSlotProbe.teamsMode
					: (hasOptTeamsTop ? optTeamsTop : rmSlotProbe.teamsMode);
				const bool wantTeamsTop = (activeTeamsTop != BrawlOnlineCore::RoomTeamsMode::Ffa);
				const bool enforceTeamsTop = (activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                              activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
				if (wantTeamsTop && localSlotIdx < static_cast<int>(rmSlotProbe.slots.size()))
					restoreTeam = rmSlotProbe.slots[localSlotIdx].team;
				if (enforceTeamsTop && restoreFid != 0xFFu)
					restoreCid = PickTeamColorCostume(restoreTeam, restoreCid, CostumeCountForFighter(restoreFid));
			}
			if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
				PrepareSlotEntry92(dst, localSlotIdx, false, 2u, restoreFid, restoreCid, restoreTeam);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				g_inCommitSlotEntry = true;
				PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(localSlotIdx), kVaSlotEntry92Scratch);
				g_inCommitSlotEntry = false;
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
			}
			else
			{
				WriteU8(sb0 + 0x18u + 0x02u, restoreFid);
				WriteU8(sb0 + 0x18u + 0x03u, 0xFFu);
				WriteU8(sb0 + 0x18u + 0x04u, restoreCid);
				WriteU8(sb0 + 0x18u + 0x05u, restoreTeam);
				WriteU8(sb0 + 0x18u + 0x06u, 2u);
				WriteU8(sb0 + 0x18u + 0x07u, restoreFid);
				WriteU8(sb0 + 0x18u + 0x08u, restoreCid);
				WriteU8(sb0 + 0x18u + 0x09u, static_cast<uint8_t>(localSlotIdx));
			}
			kind0 = ReadU8(sb0 + 0x18u + 0x06u);
			liveFid = ReadU8(sb0 + 0x18u + 0x02u);
			liveCid = ReadU8(sb0 + 0x18u + 0x04u);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Restored remembered CSS pick (slot={}, fighter={}, costume={}) at cssF={}",
				localSlotIdx, static_cast<unsigned>(restoreFid), static_cast<unsigned>(restoreCid), cssF);
		}

		bool restoredActive = false;
		{
			std::lock_guard lk(g_mtx);
			restoredActive = g_restoredPickActive;
		}
		const bool coinPlaced = (kind0 == 2u && liveFid != 0xFFu && (!coinHeld || restoredActive));

		const bool wantBanner = coinPlaced && !lockedNow;
		bool needBannerSync = false;
		std::vector<BoundLumenText> textsToFlush;
		{
			std::lock_guard lk(g_mtx);
			g_localCoinPlaced = coinPlaced;
			g_localLiveFighterId = liveFid;
			g_localLiveCostumeId = liveCid;
			if (coinPlaced)
			{
				const bool changedPick = (liveFid != g_rememberedFighterId || liveCid != g_rememberedCostumeId || !g_hasRememberedPick);
				g_hasRememberedPick = true;
				g_restoredPickThisVisit = true;
				g_rememberedFighterId = liveFid;
				g_rememberedCostumeId = liveCid;
				if (changedPick && !mockActiveTop)
				{
					g_pendingSavePick = true;
					g_pendingSavePickFid = liveFid;
					g_pendingSavePickCid = liveCid;
				}
			}
			if (wantBanner != g_cssReadyBannerShown && cssF >= 20u)
			{
				g_cssReadyBannerShown = wantBanner;
				needBannerSync = true;
			}
			if (g_cssLumenTextDirty && !g_cssBoundLumenTexts.empty())
			{
				g_cssLumenTextDirty = false;
				textsToFlush = g_cssBoundLumenTexts;
			}
		}

		// Keep decided slots synced when coin is placed
		if (coinPlaced)
		{
			WriteU8(sb0 + 0x18u + 0x07u, liveFid);
			WriteU8(sb0 + 0x18u + 0x08u, liveCid);
		}

		if (cssF == 40u)
		{
			size_t boundCount = 0;
			{
				std::lock_guard lk(g_mtx);
				boundCount = g_cssBoundLumenTexts.size();
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] CSS frame 40: kind0={}, liveFid={}, coinHeld={}, coinPlaced={}, boundLumenTexts={}",
				static_cast<unsigned>(kind0), static_cast<unsigned>(liveFid), coinHeld ? 1 : 0, coinPlaced ? 1 : 0, boundCount);
		}

		// Trigger readyObj->vtable[9]() (0x028AED58), which queries our hooked CSS::isReadyToFight (0x0290CD88)
		// and natively slides Smash 4's flaming READY TO FIGHT! banner IN when coin is placed and OUT when searching!
		if (needBannerSync && cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis + 468u, 4))
		{
			const uint32_t readyObj = ReadBE32(cssThis + 468u);
			if (readyObj >= 0x10000000u && memory_isAddressRangeAccessible(readyObj + 20u, 4))
			{
				const uint32_t vtbl = ReadBE32(readyObj + 20u);
				const uint32_t updateVisFn = (vtbl >= 0x10000000u && memory_isAddressRangeAccessible(vtbl + 36u, 4))
					? ReadBE32(vtbl + 36u)
					: 0u;
				if (updateVisFn >= 0x02000000u && updateVisFn < 0x05000000u)
					PoyoBridge::CallGuest(ctx, updateVisFn, readyObj, 0u);
			}
		}
		for (const auto& b : textsToFlush)
		{
			if (b.lumenDoc >= 0x10000000u && memory_isAddressRangeAccessible(b.lumenDoc, 16))
				PoyoBridge::CallGuest(ctx, 0x028954F4u, b.lumenDoc, b.textId, b.poolVa);
		}

		// Enforce P2..P4 slots: empty in 1v1 modes; native Smash 4 fighter portraits via sub_0290ADA4,
		// team colors, grey SIT OUT/WATCHING cards (CPU dial hidden!), and per-slot nameplates in 4-panel Room CSS!
		if (inRoom)
		{
			const auto room = GetEffectiveRoomSnapshot();
			bool hasOptTeams = false;
			BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			int lastTeamApplied = -1;
			bool mockActive = false;
			uint32_t mockVer = 0;
			uint32_t lastMockVer = 0;
			bool localReadyCopy = false;
			uint32_t panelDoc = 0u;
			std::array<uint32_t, 4> panelObjs{};
			std::array<bool, 4> prevOcc{};
			// Mirror server-pushed rules/ruleset onto guests automatically (with toast on change).
			SyncGuestRulesFromRoomSnapshot(room, true);
			{
				std::lock_guard lk(g_mtx);
				hasOptTeams = g_roomOptHasTeams;
				optTeams = g_roomOptTeamsMode;
				lastTeamApplied = g_cssLastTeamModeApplied;
				mockActive = g_mockRoomActive;
				mockVer = g_cssMockVersion;
				lastMockVer = g_cssLastMockVersionApplied;
				localReadyCopy = g_roomLocalReady;
				panelDoc = g_panelLumenDoc;
				panelObjs = g_panelNametagObj;
				prevOcc = g_prevRoomOccupied;
			}
			// Play join/leave SFX when room occupancy transitions.
			if (room.inRoom && cssF >= 20u)
			{
				for (int s = 0; s < 4 && s < static_cast<int>(room.slots.size()); ++s)
				{
					const bool occ = room.slots[s].occupied;
					if (occ != prevOcc[s])
					{
						if (s != room.localSlot)
							g_pendingCssSfx.store(occ ? 1u : 2u, std::memory_order_release);
						std::lock_guard lk(g_mtx);
						g_prevRoomOccupied[s] = occ;
					}
				}
			}

			const auto activeTeams = (room.inRoom && !hasOptTeams) ? room.teamsMode : (hasOptTeams ? optTeams : room.teamsMode);
			const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
			const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
			                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
			const bool hideBlind = (room.gameNumber == 1u && room.roomStatus == 0u);
			const int localRoomSlot = (room.localSlot >= 0 && room.localSlot < 4) ? room.localSlot : 0;

			// Commit panel state natively via CSS::commitSlotEntry (0x0290ADA4) ONLY when changed!
			// Mandatory: entry92[0x10..0x15] (equipStats[3]) = 0 so sub_0290AB4C never rejects with customs off.
			auto commitRoomPanel = [&](int slotIdx, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team) {
				if (slotIdx < 0 || slotIdx >= 4)
					return;
				if (enforceTeamColors && kind == 2u && fid != 0xFFu)
					cid = PickTeamColorCostume(team, cid, CostumeCountForFighter(fid));
				{
					std::lock_guard lk(g_mtx);
					g_panelPortraits[slotIdx] = (kind == 2u) ? fid : 0xFFu;
					auto& prev = g_lastCommittedPanel[slotIdx];
					if (prev.kind == kind && prev.fid == fid && prev.cid == cid && prev.team == team && prev.mockVer == mockVer)
						return;
					prev = { kind, fid, cid, team, mockVer };
				}
				if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
				{
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
					PrepareSlotEntry92(dst, slotIdx, false, kind, fid, cid, team);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					g_inCommitSlotEntry = true;
					PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(slotIdx), kVaSlotEntry92Scratch);
					g_inCommitSlotEntry = false;
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
				}
				else
				{
					const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
					WriteU8(sb + 0x18u + 0x02u, fid);
					WriteU8(sb + 0x18u + 0x03u, 0xFFu);
					WriteU8(sb + 0x18u + 0x04u, cid);
					WriteU8(sb + 0x18u + 0x05u, team);
					WriteU8(sb + 0x18u + 0x06u, kind);
					WriteU8(sb + 0x18u + 0x07u, fid);
					WriteU8(sb + 0x18u + 0x08u, cid);
					WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slotIdx));
				}
			};

			if (cssF >= 18u)
			{
				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					if (slotIdx >= static_cast<int>(room.slots.size()))
					{
						commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, 0u);
						continue;
					}
					const auto& sl = room.slots[slotIdx];
					const uint8_t t = wantTeams ? sl.team : 0u;
					if (sl.occupied && (sl.sittingOut || sl.watching))
					{
						commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t); // Clean neutral card (NO CPU badge or split!)
					}
					else if (slotIdx == localRoomSlot)
					{
						if (sl.occupied && mockActive && sl.fighterId != 0xFFu && !coinPlaced)
							commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
						else if (coinPlaced)
						{
							WriteU8(sb0 + 0x18u + 0x05u, t);
							if (enforceTeamColors && liveFid != 0xFFu)
							{
								const uint8_t teamCid = PickTeamColorCostume(t, liveCid, CostumeCountForFighter(liveFid));
								if (teamCid != liveCid)
								{
									liveCid = teamCid;
									WriteU8(sb0 + 0x18u + 0x04u, teamCid);
									WriteU8(sb0 + 0x18u + 0x08u, teamCid);
									commitRoomPanel(slotIdx, 2u, liveFid, teamCid, t);
									std::lock_guard lk(g_mtx);
									g_localLiveCostumeId = teamCid;
								}
							}
							std::lock_guard lk(g_mtx);
							g_panelPortraits[slotIdx] = liveFid;
						}
						else
						{
							WriteU8(sb0 + 0x18u + 0x05u, t);
							std::lock_guard lk(g_mtx);
							g_panelPortraits[slotIdx] = 0xFFu;
						}
					}
					else if (sl.occupied && sl.fighterId != 0xFFu && !hideBlind)
					{
						commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
					}
					else
					{
						commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t);
					}
				}
			}

			// Trigger native sub_0290D068 repaint whenever team mode OR mock room version changes!
			if (cssF >= 20u && ((wantTeams ? 1 : 0) != lastTeamApplied || mockVer != lastMockVer))
			{
				SyncNativeTeamMode(ctx, wantTeams);
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
				g_cssLastMockVersionApplied = mockVer;
			}

			// Push per-panel nameplates into g_panelLumenDoc textIdx = 11..14 AND force nameplate MC visible!
			if (cssF >= 20u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
			{
				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					const std::string wantTxt = BuildPanelDisplayName(room, slotIdx, localReadyCopy);
					bool changed = false;
					{
						std::lock_guard lk(g_mtx);
						if (g_panelTexts[slotIdx] != wantTxt || mockVer != lastMockVer)
						{
							g_panelTexts[slotIdx] = wantTxt;
							changed = true;
						}
					}
					if (changed)
					{
						const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slotIdx), wantTxt);
						if (poolVa != 0u)
						{
							const uint32_t savedR3 = ctx.gpr[3];
							const uint32_t savedR4 = ctx.gpr[4];
							const uint32_t savedR5 = ctx.gpr[5];
							g_inPanelTextWrite = true;
							PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, static_cast<uint32_t>(11 + slotIdx), poolVa);
							g_inPanelTextWrite = false;
							if (g_hasLumenMcSetVisible && panelObjs[slotIdx] >= 0x10000000u &&
							    memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8))
							{
								const bool showName = (slotIdx < static_cast<int>(room.slots.size()) && room.slots[slotIdx].occupied);
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, showName ? 1u : 0u);
							}
							ctx.gpr[3] = savedR3;
							ctx.gpr[4] = savedR4;
							ctx.gpr[5] = savedR5;
						}
					}
				}
			}

			// Native Lumen polish on Room CSS: hide btn_08 wrench, hide prompt icons on CLOSED/SIT OUT/WATCHING/remote,
			// force occupied/SIT OUT/WATCHING nameplates visible, and update native per-panel win counters!
			if (cssF >= 20u && g_hasLumenMcSetVisible)
			{
				std::array<uint32_t, 4> nothingWidgets{};
				std::array<uint32_t, 4> winWidgets{};
				std::array<uint16_t, 4> lastWins{};
				{
					std::lock_guard lk(g_mtx);
					nothingWidgets = g_panelNothingCtrWidgets;
					winWidgets = g_panelWinWidgets;
					lastWins = g_panelLastWins;
				}
				const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];

				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					const bool occ = (slotIdx < static_cast<int>(room.slots.size()) && room.slots[slotIdx].occupied);
					if (panelObjs[slotIdx] >= 0x10000000u && memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8u))
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, occ ? 1u : 0u);
					if (nothingWidgets[slotIdx] >= 0x10000000u && ShouldHidePanelPrompt(slotIdx, true))
						HidePanelNothingCtrNative(ctx, nothingWidgets[slotIdx]);
					if (winWidgets[slotIdx] >= 0x10000000u && memory_isAddressRangeAccessible(winWidgets[slotIdx] + 0x24u, 8u))
					{
						const uint16_t wins = (occ ? room.slots[slotIdx].wins : 0u);
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, winWidgets[slotIdx] + 0x24u, (wins > 0u) ? 1u : 0u);
						if (wins > 0u && wins != lastWins[slotIdx] &&
						    g_hasLumenMcSetLabel && g_hasLumenMcGotoAndStop &&
						    memory_isAddressRangeAccessible(kVaWinLabelScratch, 16u))
						{
							const uint32_t clamped = std::clamp<uint32_t>(wins, 1u, 9u);
							char* wdst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaWinLabelScratch));
							std::memset(wdst, 0, 16u);
							std::snprintf(wdst, 16u, "win_%u", clamped);
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, winWidgets[slotIdx] + 0x24u, kVaWinLabelScratch);
							PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, winWidgets[slotIdx] + 0x24u);
							std::lock_guard lk(g_mtx);
							g_panelLastWins[slotIdx] = wins;
						}
						else if (wins == 0u && lastWins[slotIdx] != 0u)
						{
							std::lock_guard lk(g_mtx);
							g_panelLastWins[slotIdx] = 0u;
						}
					}
				}
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}

			// Immediate Game 1 live coin-drop broadcast so peers see "Choosing..." right away!
			if (room.inRoom && !mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				bool needBroadcast = false;
				{
					std::lock_guard lk(g_mtx);
					if (coinPlaced != g_lastReportedRoomCoinPlaced ||
					    liveFid != g_lastReportedRoomCoinFid ||
					    liveCid != g_lastReportedRoomCoinCid ||
					    localReadyCopy != g_lastReportedRoomReady)
					{
						g_lastReportedRoomCoinPlaced = coinPlaced;
						g_lastReportedRoomCoinFid = liveFid;
						g_lastReportedRoomCoinCid = liveCid;
						g_lastReportedRoomReady = localReadyCopy;
						needBroadcast = true;
					}
				}
				if (needBroadcast)
				{
					const uint8_t repFid = coinPlaced ? liveFid : g_rememberedFighterId;
					const uint8_t repCid = coinPlaced ? liveCid : g_rememberedCostumeId;
					BrawlOnlineCore::RoomSetLocalLock(localReadyCopy, room.gameNumber, repFid, repCid, g_roomRules.stocks);
				}
			}
		}
		else
		{
			for (uint32_t slot = 1; slot < 4; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				WriteU8(sb + 0x18u + 0x06u, 1u); // Empty (blocked from local join)
				WriteU8(sb + 0x18u + 0x02u, 0xFFu);
				WriteU8(sb + 0x18u + 0x07u, 0xFFu);
			}

			// Push real P1 display name onto 1v1 CSS nameplate (textIdx 11) and hide unused P2 prompt/nameplate when idle.
			uint32_t panelDoc = 0u;
			uint32_t panelObj0 = 0u;
			uint32_t panelObj1 = 0u;
			uint32_t nothingWidget1 = 0u;
			bool needMcForce = false;
			{
				std::lock_guard lk(g_mtx);
				panelDoc = g_panelLumenDoc;
				panelObj0 = g_panelNametagObj[0];
				panelObj1 = g_panelNametagObj[1];
				nothingWidget1 = g_panelNothingCtrWidgets[1];
				needMcForce = !g_panelP1McForced;
			}
			if (cssF >= 20u && g_hasLumenMcSetVisible)
			{
				const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
				const bool hideP2 = ShouldHidePanelPrompt(1, false);
				if (hideP2)
				{
					if (nothingWidget1 >= 0x10000000u)
						HidePanelNothingCtrNative(ctx, nothingWidget1);
					if (panelObj1 >= 0x10000000u)
					{
						if (memory_isAddressRangeAccessible(panelObj1 + 0x34u, 8u))
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj1 + 0x34u, 0u);
						if (g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
						    memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
						    memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u))
						{
							std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, panelObj1 + 0x24u);
							if (ReadBE32(kVaNothingTmpScratch) != 0u)
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingTmpScratch, 0u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
						}
					}
				}
				else if (panelObj1 >= 0x10000000u && g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
				         memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
				         memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u))
				{
					std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, panelObj1 + 0x24u);
					if (ReadBE32(kVaNothingTmpScratch) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingTmpScratch, 1u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
				}
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}
			if (cssF >= 20u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
			{
				std::string wantP1 = "Player 1";
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto acc = BrawlOnlineCore::GetAccountInfo();
					if (acc.loggedIn && !acc.displayName.empty())
						wantP1 = acc.displayName;
				}
				bool changed = false;
				{
					std::lock_guard lk(g_mtx);
					if (g_panelTexts[0] != wantP1)
					{
						g_panelTexts[0] = wantP1;
						changed = true;
					}
				}
				if (changed)
				{
					const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + 0u, wantP1);
					if (poolVa != 0u)
					{
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						const uint32_t savedR5 = ctx.gpr[5];
						g_inPanelTextWrite = true;
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, 11u, poolVa);
						g_inPanelTextWrite = false;
						if (g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
						    memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
						{
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
							std::lock_guard lk(g_mtx);
							g_panelP1McForced = true;
						}
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						ctx.gpr[5] = savedR5;
					}
				}
				else if (needMcForce && g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
				         memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
				{
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					std::lock_guard lk(g_mtx);
					g_panelP1McForced = true;
				}
			}
		}

		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool ReadLocalCssPick(uint8_t& fighterIdOut, uint8_t& costumeIdOut)
	{
		int localSlot = 0;
		{
			std::lock_guard lk(g_mtx);
			if (g_inRoomSessionMode)
			{
				const auto rm = g_mockRoomActive ? g_mockRoomSnapshot
					: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
				if (rm.localSlot >= 0 && rm.localSlot < 4)
					localSlot = rm.localSlot;
			}
		}
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		if (!memory_isAddressRangeAccessible(sb, kCssSlotStride))
			return false;
		// Prefer live CSS selection (+0x18+0x02 / +0x18+0x04); fall back to decided (+0x18+0x07 / +0x18+0x08).
		const uint8_t kind = ReadU8(sb + 0x18u + 0x06u);
		if (kind == 1u)
			return false;
		uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
		uint8_t cid = ReadU8(sb + 0x18u + 0x04u);
		if (fid == 0xFFu)
		{
			fid = ReadU8(sb + 0x18u + 0x07u);
			cid = ReadU8(sb + 0x18u + 0x08u);
		}
		if (fid == 0xFFu)
			return false;
		fighterIdOut = fid;
		costumeIdOut = cid;
		return true;
	}


} // namespace Smash4Online
