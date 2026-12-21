#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	std::string FormatSssHeaderText(const BrawlOnlineCore::StageSetupView& ss)
	{
		if (!ss.active)
			return "Stage Select";
		if (ss.decidedStage != 0xFFFF)
			return "Stage selected!";
		char buf[64]{};
		const char* actor = (ss.actorSlot == 1) ? "P2" : "P1";
		if (ss.type == BrawlOnlineCore::StageStepType::Strike)
		{
			if (ss.myTurn)
			{
				const char* verb = ss.isStriking ? "Strike" : "Ban";
				const char* noun = ss.isStriking ? ((ss.count == 1) ? "starter" : "starters")
				                                 : ((ss.count == 1) ? "stage" : "stages");
				std::snprintf(buf, sizeof(buf), "%s: %s %u %s (%us)",
					actor, verb, static_cast<unsigned>(ss.count), noun, static_cast<unsigned>(ss.seconds));
			}
			else
			{
				const char* verb = ss.isStriking ? "strike" : "ban";
				std::snprintf(buf, sizeof(buf), "Wait for %s to %s (%us)",
					actor, verb, static_cast<unsigned>(ss.seconds));
			}
		}
		else if (ss.type == BrawlOnlineCore::StageStepType::Pick)
		{
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: Counterpick stage (%us)", actor, static_cast<unsigned>(ss.seconds));
			else
				std::snprintf(buf, sizeof(buf), "Wait for %s to pick (%us)", actor, static_cast<unsigned>(ss.seconds));
		}
		else
		{
			std::snprintf(buf, sizeof(buf), "Stage Select");
		}
		return std::string(buf);
	}

	bool IsStageInList(const std::vector<uint8_t>& list, uint8_t stageId) noexcept
	{
		return std::find(list.begin(), list.end(), stageId) != list.end();
	}


	void RefreshStageIconLocks(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis) noexcept
	{
		(void)sssThis;
		if (!g_hasLumenMcGetChild || !g_hasLumenMcSetLabel || !g_hasLumenMcGotoAndStop || !g_hasLumenMcReleaseHandle)
			return;
		if (!memory_isAddressRangeAccessible(kVaLockHandleScratch, 8))
			return;
		uint32_t gridPtr = 0;
		{
			std::lock_guard lk(g_mtx);
			gridPtr = g_sssIconGridPtr;
		}
		if (gridPtr < 0x10000000u || !memory_isAddressRangeAccessible(gridPtr + 44u, 8))
			return;
		const uint32_t begin = ReadBE32(gridPtr + 44u);
		const uint32_t end = ReadBE32(gridPtr + 48u);
		if (begin < 0x10000000u || end <= begin || (end - begin) > 128u * 16u || ((end - begin) % 16u) != 0u)
			return;

		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		for (uint32_t entry = begin; entry < end; entry += 16u)
		{
			if (!memory_isAddressRangeAccessible(entry, 16u))
				break;
			const uint8_t uiStageId = ReadU8(entry);
			const bool isLegal = ss.active && IsStageInList(ss.selectable, uiStageId);
			std::memset(memory_getPointerFromVirtualOffset(kVaLockHandleScratch), 0, 8);
			PoyoBridge::CallGuest(ctx, kVaLumenMcGetChild, entry + 4u, kVaLockHandleScratch, kVaStrLock);
			if (ReadBE32(kVaLockHandleScratch) != 0u)
			{
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, kVaLockHandleScratch, isLegal ? kVaStrOff : kVaStrOn);
				PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, kVaLockHandleScratch);
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaLockHandleScratch, 2u);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}


	std::string FormatSssBarTitle(const BrawlOnlineCore::StageSetupView& ss)
	{
		if (!ss.active)
			return "Stage Select";
		if (ss.decidedStage != 0xFFFF)
			return "Stage Selected!";
		uint32_t gameNum = 1u;
		uint16_t w0 = 0u, w1 = 0u;
		std::string f0, f1;
		{
			std::lock_guard lk(g_mtx);
			gameNum = std::max<uint32_t>(1u, g_activeGameNumber);
			w0 = g_setWins[0];
			w1 = g_setWins[1];
			if (g_activeSetup.players[0].active && g_activeSetup.players[0].fighterId != 0xFFu)
				f0 = Smash4FighterName(g_activeSetup.players[0].fighterId);
			if (g_activeSetup.players[1].active && g_activeSetup.players[1].fighterId != 0xFFu)
				f1 = Smash4FighterName(g_activeSetup.players[1].fighterId);
		}
		char buf[96]{};
		const char* actor = (ss.actorSlot == 1) ? "P2" : "P1";
		if (ss.type == BrawlOnlineCore::StageStepType::Strike)
		{
			const char* verb = ss.isStriking ? "Strike" : "Ban";
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: %s %u (%us) | G%u %u-%u",
					actor, verb, static_cast<unsigned>(ss.count), static_cast<unsigned>(ss.seconds),
					gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
			else
				std::snprintf(buf, sizeof(buf), "Wait: %s %s %u (%us) | G%u %u-%u",
					actor, verb, static_cast<unsigned>(ss.count), static_cast<unsigned>(ss.seconds),
					gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
		}
		else if (ss.type == BrawlOnlineCore::StageStepType::Pick)
		{
			if (ss.myTurn)
				std::snprintf(buf, sizeof(buf), "%s: Counterpick (%us) | G%u %u-%u",
					actor, static_cast<unsigned>(ss.seconds),
					gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
			else
				std::snprintf(buf, sizeof(buf), "Wait: %s Pick (%us) | G%u %u-%u",
					actor, static_cast<unsigned>(ss.seconds),
					gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
		}
		else
		{
			std::snprintf(buf, sizeof(buf), "Stage Select | G%u %u-%u",
				gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
		}
		std::string out(buf);
		if (!f0.empty() && !f1.empty() && out.size() + f0.size() + f1.size() + 7u <= 54u)
			out += " | " + f0 + " v " + f1;
		return out;
	}

	void UpdateSssHeaderNative(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis, const BrawlOnlineCore::StageSetupView& ss) noexcept
	{
		const std::string title = FormatSssBarTitle(ss);
		const std::string timer = (ss.active && ss.decidedStage == 0xFFFF) ? (std::to_string(ss.seconds) + "s") : "1v1";
		const uint32_t titleVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot, title);
		const uint32_t timerVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot + 1u, timer);
		SetMsbtOverride("MmelStage_55", title);
		SetMsbtOverride("MmelRule_36", timer);

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];

		uint32_t hdrDoc = 0;
		uint32_t hdrTextId = 0;
		{
			std::lock_guard lk(g_mtx);
			hdrDoc = g_sssHeaderDoc;
			hdrTextId = g_sssHeaderTextId;
		}
		if (hdrDoc >= 0x10000000u && titleVa != 0u && memory_isAddressRangeAccessible(hdrDoc, 16))
			PoyoBridge::CallGuest(ctx, 0x028954F4u, hdrDoc, hdrTextId, titleVa);

		if (g_hasLumenSetTextUtf16BySlot && timerVa != 0u && sssThis >= 0x10000000u &&
		    memory_isAddressRangeAccessible(sssThis + 0x214u, 4))
		{
			const uint32_t titleGroup = ReadBE32(sssThis + 0x214u);
			if (titleGroup >= 0x10000000u && memory_isAddressRangeAccessible(titleGroup + 0x2Cu, 4))
			{
				const uint32_t lumen = ReadBE32(titleGroup + 0x2Cu);
				if (lumen >= 0x10000000u)
					PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, lumen, 30u, timerVa);
			}
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}

	void FinishOnlineStageStrike(uint16_t decidedStage)
	{
		if (!g_inOnlineStageStrike.exchange(false, std::memory_order_acq_rel))
			return;
		// Courtesy burst before closing UDP socket so the peer never misses the final deciding strike!
		for (int k = 0; k < 3; ++k)
			SendS4ssPacket();
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLocksDirty.store(false, std::memory_order_release);
		// CRITICAL: Always close "S4SS" UDP socket BEFORE GekkoNet binds ho.localPort!
		CloseS4ssSocket();
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		ClearMsbtOverride("MmelStage_49");
		ClearMsbtOverride("MmelStage_50");
		ClearMsbtOverride("MmelStage_51");
		ClearMsbtOverride("MmenButton_cmn_16");
		ClearMsbtOverride("MmenButton_cmn_19");

		bool hasHo = false;
		BrawlOnlineCore::MatchHandover ho{};
		MatchSetup setup{};
		const auto ssNow = BrawlOnlineCore::StageSetupCurrent();
		{
			std::lock_guard lk(g_mtx);
			hasHo = g_hasPendingNetHandover;
			if (hasHo)
			{
				ho = g_pendingNetHandover;
				g_hasPendingNetHandover = false;
				g_activeHandover = ho;
				g_hasActiveHandover = true;
			}
			g_activeSetup.stageId = static_cast<uint8_t>(decidedStage);
			if (!ssNow.alternateStages)
				g_activeSetup.stageForm = 0u;
			setup = g_activeSetup;
		}
		cemuLog_log(LogType::Force, "[Smash4Online] Stage Strike COMPLETE -> decidedStage={} [{}] (hasNetHandover={}) — launching match!",
			decidedStage, Smash4StageShortName(static_cast<uint8_t>(decidedStage)), hasHo ? 1 : 0);

		if (hasHo)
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
				cemuLog_log(LogType::Force, "[Smash4Online] Post-strike netplay configure failed: {}", *err);
				BrawlOnlineCore::NotifyMatchSessionEnded();
				g_state.store(State::LocalCssIdle, std::memory_order_release);
				return;
			}
		}
		RequestMatchLaunch(setup);
	}

	PoyoBridge::GuestHookAction HookStageSelectCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const bool striking = g_inOnlineStageStrike.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			++g_stageSelectCtorHits;
			g_lastObservedStageId = ReadU8(kVaCssSelectionBlock + kCssStageBlockOff);
			g_sssSceneThis = ctx.gpr[3];
			g_sssLastHeaderText.clear();
			g_sssDumpedStageTable = false;
			g_sssBottomBarHiddenCount = 0u;
			if (striking)
				g_currentScene = "StageSelectScene";
		}
		if (striking)
		{
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			SetMsbtOverride("MmelStage_55", FormatSssBarTitle(ss));
			SetMsbtOverride("MmelRule_36", std::to_string(ss.seconds) + "s");
			g_sssLocksDirty.store(true, std::memory_order_release);
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] StageSelectScene::ctor (0x0223FE40) entered (hits={}, striking={})",
			g_stageSelectCtorHits, striking ? 1 : 0);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookEnterState2(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		cemuLog_log(LogType::Force, "[Smash4Online] EnterState2_StageSelect (0x02176FF0) entered (seqThis=0x{:08x}, striking={})",
			ctx.gpr[3], g_inOnlineStageStrike.load(std::memory_order_acquire) ? 1 : 0);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookShouldEnterStageSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			ctx.gpr[3] = 1u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageIconGridSetup(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t gridPtr = ctx.gpr[3];
		const uint32_t vecPtr = ctx.gpr[6];
		{
			std::lock_guard lk(g_mtx);
			g_sssIconGridPtr = gridPtr;
		}
		if (vecPtr >= 0x10000000u && memory_isAddressRangeAccessible(vecPtr + 4u, 8))
		{
			const uint32_t begin = ReadBE32(vecPtr + 4u);
			const uint32_t end = ReadBE32(vecPtr + 8u);
			if (begin >= 0x10000000u && end > begin && (end - begin) <= 128u)
			{
				std::string ids;
				for (uint32_t i = 0; i < (end - begin); ++i)
				{
					if (i) ids += ",";
					ids += std::to_string(ReadU8(begin + i));
				}
				cemuLog_log(LogType::Force, "[Smash4Online] StageIconGrid::setupIcons (grid=0x{:08x} n={}) uiStageIds: [{}]",
					gridPtr, end - begin, ids);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageParamGetMaxPlayers(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t uiStageId = ctx.gpr[4];
		if (g_logMsbtLabels)
		{
			std::lock_guard lk(g_mtx);
			if (g_sssLoggedMaxPIds.size() < 80 && g_sssLoggedMaxPIds.insert(uiStageId).second)
				cemuLog_log(LogType::Force, "[Smash4Online] StageParamMgr::getMaxPlayers queried uiStageId={}", uiStageId);
		}
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const bool isLegal = (uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId));
		ctx.gpr[3] = isLegal ? 8u : 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectCanSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t uiStageId = ctx.gpr[4];
		const uint32_t isNormal = ctx.gpr[5]; // verified in sub_022464EC / sub_02245BCC: 1 = Normal, 0 = Omega
		g_s4ssLocalHoverStage.store(static_cast<uint8_t>(uiStageId & 0xFFu), std::memory_order_relaxed);
		g_s4ssLocalIsOmega.store(isNormal == 0u ? 1u : 0u, std::memory_order_relaxed);
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		const bool allowForm = (isNormal != 0u) || ss.alternateStages;
		const bool isDsr = (uiStageId < 256u) && IsStageInList(ss.dsrLocked, static_cast<uint8_t>(uiStageId));
		const bool ok = ss.active && ss.myTurn && allowForm && !isDsr &&
		                (uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId));
		ctx.gpr[3] = ok ? 1u : 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectDecideStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t sssThis = ctx.gpr[3];
		const uint8_t stageId = static_cast<uint8_t>(ctx.gpr[4] & 0xFFu);
		const uint8_t isNormal = static_cast<uint8_t>(ctx.gpr[5] & 0xFFu); // 1 = Normal, 0 = Omega
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (ss.decidedStage != 0xFFFF)
		{
			FinishOnlineStageStrike(ss.decidedStage);
			return PoyoBridge::GuestHookAction::Return;
		}
		const bool allowForm = (isNormal != 0u) || ss.alternateStages;
		const bool isDsr = IsStageInList(ss.dsrLocked, stageId);
		const bool isLegal = ss.myTurn && allowForm && !isDsr && IsStageInList(ss.selectable, stageId);
		if (!isLegal)
		{
			{
				std::lock_guard lk(g_mtx);
				++g_sssIllegalClickRejects;
				if (isDsr)
					SetTransientCssErrorLocked("Locked by DSR", 2);
			}
			cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage REJECTED (stage={} isNormal={} dsr={} myTurn={} rejects={})",
				static_cast<unsigned>(stageId), static_cast<unsigned>(isNormal), isDsr ? 1 : 0, ss.myTurn ? 1 : 0, g_sssIllegalClickRejects);
			PlayUiSfx(ctx, 3u); // error SFX
			return PoyoBridge::GuestHookAction::Return;
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup.stageForm = (isNormal == 0u && ss.alternateStages) ? 1u : 0u;
		}
		if (!BrawlOnlineCore::StageSetupAct(stageId))
		{
			PlayUiSfx(ctx, 3u);
			return PoyoBridge::GuestHookAction::Return;
		}
		SendS4ssPacket();
		PlayUiSfx(ctx, 1u); // confirm SFX
		RefreshStageIconLocks(ctx, sssThis);
		const auto next = BrawlOnlineCore::StageSetupCurrent();
		const std::string title = FormatSssBarTitle(next);
		const std::string timer = (next.active && next.decidedStage == 0xFFFF) ? (std::to_string(next.seconds) + "s") : "1v1";
		UpdateSssHeaderNative(ctx, sssThis, next);
		{
			std::lock_guard lk(g_mtx);
			g_sssLastHeaderText = title;
			g_sssLastTimerText = timer;
		}
		cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage ACCEPTED strike/pick stage={} (remaining={}, decided={})",
			static_cast<unsigned>(stageId), next.selectable.size(), next.decidedStage);
		if (next.decidedStage != 0xFFFF)
			FinishOnlineStageStrike(next.decidedStage);
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookStageSelectBlockCancel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageSelectUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t sssThis = ctx.gpr[3];
		{
			std::lock_guard lk(g_mtx);
			g_sssSceneThis = sssThis;
		}
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::RunOriginal;

		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "StageSelectScene";
		}

		// Hide Smash 4's vanilla bottom bar & "B Go Back (Hold)" button natively on StageSelectScene!
		// Verified against StageSelectScene::onSetupLayout (gen304 shard_0026:17306-17405):
		//   layoutUi = *(sssThis + 0x214);
		//   LayoutWrapper::getMovieClip (0x0309A0B4)(layoutUi, &outHandle, name) -> LumenMC::setVisible(&outHandle, 0) -> release.
		++g_sssBottomBarHiddenCount;
		const bool hideSssNow = (g_sssBottomBarHiddenCount <= 30u || (g_sssBottomBarHiddenCount % 15u) == 0u);
		if (hideSssNow && g_hasLumenMcSetVisible && g_hasLayoutGetMovieClip && g_hasLumenMcReleaseHandle &&
		    sssThis >= 0x10000000u &&
		    memory_isAddressRangeAccessible(kVaSssChildNameScratch, 32u) &&
		    memory_isAddressRangeAccessible(kVaSssHandleScratch, 8u) &&
		    memory_isAddressRangeAccessible(sssThis + 0x214u, 4u))
		{
			const uint32_t layoutUi = ReadBE32(sssThis + 0x214u);
			if (layoutUi >= 0x10000000u)
			{
				const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
				static constexpr const char* kSssHideNames[5] = {
					"btn_group", "btn_group_eight", "btn_group_mymusic",
					"return_btn", "return_btn_2"
				};
				for (const char* name : kSssHideNames)
				{
					char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaSssChildNameScratch));
					std::memset(nmDst, 0, 32u);
					std::strncpy(nmDst, name, 31u);
					std::memset(memory_getPointerFromVirtualOffset(kVaSssHandleScratch), 0, 8u);
					PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, kVaSssHandleScratch, kVaSssChildNameScratch);
					if (ReadBE32(kVaSssHandleScratch) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssHandleScratch, 2u);
				}
				if (g_hasLumenMcGetChildByPath && memory_isAddressRangeAccessible(kVaSssRootHandleScratch, 8u))
				{
					char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaSssChildNameScratch));
					std::memset(nmDst, 0, 32u);
					std::strncpy(nmDst, "title_group", 31u);
					std::memset(memory_getPointerFromVirtualOffset(kVaSssRootHandleScratch), 0, 8u);
					PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, kVaSssRootHandleScratch, kVaSssChildNameScratch);
					if (ReadBE32(kVaSssRootHandleScratch) != 0u)
					{
						static constexpr const char* kRetNames[2] = { "return_btn", "return_btn_2" };
						for (const char* rn : kRetNames)
						{
							std::memset(nmDst, 0, 32u);
							std::strncpy(nmDst, rn, 31u);
							std::memset(memory_getPointerFromVirtualOffset(kVaSssHandleScratch), 0, 8u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaSssHandleScratch, kVaSssRootHandleScratch, kVaSssChildNameScratch);
							if (ReadBE32(kVaSssHandleScratch) != 0u)
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssHandleScratch, 2u);
						}
					}
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssRootHandleScratch, 2u);
				}
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}
		}

		if (PumpS4ssSocket())
		{
			g_sssLocksDirty.store(true, std::memory_order_release);
			g_sssPendingSfx.store(1, std::memory_order_release);
		}
		if ((++g_s4ssFrameTick % 4u) == 0u)
			SendS4ssPacket();

		auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (ss.decidedStage != 0xFFFF)
		{
			FinishOnlineStageStrike(ss.decidedStage);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		// Enforce turn timeout so Stage Select can never deadlock!
		if (ss.myTurn && ss.seconds == 0 && !ss.selectable.empty())
		{
			const uint8_t autoStage = ss.selectable[0];
			if (BrawlOnlineCore::StageSetupAct(autoStage))
			{
				SendS4ssPacket();
				g_sssLocksDirty.store(true, std::memory_order_release);
				g_sssPendingSfx.store(1, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4Online] Stage strike timeout -> auto-acted stage={}", static_cast<unsigned>(autoStage));
				ss = BrawlOnlineCore::StageSetupCurrent();
				if (ss.decidedStage != 0xFFFF)
				{
					FinishOnlineStageStrike(ss.decidedStage);
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
			}
		}

		const int sfx = g_sssPendingSfx.exchange(-1, std::memory_order_acq_rel);
		if (sfx >= 0)
			PlayUiSfx(ctx, static_cast<uint32_t>(sfx));

		if (g_sssLocksDirty.exchange(false, std::memory_order_acq_rel))
			RefreshStageIconLocks(ctx, sssThis);

		const std::string title = FormatSssBarTitle(ss);
		const std::string timer = (ss.active && ss.decidedStage == 0xFFFF) ? (std::to_string(ss.seconds) + "s") : "1v1";
		bool hdrChanged = false;
		{
			std::lock_guard lk(g_mtx);
			if (title != g_sssLastHeaderText || timer != g_sssLastTimerText)
			{
				g_sssLastHeaderText = title;
				g_sssLastTimerText = timer;
				hdrChanged = true;
			}
		}
		if (hdrChanged)
			UpdateSssHeaderNative(ctx, sssThis, ss);

		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void EnterStageSelectForStrike(const MatchSetup& setup, int localPort,
	                               const std::vector<uint16_t>& starters,
	                               const std::vector<uint16_t>& counterpicks,
	                               bool beginSetup)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		if (beginSetup)
		{
			bool inRoom = false;
			RoomRulesConfig rr{};
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				rr = g_roomRules;
			}
			if (inRoom && !rr.starters.empty())
			{
				EnsureValidStrikesForStarters(rr);
				BrawlOnlineCore::StageSetupBeginCustom(localPort, rr.bestOf == 1u ? 0u : rr.bestOf,
					starters.empty() ? rr.starters : starters,
					counterpicks.empty() ? rr.counterpicks : counterpicks,
					rr.strikes, rr.bans, rr.dsr, rr.stageChoice == 4u, rr.alternateStages);
			}
			else
			{
				BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
			}
		}
		if (setup.rankedMode)
			BrawlOnlineCore::RankedOnStageSelect();
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		SetMsbtOverride("MmelStage_55", FormatSssBarTitle(ss));
		SetMsbtOverride("MmelRule_36", std::to_string(ss.seconds) + "s");
		uint32_t hdrSlot = UINT32_MAX;
		{
			std::lock_guard mlk(g_msbtMtx);
			if (auto it = g_msbtOverrides.find("MmelStage_55"); it != g_msbtOverrides.end())
				hdrSlot = it->second.slotIdx;
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = setup;
			g_sssSceneThis = 0;
			g_sssIconGridPtr = 0;
			g_sssHeaderDoc = 0;
			g_sssHeaderTextId = 0;
			g_sssHeaderPoolSlot = hdrSlot;
			g_sssLastHeaderText.clear();
			g_sssLastTimerText.clear();
			g_sssDumpedStageTable = false;
			g_sssLoggedMaxPIds.clear();
			g_sssLoggedTitleTexts.clear();
			g_sssLoggedUtf16Texts.clear();
			g_sssIllegalClickRejects = 0;
			g_onCssLive = false;
		}
		g_inOnlineStageStrike.store(true, std::memory_order_release);
		g_sssLocksDirty.store(true, std::memory_order_release);
		g_state.store(State::StageStriking, std::memory_order_release);
		g_pendingEnterStageSelect.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] EnterStageSelectForStrike (localPort={}, starters={}, counterpicks={}) -> armed State::StageStriking",
			localPort, starters.size(), counterpicks.size());
	}

	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks,
	                     bool enterStageSelect)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		if (enterStageSelect && g_seqSceneThis >= 0x10000000u && Rollback::HasBaseSnapshot())
		{
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			bool hasKc = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_testKeyConfigOverride) { hasKc = true; liveKc = g_testKeyConfig; }
			}
			if (!hasKc)
			{
				hasKc = ReadLocalCssKeyConfig(liveKc, liveTag);
				std::lock_guard lk(g_mtx);
				g_hasRememberedKeyConfig = hasKc;
				if (hasKc) g_rememberedKeyConfig = liveKc;
				if (!liveTag.empty()) g_rememberedNameTag = liveTag;
			}
			MatchSetup s{};
			uint8_t fid = g_rememberedFighterId;
			uint8_t cid = g_rememberedCostumeId;
			(void)ReadLocalCssPick(fid, cid);
			s.stageId = 1;
			s.stageForm = 0;
			s.bgmId = 0xFF;
			s.stockCount = 2;
			s.timeMinutes = 6;
			s.pauseEnabled = false;
			s.autoSkipResults = true;
			s.rankedMode = true;
			s.startNetSession = false;
			s.players[0].active = true;
			s.players[0].isCpu = false;
			s.players[0].fighterId = (fid != 0xFFu) ? fid : 4u;
			s.players[0].costumeId = cid;
			s.players[0].padSlot = 0;
			s.players[0].nametag = !liveTag.empty() ? liveTag : "P1";
			if (hasKc) { s.players[0].hasKeyConfig = true; s.players[0].keyConfig = liveKc; }
			s.players[1].active = true;
			s.players[1].isCpu = true;
			s.players[1].cpuLevel = 3;
			s.players[1].fighterId = (s.players[0].fighterId == 4u) ? 12u : 4u;
			s.players[1].costumeId = 0;
			s.players[1].padSlot = -1;
			s.players[1].nametag = "P2";
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = false;
			}
			CloseS4ssSocket();
			EnterStageSelectForStrike(s, localPort, starters, counterpicks);
			return;
		}
		BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetup started (localPort={}, starters={}, counterpicks={}, enterSss={})",
			localPort, starters.size(), counterpicks.size(), enterStageSelect ? 1 : 0);
	}

	bool StageSetupAct(uint8_t stageId)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		const bool ok = BrawlOnlineCore::StageSetupAct(stageId);
		if (ok && g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			SendS4ssPacket();
			g_sssLocksDirty.store(true, std::memory_order_release);
			g_sssPendingSfx.store(1, std::memory_order_release);
			const auto next = BrawlOnlineCore::StageSetupCurrent();
			if (next.decidedStage != 0xFFFF)
				FinishOnlineStageStrike(next.decidedStage);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetupAct(stageId={} [{}]) -> {}",
			stageId, Smash4StageShortName(stageId), ok ? "accepted" : "refused");
		return ok;
	}

	void StageSetupEnd()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::StageSetupEnd();
	}


} // namespace Smash4Online
