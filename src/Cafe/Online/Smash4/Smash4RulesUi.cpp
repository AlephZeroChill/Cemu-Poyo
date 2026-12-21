#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	const char* StageChoiceToWire(uint8_t sc) noexcept
	{
		switch (sc % 5u)
		{
		case 0: return "loser-picks";
		case 1: return "loser-picks-list";
		case 2: return "strike";
		case 3: return "random";
		case 4: return "anyone-picks";
		default: return "loser-picks";
		}
	}

	uint8_t StageChoiceFromWire(const std::string& s) noexcept
	{
		if (s == "loser-picks-list" || s == "list") return 1u;
		if (s == "strike" || s == "stage-strike") return 2u;
		if (s == "random" || s == "random-legal") return 3u;
		if (s == "anyone-picks" || s == "anyone") return 4u;
		return 0u;
	}

	std::vector<std::vector<uint8_t>> ValidStrikePatternsForCount(size_t starterCount)
	{
		switch (starterCount)
		{
		case 0:
		case 1: return { {} };
		case 2: return { { 1 } };
		case 3: return { { 1, 1 } };
		case 4: return { { 1, 1, 1 }, { 1, 2 } };
		case 5: return { { 1, 2, 1 }, { 1, 1, 1, 1 } };
		case 6: return { { 1, 2, 2 }, { 2, 2, 1 } };
		case 7: return { { 1, 2, 2, 1 }, { 1, 2, 1, 2 }, { 2, 2, 2 } };
		case 8: return { { 1, 2, 2, 2 }, { 2, 2, 2, 1 } };
		case 9: return { { 1, 2, 2, 2, 1 } };
		default:
		{
			std::vector<uint8_t> p;
			size_t rem = starterCount - 1;
			if (rem > 0) { p.push_back(1); --rem; }
			while (rem >= 2) { p.push_back(2); rem -= 2; }
			if (rem > 0) p.push_back(static_cast<uint8_t>(rem));
			return { p };
		}
		}
	}

	void EnsureValidStrikesForStarters(RoomRulesConfig& cfg)
	{
		const auto patterns = ValidStrikePatternsForCount(cfg.starters.size());
		for (const auto& p : patterns)
		{
			if (p == cfg.strikes)
				return;
		}
		cfg.strikes = patterns.front();
	}

	std::string ComputeRoomRulesSignature(const BrawlOnlineCore::RoomSnapshot& room)
	{
		std::string s;
		s.reserve(192);
		s += std::to_string(room.rules.valid ? 1 : 0) + ":" +
		     std::to_string(room.rules.style) + ":" +
		     std::to_string(room.rules.stocks) + ":" +
		     std::to_string(room.rules.timeMinutes) + ":" +
		     std::to_string(room.rules.damageRatio) + ":" +
		     std::to_string(room.rules.teamAttack ? 1 : 0) + ":" +
		     std::to_string(room.rules.pauseNormal ? 1 : 0) + ":" +
		     std::to_string(room.rules.itemFrequency) + ":" +
		     std::to_string(room.rules.hazards ? 1 : 0) + ":" +
		     std::to_string(room.rules.scoreDisplay ? 1 : 0) + ":" +
		     std::to_string(room.rules.damageGauge ? 1 : 0) + ":" +
		     std::to_string(room.rules.stockControl ? 1 : 0) + "|";
		s += room.ruleset.code + ":" + std::to_string(room.ruleset.bestOf) + ":" +
		     room.ruleset.stageChoice + ":" + std::to_string(room.ruleset.bans) + ":" +
		     std::to_string(room.ruleset.dsr ? 1 : 0) + ":" +
		     std::to_string(room.ruleset.alternateStages ? 1 : 0) + "|";
		for (uint16_t id : room.ruleset.starters) s += std::to_string(id) + ",";
		s += "|";
		for (uint16_t id : room.ruleset.counterpicks) s += std::to_string(id) + ",";
		s += "|";
		for (uint8_t k : room.ruleset.strikes) s += std::to_string(k) + ",";
		return s;
	}

	void SyncGuestRulesFromRoomSnapshot(const BrawlOnlineCore::RoomSnapshot& room, bool allowToast)
	{
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!room.inRoom || mockActive || room.isHost)
			return;
		const bool hasAnyRuleset = !room.ruleset.code.empty() || !room.ruleset.starters.empty() ||
		                           room.ruleset.bestOf > 0 || !room.ruleset.stageChoice.empty();
		if (!room.rules.valid && !hasAnyRuleset)
			return;
		const std::string sig = ComputeRoomRulesSignature(room);
		bool fireToast = false;
		{
			std::lock_guard lk(g_mtx);
			if (room.rules.valid)
			{
				g_roomRules.style = room.rules.style;
				g_roomRules.stocks = room.rules.stocks;
				g_roomRules.timeMinutes = room.rules.timeMinutes;
				g_roomRules.damageRatio = room.rules.damageRatio;
				g_roomRules.teamAttack = room.rules.teamAttack;
				g_roomRules.pauseNormal = room.rules.pauseNormal;
				g_roomRules.itemFrequency = room.rules.itemFrequency;
				g_roomRules.hazards = room.rules.hazards;
				g_roomRules.scoreDisplay = room.rules.scoreDisplay;
				g_roomRules.damageGauge = room.rules.damageGauge;
				g_roomRules.stockControl = room.rules.stockControl;
			}
			if (hasAnyRuleset)
			{
				const uint8_t bo = room.ruleset.bestOf;
				g_roomRules.bestOf = (bo == 3 || bo == 5 || bo == 7) ? bo : 1u;
				if (!room.ruleset.stageChoice.empty())
					g_roomRules.stageChoice = StageChoiceFromWire(room.ruleset.stageChoice);
				g_roomRules.bans = room.ruleset.bans;
				g_roomRules.dsr = room.ruleset.dsr;
				g_roomRules.alternateStages = room.ruleset.alternateStages;
				if (!room.ruleset.strikes.empty())
					g_roomRules.strikes = room.ruleset.strikes;
				if (!room.ruleset.starters.empty())
					g_roomRules.starters = room.ruleset.starters;
				if (!room.ruleset.counterpicks.empty() || !room.ruleset.starters.empty())
					g_roomRules.counterpicks = room.ruleset.counterpicks;
				if (!room.ruleset.code.empty())
					g_roomRules.rulesetCode = room.ruleset.code;
				if (!room.ruleset.name.empty())
					g_roomRules.rulesetName = room.ruleset.name;
			}
			if (g_rulesSigInitialized && allowToast && sig != g_lastSyncedRulesSig)
			{
				g_roomRulesToast = "Host changed the rules";
				g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				fireToast = true;
			}
			g_lastSyncedRulesSig = sig;
			g_rulesSigInitialized = true;
		}
		if (fireToast)
			g_pendingCssSfx.store(1u, std::memory_order_release);
	}

	void RefreshAvailableRulesets()
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		const auto list = BrawlOnlineCore::RoomGetRulesetList();
		const auto rm = GetEffectiveRoomSnapshot();
		std::lock_guard lk(g_mtx);
		g_availableRulesets = list;
		if (!rm.ruleset.code.empty())
		{
			for (int i = 0; i < static_cast<int>(g_availableRulesets.size()); ++i)
			{
				if (g_availableRulesets[i].code == rm.ruleset.code)
				{
					g_selectedRulesetIdx = i;
					break;
				}
			}
		}
		else if (!g_availableRulesets.empty())
		{
			g_selectedRulesetIdx = std::clamp(g_selectedRulesetIdx, 0, static_cast<int>(g_availableRulesets.size()) - 1);
		}
		else
		{
			g_selectedRulesetIdx = 0;
		}
	}

	void PushRoomRulesToWire(const RoomRulesConfig& cfg, bool pushStages, bool pushFormat)
	{
		bool sendWire = false;
		{
			std::lock_guard lk(g_mtx);
			sendWire = g_inRoomSessionMode && !g_mockRoomActive;
		}
		if (!sendWire || !BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		const auto rm = BrawlOnlineCore::GetRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			return;
		BrawlOnlineCore::RoomRulesSnapshot wr{};
		wr.valid = true;
		wr.style = cfg.style;
		wr.stocks = cfg.stocks;
		wr.timeMinutes = cfg.timeMinutes;
		wr.damageRatio = cfg.damageRatio;
		wr.teamAttack = cfg.teamAttack;
		wr.pauseNormal = cfg.pauseNormal;
		wr.itemFrequency = cfg.itemFrequency;
		wr.hazards = cfg.hazards;
		wr.scoreDisplay = cfg.scoreDisplay;
		wr.damageGauge = cfg.damageGauge;
		wr.stockControl = cfg.stockControl;
		BrawlOnlineCore::RoomSetRules(wr);
		BrawlOnlineCore::RoomSetBestOf(cfg.bestOf == 1u ? 0u : cfg.bestOf);
		if (pushFormat)
		{
			RoomRulesConfig fixed = cfg;
			EnsureValidStrikesForStarters(fixed);
			BrawlOnlineCore::RoomSetFormat(StageChoiceToWire(fixed.stageChoice), fixed.strikes,
				fixed.bans, fixed.dsr, fixed.alternateStages);
		}
		if (pushStages)
		{
			BrawlOnlineCore::RoomSetStages(cfg.starters, cfg.counterpicks, StageChoiceToWire(cfg.stageChoice));
		}
	}


	void WriteStageMask16(uint32_t baseVa, const std::vector<uint16_t>& ids) noexcept
	{
		if (!IsGuestWritable(baseVa, 16u))
			return;
		uint8_t* ptr = memory_getPointerFromVirtualOffset(baseVa);
		Rollback::EnsureWritable(ptr, 16u);
		std::memset(ptr, 0, 16u);
		for (uint16_t id : ids)
		{
			if (id >= 128u)
				continue;
			const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
			const uint32_t cur = ReadBE32(baseVa + wordOff);
			WriteBE32(baseVa + wordOff, cur | (1u << (id & 31u)));
		}
	}

	std::vector<uint16_t> ReadStageMask16(uint32_t baseVa)
	{
		std::vector<uint16_t> out;
		if (!memory_isAddressRangeAccessible(baseVa, 16u))
			return out;
		for (const auto& entry : GetStageCatalog())
		{
			const uint16_t id = entry.stageId;
			if (id >= 128u)
				continue;
			const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
			const uint32_t cur = ReadBE32(baseVa + wordOff);
			if (cur & (1u << (id & 31u)))
				out.push_back(id);
		}
		return out;
	}

	uint8_t RoomStageChoiceToNative(uint8_t sc) noexcept
	{
		switch (sc)
		{
		case 2:  return 2u; // StageStrike
		case 3:  return 1u; // Random
		case 4:  return 3u; // AnyonePicks
		default: return 0u; // LoserPicks (0 or 1)
		}
	}

	uint8_t NativeStageChoiceToRoom(uint8_t n) noexcept
	{
		switch (n)
		{
		case 1:  return 3u; // Random
		case 2:  return 2u; // StageStrike
		case 3:  return 4u; // AnyonePicks
		default: return 0u; // LoserPicks
		}
	}

	void WriteRoomRulesToAppState(const RoomRulesConfig& cfg) noexcept
	{
		const uint8_t boRow = (cfg.bestOf >= 5u) ? 2u : ((cfg.bestOf == 3u) ? 1u : 0u);
		const uint8_t scRow = RoomStageChoiceToNative(cfg.stageChoice);
		const uint8_t dsrRow = cfg.dsr ? 1u : 0u;
		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, static_cast<uint8_t>(cfg.style % 3u));
			WriteU8(r + 0x01u, cfg.timeMinutes);
			WriteU8(r + 0x02u, cfg.stocks);
			WriteU8(r + 0x03u, boRow); // repurposed CustomFighters row: 0=FreePlay, 1=Bo3, 2=Bo5
			WriteU8(r + 0x04u, cfg.damageRatio);
			WriteU8(r + 0x05u, scRow); // Stage Choice: 0=LoserPicks, 1=Random, 2=StageStrike, 3=AnyonePicks
			WriteU8(r + 0x06u, dsrRow); // repurposed Handicap row: 0=Off, 1=DSR
			WriteU8(r + 0x0Au, cfg.timeMinutes);
			WriteU8(r + 0x0Bu, cfg.teamAttack ? 1u : 0u);
			WriteU8(r + 0x0Cu, cfg.pauseNormal ? 1u : 0u);
			WriteU8(r + 0x0Du, cfg.scoreDisplay ? 1u : 0u);
			WriteU8(r + 0x0Fu, cfg.damageGauge ? 1u : 0u);
			WriteU8(r + 0x10u, 0xFFu);
		}
		WriteU8(kVaAppState + 0xE4u, std::min<uint8_t>(cfg.itemFrequency, 3u));
		WriteStageMask16(kVaAppState + 0xF4u, cfg.starters);
		WriteStageMask16(kVaAppState + 0x104u, cfg.counterpicks);
	}

	void SetNativeRuleMsbtOverrides()
	{
		ClearMsbtOverride("MmelRule_2");
		ClearMsbtOverride("MmelRule_3");
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelChara_9");
		ClearMsbtOverride("MmelChara_10");
	}

	void ClearNativeRuleMsbtOverrides()
	{
	}

	void PrepareAndEnterNativeRules()
	{
		RoomRulesConfig cfg{};
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			g_onCssLive = false;
		}
		WriteRoomRulesToAppState(cfg);
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		SetNativeRuleMsbtOverrides();
	}


	// ---- Native Smash 4 Rules, Stage Switch & Item Switch hooks (RuleSequenceScene) ----
	bool IsRoomModeActive() noexcept
	{
		std::lock_guard lk(g_mtx);
		return g_inRoomSessionMode && g_onlineCssSession;
	}

	PoyoBridge::GuestHookAction HookRuleGuestNoWrite(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleGuestBlockEdit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewIsRowEditable(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Always unlock More Rules (page 0, row 9) and Random Stage Switch (page 1, row 8) in Online Room Rules,
		// even on fresh save files that haven't unlocked all single-player stages!
		if (IsRoomModeActive())
		{
			const uint32_t page = ctx.gpr[5];
			const uint32_t row = ctx.gpr[6];
			if ((page == 0u && row == 9u) || (page == 1u && row == 8u))
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		PrepareAndEnterNativeRules();
		const uint32_t ruleThis = ctx.gpr[3];
		if (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x142u, 2u))
		{
			WriteU8(ruleThis + 0x140u, 1u); // Unlock More Rules
			WriteU8(ruleThis + 0x141u, 1u); // Unlock Random Stage Switch
		}
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewRuleScene";
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::onSetupLayout entered (More Rules + Stage Switch unlocked)");
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewExitScene(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t ruleThis = ctx.gpr[3];
		const uint32_t exitMode = (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x138u, 4u))
			? ReadBE32(ruleThis + 0x138u) : 1u;
		const bool stayingInRuleSubmenu = (exitMode == 2u || exitMode == 3u);
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				cfg = g_roomRules;
				if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x11u))
				{
					const uint32_t r = kVaAppState + kAppRuleLiveOff;
					cfg.style = static_cast<uint8_t>(ReadU8(r + 0x00u) % 3u);
					cfg.timeMinutes = std::min<uint8_t>(ReadU8(r + 0x01u), 99u);
					cfg.stocks = std::clamp<uint8_t>(ReadU8(r + 0x02u), 1u, 99u);
					const uint8_t boRow = ReadU8(r + 0x03u);
					cfg.bestOf = (boRow >= 2u) ? 5u : ((boRow == 1u) ? 3u : 1u);
					cfg.damageRatio = std::clamp<uint8_t>(ReadU8(r + 0x04u), 5u, 20u);
					cfg.stageChoice = NativeStageChoiceToRoom(ReadU8(r + 0x05u));
					cfg.dsr = (ReadU8(r + 0x06u) != 0u);
					cfg.teamAttack = (ReadU8(r + 0x0Bu) != 0u);
					cfg.pauseNormal = (ReadU8(r + 0x0Cu) != 0u);
					cfg.scoreDisplay = (ReadU8(r + 0x0Du) != 0u);
					cfg.damageGauge = (ReadU8(r + 0x0Fu) != 0u);
				}
				EnsureValidStrikesForStarters(cfg);
				g_roomRules = cfg;
				g_cssMsbtRefreshPending = true;
			}
			// Reset repurposed rows so Customs/Handicap/StageChoice never leak into matches!
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				WriteU8(kVaAppState + off + 0x03u, 0u);
				WriteU8(kVaAppState + off + 0x05u, 0u);
				WriteU8(kVaAppState + off + 0x06u, 0u);
			}
			PushRoomRulesToWire(cfg, false, true);
		}
		else
		{
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				WriteU8(kVaAppState + off + 0x03u, 0u);
				WriteU8(kVaAppState + off + 0x05u, 0u);
				WriteU8(kVaAppState + off + 0x06u, 0u);
			}
			std::lock_guard lk(g_mtx);
			g_cssMsbtRefreshPending = true;
		}
		if (!stayingInRuleSubmenu)
		{
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			ClearNativeRuleMsbtOverrides();
			UpdateOnlineCssMsbtOverrides();
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::exit_scene synced room rules (isHost={}, exitMode={})",
			rm.isHost ? 1 : 0, exitMode);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleStageSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		std::vector<uint16_t> starters, counterpicks;
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewStageSwitchScene";
			starters = g_roomRules.starters;
			counterpicks = g_roomRules.counterpicks;
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onSetupLayout entered ({} starters, {} counterpicks)",
			starters.size(), counterpicks.size());
		WriteStageMask16(kVaAppState + 0xF4u, starters);
		WriteStageMask16(kVaAppState + 0x104u, counterpicks);
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			WriteU8(ctx.gpr[3] + 0x1DCu, 1u);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleStageSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			auto starters = ReadStageMask16(kVaAppState + 0xF4u);
			auto counterpicks = ReadStageMask16(kVaAppState + 0x104u);
			if (starters.empty())
				starters.push_back(1u); // Battlefield fallback
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				g_roomRules.starters = std::move(starters);
				g_roomRules.counterpicks = std::move(counterpicks);
				EnsureValidStrikesForStarters(g_roomRules);
				cfg = g_roomRules;
			}
			PushRoomRulesToWire(cfg, true, true);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onExit synced ({} starters, {} counterpicks)",
				cfg.starters.size(), cfg.counterpicks.size());
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleItemSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		uint8_t itemFreq = 0u;
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewItemSwitchScene";
			itemFreq = std::min<uint8_t>(g_roomRules.itemFrequency, 3u);
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onSetupLayout entered");
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			WriteU8(ctx.gpr[3] + 0x1A8u, 1u);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleItemSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			const uint8_t itemFreq = std::min<uint8_t>(ReadU8(kVaAppState + 0xE4u), 3u);
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				g_roomRules.itemFrequency = itemFreq;
				cfg = g_roomRules;
			}
			PushRoomRulesToWire(cfg, false, false);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onExit synced itemFreq={}",
				static_cast<unsigned>(itemFreq));
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void SetRoomRulesTab(int tab)
	{
		std::lock_guard lk(g_mtx);
		g_roomRulesTab = (tab % 6 + 6) % 6;
		g_roomRulesCursor = 0;
	}

	void SetStageSwitchCursor(int idx)
	{
		const int count = static_cast<int>(GetStageCatalog().size());
		if (count <= 0)
			return;
		std::lock_guard lk(g_mtx);
		g_roomStageSwitchCursor = std::clamp(idx, 0, count - 1);
	}

	void ToggleStageSwitchEntry(uint16_t stageId)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		RoomRulesConfig cfg{};
		bool refused = false;
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			auto stIt = std::find(cfg.starters.begin(), cfg.starters.end(), stageId);
			auto cpIt = std::find(cfg.counterpicks.begin(), cfg.counterpicks.end(), stageId);
			// Cycle: OFF -> ON (counterpick) -> STR (starter) -> OFF
			if (stIt != cfg.starters.end())
			{
				if (cfg.starters.size() <= 1u)
				{
					g_roomRulesToast = "At least 1 starter required";
					g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					refused = true;
				}
				else
				{
					cfg.starters.erase(stIt);
				}
			}
			else if (cpIt != cfg.counterpicks.end())
			{
				cfg.counterpicks.erase(cpIt);
				cfg.starters.push_back(stageId);
			}
			else
			{
				cfg.counterpicks.push_back(stageId);
			}
			if (!refused)
			{
				EnsureValidStrikesForStarters(cfg);
				g_roomRules = cfg;
			}
		}
		if (refused)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, true, true);
	}

	void SelectRulesetByIndex(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		std::string code;
		{
			std::lock_guard lk(g_mtx);
			if (g_availableRulesets.empty())
				return;
			const int n = static_cast<int>(g_availableRulesets.size());
			g_selectedRulesetIdx = (idx % n + n) % n;
			code = g_availableRulesets[g_selectedRulesetIdx].code;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && !code.empty() && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetRuleset(code);
	}

	void TriggerRoomSetAction(bool resume)
	{
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetAction(resume);
		g_pendingCssSfx.store(1u, std::memory_order_release);
	}

	void TriggerRoomBarButton(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (idx == 0)
		{
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
		else if (idx == 1)
		{
			if ((!rm.inRoom || rm.isHost) && rm.roomStatus == 0)
			{
				RoomCycleTeamsMode();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 2)
		{
			if (!rm.inRoom || rm.isHost)
			{
				RoomCycleVisibility();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 3)
		{
			const int ls = (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size())) ? rm.localSlot : 0;
			if (ls >= 0 && ls < static_cast<int>(rm.slots.size()))
			{
				RoomSetSitOut(ls, !rm.slots[ls].sittingOut);
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
	}

	void SetRoomRules(const RoomRulesConfig& rules)
	{
		RoomRulesConfig fixed = rules;
		EnsureValidStrikesForStarters(fixed);
		{
			std::lock_guard lk(g_mtx);
			g_roomRules = fixed;
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		PushRoomRulesToWire(fixed, true, true);
	}

	void CycleRoomRuleRow(int row, int delta)
	{
		int tab = 0;
		RoomRulesConfig cfg{};
		{
			std::lock_guard lk(g_mtx);
			tab = g_roomRulesTab;
			cfg = g_roomRules;
		}
		if (tab == 5) // LOCAL tab: Input Delay 0..9f (always editable by both host & guest!)
		{
			if (row == 0)
				Rollback::SetUserInputDelay(std::clamp(Rollback::GetEffectiveInputDelay() + delta, 0, 9));
			return;
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		static constexpr uint8_t kBo[] = { 1, 3, 5, 7 };
		auto cycleBo = [&](uint8_t curBo) -> uint8_t {
			int idx = 0;
			for (int i = 0; i < 4; ++i) if (kBo[i] == curBo) idx = i;
			return kBo[(idx + delta + 4) % 4];
		};

		bool pushStages = false;
		bool pushFormat = false;
		if (tab == 0) // RULES tab
		{
			if (row == 0) // Ruleset
			{
				int nextIdx = 0;
				{
					std::lock_guard lk(g_mtx);
					nextIdx = g_selectedRulesetIdx + delta;
				}
				SelectRulesetByIndex(nextIdx);
				return;
			}
			else if (row == 1) // Style: 0=Time, 1=Stock, 2=Coin
				cfg.style = static_cast<uint8_t>((static_cast<int>(cfg.style) + delta + 3) % 3);
			else if (row == 2) // Stocks: 1..99
			{
				int v = static_cast<int>(cfg.stocks) + delta;
				if (v < 1) v = 99;
				else if (v > 99) v = 1;
				cfg.stocks = static_cast<uint8_t>(v);
			}
			else if (row == 3) // Time Limit: 0=Inf, 1..99
			{
				int v = static_cast<int>(cfg.timeMinutes) + delta;
				if (v < 0) v = 99;
				else if (v > 99) v = 0;
				cfg.timeMinutes = static_cast<uint8_t>(v);
			}
			else if (row == 4) // Team Attack
				cfg.teamAttack = !cfg.teamAttack;
			else if (row == 5) // Set Format: Free Play(1)/Bo3(3)/Bo5(5)/Bo7(7)
			{
				cfg.bestOf = cycleBo(cfg.bestOf);
				pushFormat = true;
			}
			else if (row == 6 && rm.set.active) // Set Action
			{
				TriggerRoomSetAction(rm.set.paused && rm.set.canResume);
				return;
			}
		}
		else if (tab == 1) // MORE RULES tab
		{
			if (row == 0) // Damage Ratio: 5..20 (0.5x..2.0x)
				cfg.damageRatio = static_cast<uint8_t>(std::clamp(static_cast<int>(cfg.damageRatio) + delta, 5, 20));
			else if (row == 1) // Pause: Hold/Off vs Normal
				cfg.pauseNormal = !cfg.pauseNormal;
			else if (row == 2) // Score Display
				cfg.scoreDisplay = !cfg.scoreDisplay;
			else if (row == 3) // Damage Gauge
				cfg.damageGauge = !cfg.damageGauge;
			else if (row == 4) // Stock Control
				cfg.stockControl = !cfg.stockControl;
		}
		else if (tab == 2) // MATCH SETUP tab
		{
			if (row == 0) // Set Format
			{
				cfg.bestOf = cycleBo(cfg.bestOf);
				pushFormat = true;
			}
			else if (row == 1) // Stage Choice: 0..4
			{
				cfg.stageChoice = static_cast<uint8_t>((static_cast<int>(cfg.stageChoice) + delta + 5) % 5);
				pushStages = true;
				pushFormat = true;
			}
			else if (row == 2) // Bans: 0..3
			{
				cfg.bans = static_cast<uint8_t>((static_cast<int>(cfg.bans) + delta + 4) % 4);
				pushFormat = true;
			}
			else if (row == 3) // DSR
			{
				cfg.dsr = !cfg.dsr;
				pushFormat = true;
			}
			else if (row == 4) // Strike Pattern (dynamic per starter count)
			{
				const auto patterns = ValidStrikePatternsForCount(cfg.starters.size());
				if (!patterns.empty())
				{
					int idx = 0;
					for (int i = 0; i < static_cast<int>(patterns.size()); ++i)
						if (patterns[i] == cfg.strikes) idx = i;
					idx = (idx + delta + static_cast<int>(patterns.size())) % static_cast<int>(patterns.size());
					cfg.strikes = patterns[idx];
					pushFormat = true;
				}
			}
			else if (row == 5) // Alternate Stages
			{
				cfg.alternateStages = !cfg.alternateStages;
				pushFormat = true;
			}
		}
		else if (tab == 3) // STAGE SWITCH tab
		{
			const auto& cat = GetStageCatalog();
			if (row >= 0 && row < static_cast<int>(cat.size()))
				ToggleStageSwitchEntry(cat[row].stageId);
			return;
		}
		else if (tab == 4) // ITEMS tab
		{
			if (row == 0) // Item Frequency: 0..5
				cfg.itemFrequency = static_cast<uint8_t>((static_cast<int>(cfg.itemFrequency) + delta + 6) % 6);
			else if (row == 1) // Hazards
				cfg.hazards = !cfg.hazards;
		}
		{
			std::lock_guard lk(g_mtx);
			g_roomRules = cfg;
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, pushStages, pushFormat);
	}


	void SetRoomBarFocus(bool focused, int idx)
	{
		std::lock_guard lk(g_mtx);
		g_roomBarFocused = focused;
		if (focused)
			g_roomBarFocusIdx = std::clamp(idx, 0, 7);
		g_roomKickHoldFrames = 0;
		g_roomKickHoldSlot = -1;
	}


} // namespace Smash4Online
