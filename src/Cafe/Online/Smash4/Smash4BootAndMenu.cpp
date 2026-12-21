#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	bool ShouldBlockOnlineMenuAction(std::string& bannerOut)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		const char* req = std::getenv("CEMU_BRAWL_ONLINE_REQUIRE_LOGIN");
		const bool requireLogin = (req && req[0] && req[0] != '0');
		if (acc.updateRequired)
		{
			bannerOut = "Update required — open BrawlOnline Launcher.";
			return true;
		}
		if (!acc.loggedIn && requireLogin)
		{
			bannerOut = "Sign in to BrawlOnline via the launcher to play online.";
			return true;
		}
		return false;
	}


	PoyoBridge::GuestHookAction HookFriendListCtor(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		++g_friendListCtorHits;
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] WifiViewFriendListScene::ctor (0x0231811C) entered — BrawlOnline Rooms ready (hits={})", g_friendListCtorHits);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool IsDisabledOnlineButtonId(uint32_t btnId) noexcept
	{
		// MenuViewWifiScene unsupported Nintendo Online tiles:
		// 15=Spectate, 16=Share, 17=Online Events, 18=Tourney, 19=Events, 20=Internet Options.
		return btnId >= 15u && btnId <= 20u;
	}

	PoyoBridge::GuestHookAction HookIsMenuButtonEnabled(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// sub_0293B030(r3=menuTable, r4=btnId, r5=layoutVariant) -> returns 0 to disable/hide button
		const uint32_t btnId = ctx.gpr[4];
		if (IsDisabledOnlineButtonId(btnId))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Track clean return from Online CSS back to MenuButtonSequenceScene (e.g. via Go Back Hold-B)
		// even when SceneManager pops back without calling replaceScene.
		{
			std::lock_guard lk(g_mtx);
			if (g_wasOnCss && g_onCssLive && g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u)
			{
				g_currentScene = "MenuButtonSequenceScene";
			}
		}
		// MenuButtonSequenceScene::update(r3=menuBtnSeq) at 0x029AD320.
		// Transition natively to MenuButtonSequenceScene's own exit state (0x029AD5C0),
		// which waits for the view exit animation and cleanly runs popScene + header/footer/wallpaper destroy
		// before handing off to MenuSequenceScene::executeTransition (0x02C881D4 -> mode 35 -> CSS).
		if (g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == kVaMeleeLocalSeqSceneName &&
		    g_hasMenuSeqTransition)
		{
			const uint32_t menuBtnSeq = ctx.gpr[3];
			if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 168u, 4))
			{
				g_pendingReplaceSceneNameVa.store(0u, std::memory_order_release);
				g_pendingMenuSeqToCss.store(true, std::memory_order_release);
				g_pendingMenuViewExit.store(true, std::memory_order_release);
				WriteU8(menuBtnSeq + 152u, 0u);
				WriteBE16(menuBtnSeq + 160u, 0u);
				WriteBE16(menuBtnSeq + 162u, 0xFFFFu);
				WriteBE32(menuBtnSeq + 164u, 0x029AD5C0u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuButtonSequenceScene -> native exit state (0x029AD5C0) -> CSS");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookMenuSeqTransition(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuSequenceScene::executeTransition(r3=MenuSequenceScene*) at 0x02C881D4.
		// Setting *(this + 140) = 35 (0x23 = Regular 4-Player Smash) makes Smash 4 itself run its native
		// MeleeLocalSequenceScene transition AND cleanly tear down MenuSequenceScene (zero orange banner!).
		if (g_pendingMenuSeqToCss.exchange(false, std::memory_order_acq_rel))
		{
			const uint32_t menuSeq = ctx.gpr[3];
			if (menuSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuSeq + 140u, 4))
			{
				WriteBE32(menuSeq + 140u, 35u);
				WriteBE32(kVaGlobalModeId, 0x01u);
				ApplyOnlineCssRulesAndAutoJoin(true);
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuSequenceScene::executeTransition -> native Online CSS handoff (mode=35, competitive rules + P1 auto-join)");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		const uint32_t peekVa = g_pendingReplaceSceneNameVa.load(std::memory_order_acquire);
		if (peekVa == 0)
			return false;
		uint32_t mgr = 0;
		std::string curScene;
		{
			std::lock_guard lk(g_mtx);
			mgr = g_sceneMgrThis;
			curScene = g_currentScene;
		}
		// Let MenuButtonSequenceScene::update handle MenuButtonSequenceScene -> CSS natively (zero orange banner!).
		if (peekVa == kVaMeleeLocalSeqSceneName && curScene == "MenuButtonSequenceScene" &&
		    g_hasMenuBtnSeqUpdate && g_hasMenuSeqTransition)
			return false;

		const uint32_t nextSceneVa = g_pendingReplaceSceneNameVa.exchange(0u, std::memory_order_acq_rel);
		if (nextSceneVa == 0)
			return false;

		const bool acc = memory_isAddressRangeAccessible(kVaSceneReqScratch, 72);
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] SceneReplace: mgr=0x{:08x} hasSetName={} acc={} nextSceneVa=0x{:08x}",
			mgr, g_hasSceneReqSetName ? 1 : 0, acc ? 1 : 0, nextSceneVa);
		if (mgr >= 0x01000000u && g_hasSceneReqSetName && acc)
		{
			uint8_t* reqPtr = memory_getPointerFromVirtualOffset(kVaSceneReqScratch);
			std::memset(reqPtr, 0, 72);
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, kVaSceneReqScratch, nextSceneVa);
			PoyoBridge::CallGuest(ctx, kVaSceneManagerReplaceScene, mgr, kVaSceneReqScratch);
			if (g_hasMenuTearDown)
				PoyoBridge::CallGuest(ctx, kVaMenuTearDown);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return true;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookMenuViewAddButtonEntry(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuViewBase::addButtonEntry(r3=viewThis, r4=lumenBtnIdx, r5=isUnlocked, r6=layoutSlot, r7=isEnabled, r8=btnId)
		const uint32_t viewThis = ctx.gpr[3];
		const uint32_t lumenBtnIdx = ctx.gpr[4];
		const uint32_t btnId = ctx.gpr[8];
		if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u) &&
		    ReadBE32(viewThis + 0x54u) == 0x1010F20Cu)
		{
			if (IsDisabledOnlineButtonId(btnId))
			{
				if (lumenBtnIdx < 32u)
					g_wifiHiddenBtnMask.fetch_or(1u << lumenBtnIdx, std::memory_order_acq_rel);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Removed unsupported Online menu tile btnId={} (btn_{:02d})", btnId, lumenBtnIdx);
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void HideDisabledWifiMenuTiles(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept
	{
		if (!g_hasLayoutCtrlGetRootHandle || !g_hasLumenMcGetChildByPath ||
		    !g_hasLumenMcSetVisible || !g_hasLumenMcDtor)
			return;
		const uint32_t mask = g_wifiHiddenBtnMask.load(std::memory_order_acquire);
		if (mask == 0u || viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
			return;
		const uint32_t layoutCtrl = ReadBE32(viewThis + 0x228u);
		if (layoutCtrl < 0x10000000u || !memory_isAddressRangeAccessible(layoutCtrl, 0x20u))
			return;
		if (!memory_isAddressRangeAccessible(kVaSssChildNameScratch, 0x60u))
			return;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];

		WriteBE32(kVaSssRootHandleScratch, 0u);
		WriteBE32(kVaSssRootHandleScratch + 4u, 0u);
		PoyoBridge::CallGuest(ctx, kVaLayoutCtrlGetRootHandle, layoutCtrl, kVaSssRootHandleScratch);
		if (ReadBE32(kVaSssRootHandleScratch) != 0u)
		{
			auto hidePath = [&](const char* path) {
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSssChildNameScratch);
				std::memcpy(dst, path, std::strlen(path) + 1u);
				WriteBE32(kVaSssHandleScratch, 0u);
				WriteBE32(kVaSssHandleScratch + 4u, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaSssHandleScratch, kVaSssRootHandleScratch, kVaSssChildNameScratch);
				if (ReadBE32(kVaSssHandleScratch) != 0u)
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, kVaSssHandleScratch, 2u);
			};
			for (uint32_t idx = 0u; idx < 32u; ++idx)
			{
				if ((mask & (1u << idx)) == 0u)
					continue;
				char path[32]{};
				std::snprintf(path, sizeof(path), "btn_group/btn_%02u", idx);
				hidePath(path);
			}
			// Also hide the stray black connector plate behind the removed bottom-row tiles (Spectate / Internet Options).
			hidePath("menu_bg_mc");
			hidePath("btn_group/menu_bg_mc");
			hidePath("btn_group/bg_mc");
			hidePath("btn_group/base_mc");
		}
		PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, kVaSssRootHandleScratch, 2u);

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}

	PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t viewThis = ctx.gpr[3];
		uint32_t vtbl = 0u;
		if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u))
		{
			vtbl = ReadBE32(viewThis + 0x54u);
			g_activeMenuViewVtbl.store(vtbl, std::memory_order_release);
		}
		if (vtbl == 0x1010F20Cu)
			HideDisabledWifiMenuTiles(ctx, viewThis);
		if (g_pendingMenuViewExit.exchange(false, std::memory_order_acq_rel))
		{
			if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
			{
				const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
				if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 0x20u, 4) && ReadBE32(ctrl + 0x20u) <= 3u)
				{
					// Start the view's exit animation if it wasn't already closing (e.g. With Friends modal -> Create Room).
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, 0x029ABF58u, viewThis, 0u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
				}
			}
		}
		if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
			PlayUiSfx(ctx, sfx);
		DrainAndPollNativePopup(ctx);
		(void)TryConsumePendingSceneReplace(ctx);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool ShouldKeepMenuOpenOnClick(uint32_t vtable, uint32_t globalButtonId) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt != CodePromptKind::None)
				return true;
		}
		if (vtable == 0x1010F20Cu && (globalButtonId == 13u || IsDisabledOnlineButtonId(globalButtonId)))
			return true;
		if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
		{
			std::string dummy;
			if (ShouldBlockOnlineMenuAction(dummy))
				return true;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuViewBase::setActive(r3=viewThis, r4=activate) at 0x029ABF58.
		// When MenuViewBase::update detects A-decide (ctrl+74 != 0), it calls setActive(this, 0)
		// BEFORE calling onDecideSlot(0x029ABBE8), which slides tiles off-screen and tears down ctrl.
		// For buttons we handle in-place (With Friends -> modal, or disabled buttons), skip setActive(this, 0)
		// so the menu stays visible and alive with zero flicker!
		if (ctx.gpr[4] != 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t viewThis = ctx.gpr[3];
		if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
		if (ctrl < 0x10000000u || !memory_isAddressRangeAccessible(ctrl + 74u, 1) || ReadU8(ctrl + 74u) == 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t vtable = ReadBE32(viewThis + 0x54u);
		const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, 0x0299F514u, ctrl);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4))
			? (ReadBE32(slotPtr) & 0xFFu)
			: 0xFFu;
		const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x1E8u + slot * 4u)
			: 0u;
		if (ShouldKeepMenuOpenOnClick(vtable, globalButtonId))
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuDecideSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t viewThis = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x1E8u, 64))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t vtable = ReadBE32(viewThis + 0x54u);
		const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
		const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x1E8u + slot * 4u)
			: 0u;
		const uint32_t localActionId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x148u + slot * 4u)
			: 0u;
		std::string curScene = GetCurrentSceneName();
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuViewBase::onDecideSlot(scene='{}', vtbl=0x{:08x}, btnId={}, actionId={}, slot={}/{})",
			curScene, vtable, globalButtonId, localActionId, slot, buttonCount);

		auto cancelAndKeepMenuIdle = [&]() {
			// Clear MenuViewBase::pendingActionId (+0x138) and reset MenuLayoutController back to its
			// exact active idle input state (0x0299F7A0, verified from 0x0299FAB8-0x0299FAD4).
			// Must clear ctrl+72 (isFinished), ctrl+73 (isCancelling), AND ctrl+74 (isDecided)
			// so MenuViewBase::update does not mistake (72=1, 74=0) for a B-cancel!
			WriteBE32(viewThis + 0x138u, 0u);
			const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
			if (ctrl >= 0x10000000u)
			{
				WriteU8(ctrl + 72u, 0u);
				WriteU8(ctrl + 73u, 0u);
				WriteU8(ctrl + 74u, 0u);
				WriteBE16(ctrl + 92u, 0u);
				WriteBE16(ctrl + 94u, 0xFFFFu);
				WriteBE32(ctrl + 96u, 0x0299F7A0u);
			}
		};

		auto cancelWithoutReopen = [&]() {
			WriteBE32(viewThis + 0x138u, 0u);
			const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
			if (ctrl >= 0x10000000u)
			{
				WriteU8(ctrl + 72u, 0u);
				WriteU8(ctrl + 73u, 0u);
				WriteU8(ctrl + 74u, 0u);
			}
		};

		// Ignore underlying menu clicks while a BrawlOnline modal prompt is open.
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt != CodePromptKind::None)
			{
				cancelAndKeepMenuIdle();
				return PoyoBridge::GuestHookAction::Return;
			}
		}

		// 1. Block disabled/non-working options on MenuViewWifiScene (Spectate, Share, Events, Internet Options).
		if (vtable == 0x1010F20Cu && IsDisabledOnlineButtonId(globalButtonId))
		{
			cancelAndKeepMenuIdle();
			{
				std::lock_guard lk(g_mtx);
				++g_disabledBtnBlockHits;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked disabled Online button btnId={} on MenuViewWifiScene", globalButtonId);
			return PoyoBridge::GuestHookAction::Return;
		}

		// 2. With Friends (btnId=13 on MenuViewWifiScene): skip unnecessary "One Player / Two Players"
		//    AND dead Wii U Friend List -> open BrawlOnline With Friends selector (Direct 1v1 / Create Room / Join Room).
		if (vtable == 0x1010F20Cu && globalButtonId == 13u)
		{
			cancelAndKeepMenuIdle();
			std::string blockBanner;
			if (ShouldBlockOnlineMenuAction(blockBanner))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
				std::lock_guard lk(g_mtx);
				g_onlineMenuBlockedNotice = true;
				g_onlineMenuBannerText = blockBanner;
				g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked With Friends (btnId=13): {}", blockBanner);
				return PoyoBridge::GuestHookAction::Return;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends (btnId=13) -> opening BrawlOnline With Friends menu (Direct 1v1 / Create Room / Join Room)");
			OpenCodePrompt(CodePromptKind::WithFriendsMenu);
			return PoyoBridge::GuestHookAction::Return;
		}

		// 3. With Anyone -> For Fun (btnId=23 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
		//    Skip unnecessary Smash / Team Smash sub-screen -> jump IMMEDIATELY to Unranked 1v1 CSS (IDLE until START)!
		if (vtable == 0x1010F05Cu && globalButtonId == 23u)
		{
			std::string blockBanner;
			if (ShouldBlockOnlineMenuAction(blockBanner))
			{
				cancelAndKeepMenuIdle();
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
				std::lock_guard lk(g_mtx);
				g_onlineMenuBlockedNotice = true;
				g_onlineMenuBannerText = blockBanner;
				g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked For Fun (btnId=23): {}", blockBanner);
				return PoyoBridge::GuestHookAction::Return;
			}
			cancelWithoutReopen();
			WriteBE32(kVaGlobalModeId, 0x01u);
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
				g_activeConnectCode.clear();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Fun (btnId=23) -> jumping IMMEDIATELY to BrawlOnline Unranked 1v1 CSS (idle; press START to search)");
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}

		// 4. With Anyone -> For Glory (btnId=24 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
		//    Skip unnecessary Smash / Team Smash / 1-on-1 / Records sub-screen -> jump IMMEDIATELY to Ranked 1v1 CSS (IDLE until START)!
		if (vtable == 0x1010F05Cu && globalButtonId == 24u)
		{
			std::string blockBanner;
			if (ShouldBlockOnlineMenuAction(blockBanner))
			{
				cancelAndKeepMenuIdle();
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
				std::lock_guard lk(g_mtx);
				g_onlineMenuBlockedNotice = true;
				g_onlineMenuBannerText = blockBanner;
				g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked For Glory (btnId=24): {}", blockBanner);
				return PoyoBridge::GuestHookAction::Return;
			}
			cancelWithoutReopen();
			WriteBE32(kVaGlobalModeId, 0x01u);
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Ranked;
				g_activeConnectCode.clear();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Glory (btnId=24) -> jumping IMMEDIATELY to BrawlOnline Ranked 1v1 CSS (idle; press START to search)");
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}

		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBootSeqEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t bootSeq = ctx.gpr[3];
		if (g_bootToOnlinePending.load(std::memory_order_acquire) &&
		    bootSeq >= 0x10000000u && memory_isAddressRangeAccessible(bootSeq + 0x8Cu, 4u))
		{
			const uint32_t st = ReadBE32(bootSeq + 0x8Cu);
			if (st == 5u) // State 5 = BootViewNetworkConfirmScene (SpotPass prompt)
			{
				WriteBE32(bootSeq + 0x8Cu, 6u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: skipped SpotPass prompt (BootSequenceScene state 5 -> 6)");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (g_bootToOnlineWantWifiView.load(std::memory_order_acquire) && ctx.gpr[4] == 0u)
		{
			g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
			ctx.gpr[4] = 2u; // MenuViewWifiScene (Online: With Friends / With Anyone)
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: opening MenuViewWifiScene (viewId=2) directly");
		}
		g_activeMenuViewId.store(static_cast<int32_t>(ctx.gpr[4]), std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail
