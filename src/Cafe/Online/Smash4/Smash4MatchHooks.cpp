#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	PoyoBridge::GuestHookAction HookSceneChange(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// SceneManager::replaceScene(r3=mgr, r4=SceneRequest*) / pushScene(r3=mgr, r4=SceneRequest*)
		// SceneRequest layout (verified from 0x033FD92C): +0x00 hash, +0x04 len, +0x08 char name[64].
		if (ctx.gpr[3] >= 0x01000000u)
		{
			std::lock_guard lk(g_mtx);
			g_sceneMgrThis = ctx.gpr[3];
		}
		if (ctx.gpr[4] >= 0x02000000u)
		{
			UpdateSceneNameFromGuestArg(ctx.gpr[4] + 8u);
			const std::string targetScene = GetCurrentSceneName();
			if (targetScene == "TitleSequenceScene" &&
			    g_bootToOnlinePending.exchange(false, std::memory_order_acq_rel) &&
			    g_hasSceneReqSetName)
			{
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: rewriting TitleSequenceScene -> MenuSequenceScene");
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMenuSequenceSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				g_bootToOnlineWantWifiView.store(true, std::memory_order_release);
			}
			else if (targetScene == "MeleeViewAnyoneMatchingScene" && g_hasSceneReqSetName)
			{
				BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
				std::string code;
				bool openPrompt = false;
				{
					std::lock_guard lk(g_mtx);
					mode = g_activeSearchMode;
					code = g_activeConnectCode;
					openPrompt = g_pendingDirectPromptOnCss;
					g_pendingOnlineMenuIntent = false;
					g_pendingDirectPromptOnCss = false;
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('{}' -> 'MeleeLocalSequenceScene') for BrawlOnline mode={}",
					targetScene, static_cast<int>(mode));
				// Ensure GlobalGameContext mode ID is Regular 4P Smash (0x01) when entering local CSS from Online menus!
				WriteBE32(kVaGlobalModeId, 0x01u);
				// Rewrite SceneRequest in-place to "MeleeLocalSequenceScene" so native CSS loads smoothly!
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				if (openPrompt)
					OpenCodePrompt(CodePromptKind::DirectConnectCode);
				else
					StartMatchmaking(mode, code);
			}
			else if (targetScene == "MeleeFriendSequenceScene" && g_hasSceneReqSetName)
			{
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('MeleeFriendSequenceScene' -> 'MeleeLocalSequenceScene') -> creating BrawlOnline Room");
				WriteBE32(kVaGlobalModeId, 0x01u);
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				RoomCreate(true, false);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t thisPtr = ctx.gpr[3];
		std::lock_guard lk(g_mtx);
		g_seqSceneThis = thisPtr;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMainLoopSeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		DrainAndPollNativePopup(ctx);
		if (TryConsumePendingSceneReplace(ctx))
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (g_pendingEnterStageSelect.exchange(false, std::memory_order_acq_rel))
		{
			uint32_t sceneThis = 0;
			uint32_t cssThis = 0;
			MatchSetup setupCopy{};
			{
				std::lock_guard lk(g_mtx);
				sceneThis = g_seqSceneThis;
				cssThis = g_cssSceneThis;
				setupCopy = g_activeSetup;
			}
			if (sceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
			{
				const uint32_t seqMgr = ReadBE32(sceneThis);
				const uint32_t cssMgr = (cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis, 4)) ? ReadBE32(cssThis) : 0u;
				cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: entering native StageSelectScene (seqThis=0x{:08x} seqMgr=0x{:08x} cssThis=0x{:08x} cssMgr=0x{:08x} hasES2={})",
					sceneThis, seqMgr, cssThis, cssMgr, g_hasEnterState2 ? 1 : 0);
				InjectPreBuildMatchSetup(setupCopy);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				// Use Smash 4's native CSS Ready-To-Fight exit (cssThis+464=1 + banner decide anim) so CSS
				// cleanly tears down & MeleeLocalSequenceScene transitions into StageSelectScene in full color!
				if (cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis + 468u, 4))
				{
					WriteU8(cssThis + 464u, 1u);
					PoyoBridge::CallGuest(ctx, 0x028AE254u, ReadBE32(cssThis + 468u));
					cemuLog_log(LogType::Force, "[Smash4Online] Triggered vanilla CSS exit (cssThis+464=1)");
				}
				else
				{
					if (cssMgr >= 0x10000000u && g_hasPopScene)
						PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, cssMgr);
					PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 2u);
					if (g_hasEnterState2)
						PoyoBridge::CallGuest(ctx, 0x02176FF0u, sceneThis);
				}
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
		}

		if (g_pendingEnterPractice.exchange(false, std::memory_order_acq_rel))
		{
			if (g_state.load(std::memory_order_acquire) == State::Searching)
			{
				uint32_t seqThis = 0;
				uint8_t fid = 0xFFu;
				uint8_t cid = 0u;
				std::string tag;
				bool hasKc = false;
				std::array<uint8_t, 60> kc{};
				{
					std::lock_guard lk(g_mtx);
					seqThis = g_seqSceneThis;
					fid = g_rememberedFighterId;
					cid = g_rememberedCostumeId;
					tag = g_rememberedNameTag;
					hasKc = g_hasRememberedKeyConfig;
					kc = g_rememberedKeyConfig;
				}
				if (fid == 0xFFu || IsRandomFighterId(fid))
				{
					const size_t n = std::size(kUnlockedStarterFighterIds);
					const size_t pick = static_cast<size_t>(Fnv1a64(std::to_string(Rollback::GetBootSwapCount())) % n);
					fid = kUnlockedStarterFighterIds[pick];
					cid = 0u;
				}
				const uint32_t seqMgr = (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis, 4))
					? ReadBE32(seqThis)
					: 0u;
				const bool canLaunch = seqThis >= 0x10000000u &&
				                       seqMgr >= 0x01000000u &&
				                       memory_isAddressRangeAccessible(seqMgr, 0x134u) &&
				                       memory_isAddressRangeAccessible(kVaSceneReqScratch, 72) &&
				                       g_hasBuildMatchFromCss &&
				                       g_hasPopScene &&
				                       g_hasStateStackReplaceTop &&
				                       g_hasStateQueueClear &&
				                       g_hasStateQueuePush &&
				                       g_hasReplaceSceneIfNamed &&
				                       g_hasScenePush &&
				                       g_hasSceneReqSetName;
				if (canLaunch)
				{
					MatchSetup ps{};
					ps.stageId = 0xCEu; // OnlineTraining_f (UI table ID 206 -> internal 0x62)
					ps.stageForm = 0u;
					ps.bgmId = 0xFFu;
					ps.stockCount = 0u;
					ps.timeMinutes = 0u;
					ps.pauseEnabled = false;
					ps.autoSkipResults = false;
					ps.startNetSession = false;
					ps.matchSeed = 0x5052414354494345ULL ^ Rollback::GetBootSwapCount();
					ps.players[0].active = true;
					ps.players[0].isCpu = false;
					ps.players[0].fighterId = fid;
					ps.players[0].costumeId = cid;
					ps.players[0].padSlot = 0;
					ps.players[0].nametag = tag;
					ps.players[0].hasKeyConfig = hasKc;
					ps.players[0].keyConfig = kc;

					{
						std::lock_guard lk(g_mtx);
						g_activeSetup = ps;
						g_onCssLive = false;
						g_onlineCssLock = true;
					}
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					InjectPreBuildMatchSetup(ps);
					PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, seqThis);
					// Pop CSS cleanly first and enter MeleeLocalSequenceScene state 3 (LaunchMelee),
					// matching RequestMatchLaunch so CSS finishes tearing down before PracticeScene loads.
					g_awaitingPracticeLaunch.store(true, std::memory_order_release);
					g_awaitingEnterState3.store(true, std::memory_order_release);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, seqThis + 0xA0u, 3u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					cemuLog_log(LogType::Force, "[Smash4Online] Popping CSS -> staging PracticeScene waiting room (fid={}, cid={}, seq=0x{:08x}, mgr=0x{:08x})",
						static_cast<unsigned>(fid), static_cast<unsigned>(cid), seqThis, seqMgr);
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Cannot enter PracticeScene (seq=0x{:08x} mgr=0x{:08x} build={} qClr={} qPush={} rep={} push={} setName={}) — staying on CSS",
					seqThis, seqMgr, g_hasBuildMatchFromCss ? 1 : 0, g_hasStateQueueClear ? 1 : 0,
					g_hasStateQueuePush ? 1 : 0, g_hasReplaceSceneIfNamed ? 1 : 0, g_hasScenePush ? 1 : 0,
					g_hasSceneReqSetName ? 1 : 0);
			}
		}

		// PracticeSceneCtrl never calls MeleeSceneCtrl's intro/GO transitions (0x02E47F70 / 0x02E48080 / 0x02E49F94)
		// and zeroes FighterManager +0xA5/+0xAD during init, leaving fighters stuck at status 0xFF in PracticeScene.
		// Once PracticeScene spawns P1 at status 0xFF, transition P1 cleanly into Wait and re-enable controls once.
		if (g_inPracticeQueue.load(std::memory_order_acquire) &&
		    !g_practiceFighterActivated.load(std::memory_order_acquire) &&
		    g_state.load(std::memory_order_acquire) == State::Searching &&
		    g_hasPracticeActivateHelpers)
		{
			const uint32_t frameNow = memory_isAddressRangeAccessible(kVaMatchFrameCounter, 4) ? ReadBE32(kVaMatchFrameCounter) : 0u;
			const uint32_t fm = memory_isAddressRangeAccessible(kVaFighterManagerPtr, 4) ? ReadBE32(kVaFighterManagerPtr) : 0u;
			const uint32_t fp0 = (fm >= 0x10000000u && memory_isAddressRangeAccessible(fm + 0x24u, 4)) ? ReadBE32(fm + 0x24u) : 0u;
			const uint32_t subCnt = (fp0 >= 0x10000000u && memory_isAddressRangeAccessible(fp0 + 0xDB4u, 4)) ? ReadBE32(fp0 + 0xDB4u) : 0u;
			const uint32_t sub = (subCnt > 0 && memory_isAddressRangeAccessible(fp0 + 0xDC0u, 4)) ? ReadBE32(fp0 + 0xDC0u) : 0u;
			const uint32_t bObj = (sub >= 0x10000000u && memory_isAddressRangeAccessible(sub + 0x28u, 4)) ? ReadBE32(sub + 0x28u) : 0u;
			const uint32_t stMod = (bObj >= 0x10000000u && memory_isAddressRangeAccessible(bObj + 0x20u, 4)) ? ReadBE32(bObj + 0x20u) : 0u;
			if (frameNow >= 5u &&
			    memory_isAddressRangeAccessible(fm + 0xA5u, 0x10u) &&
			    stMod >= 0x10000000u && memory_isAddressRangeAccessible(stMod + 0x48u, 4) &&
			    ReadBE32(stMod + 0x48u) == 0xFFu)
			{
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				WriteU8(fm + 0xA5u, 1u);
				WriteU8(fm + 0xADu, 1u);
				PoyoBridge::CallGuest(ctx, kVaFighterForceWaitFromEntry, fp0);
				PoyoBridge::CallGuest(ctx, kVaFighterEnableControls, fp0);
				PoyoBridge::CallGuest(ctx, kVaFighterSetActive, fp0, 1u);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				g_practiceFighterActivated.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4Online] Activated PracticeScene P1 (fp0=0x{:08x} stAfter=0x{:x})",
					fp0, ReadBE32(stMod + 0x48u));
			}
		}

		if (!g_pendingForceLaunchGuest.load(std::memory_order_acquire)) [[likely]]
			return PoyoBridge::GuestHookAction::RunOriginal;

		uint32_t sceneThis = 0;
		MatchSetup setupCopy{};
		{
			std::lock_guard lk(g_mtx);
			if (!g_pendingForceLaunchGuest.exchange(false, std::memory_order_acq_rel))
				return PoyoBridge::GuestHookAction::RunOriginal;
			sceneThis = g_seqSceneThis;
			setupCopy = g_activeSetup;
		}
		if (sceneThis < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t seqMgr = memory_isAddressRangeAccessible(sceneThis, 4) ? ReadBE32(sceneThis) : 0u;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		InjectPreBuildMatchSetup(setupCopy);
		PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
		if (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x48u) && g_hasPopScene && g_hasStateStackReplaceTop)
		{
			// Pop CharacterSelectNormalScene cleanly so it is NOT left as a zombie underneath MeleeScene.
			// Replace MeleeLocalSequenceScene's state stack top (1=CSS -> 3=LaunchMelee); once CSS finishes
			// popping, MeleeLocalSequenceScene::EnterState(3) invokes LaunchMelee (0x0217721C), HookLaunchMelee
			// applies ApplyPostBuildMatchSetup once, and exiting MeleeScene transitions natively via
			// State 3 -> State 5 (State5_ReturnToCSS) -> State 1 (PushCSS) with a brand-new CSS instance.
			cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: popping CSS & entering MeleeLocalSequenceScene state 3 (seq=0x{:08x} mgr=0x{:08x})",
				sceneThis, seqMgr);
			g_awaitingEnterState3.store(true, std::memory_order_release);
			PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
			PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 3u);
		}
		else
		{
			cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: fallback launching MeleeScene directly (this=0x{:08x})",
				sceneThis);
			ApplyPostBuildMatchSetup(setupCopy);
			PoyoBridge::CallGuest(ctx, kVaLaunchMelee, sceneThis);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			g_seqSceneThis = ctx.gpr[3];
		}
		if (g_inPracticeQueue.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;
		// While waiting for CSS to finish popping after MainLoopSeam set state stack top to 3,
		// prevent MeleeLocalSequenceScene::Update(3) from seeing res=0 and skipping straight to
		// State5_ReturnToCSS -> State1 (PushCSS) before EnterState(3) invokes LaunchMelee.
		if (g_awaitingEnterState3.load(std::memory_order_acquire))
		{
			if (g_state.load(std::memory_order_relaxed) != State::LaunchingMatch &&
			    !g_awaitingPracticeLaunch.load(std::memory_order_acquire))
				g_awaitingEnterState3.store(false, std::memory_order_release);
			else
				return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLaunchMelee(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		g_awaitingEnterState3.store(false, std::memory_order_release);
		if (g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel))
		{
			if (g_state.load(std::memory_order_acquire) == State::Searching)
			{
				const uint32_t seqThis = ctx.gpr[3];
				const uint32_t seqMgr = (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis, 4))
					? ReadBE32(seqThis)
					: 0u;
				if (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x134u) &&
				    memory_isAddressRangeAccessible(kVaSceneReqScratch, 72))
				{
					MatchSetup ps{};
					{
						std::lock_guard lk(g_mtx);
						ps = g_activeSetup;
					}
					InjectPreBuildMatchSetup(ps);
					WriteBE32(kVaGlobalModeId, 0x37u);
					ApplyPostBuildMatchSetup(ps);
					// Invoke PracticeScene's own match/stage setup helpers (from 0x02177290 & 0x02fdcb54).
					PoyoBridge::CallGuest(ctx, kVaStageInit1, 0u);
					PoyoBridge::CallGuest(ctx, kVaStageInit2);
					PoyoBridge::CallGuest(ctx, kVaStageSetPractice, 1u);
					PoyoBridge::CallGuest(ctx, kVaStageInit3);

					PoyoBridge::CallGuest(ctx, kVaStateQueueClear, seqThis + 0x8Cu);
					PoyoBridge::CallGuest(ctx, kVaStateQueuePush, seqThis + 0x8Cu, 1u);
					PoyoBridge::CallGuest(ctx, kVaStateQueuePush, seqThis + 0x8Cu, 5u);
					WriteBE32(seqMgr + 0x130u, seqThis + 0x8Cu);

					uint8_t* reqPtr = memory_getPointerFromVirtualOffset(kVaSceneReqScratch);
					std::memset(reqPtr, 0, 72);
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, kVaSceneReqScratch, kVaPracticeSceneName);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerReplaceIfNamed, seqMgr, kVaSceneReqScratch);

					std::memset(reqPtr, 0, 72);
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, kVaSceneReqScratch, kVaSystemIngameCallSceneName);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerPushScene, seqMgr, kVaSceneReqScratch);

					{
						std::lock_guard lk(g_mtx);
						g_currentScene = "PracticeScene";
						for (auto& s : g_srcInput)
						{
							s.practiceCancelHoldFrames = 0;
							s.practiceWaitStartRelease = true;
							s.practiceBlockCssStart = false;
						}
					}
					g_practiceFighterActivated.store(false, std::memory_order_release);
					g_inPracticeQueue.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4Online] LaunchMelee redirected -> PracticeScene waiting room (fid={}, cid={}, seq=0x{:08x}, mgr=0x{:08x})",
						static_cast<unsigned>(ps.players[0].fighterId), static_cast<unsigned>(ps.players[0].costumeId),
						seqThis, seqMgr);
					return PoyoBridge::GuestHookAction::Return;
				}
			}
		}
		if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
		{
			MatchSetup setupCopy;
			{
				std::lock_guard lk(g_mtx);
				setupCopy = g_activeSetup;
			}
			InjectPreBuildMatchSetup(setupCopy);
			ApplyPostBuildMatchSetup(setupCopy);
			cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::LaunchMelee fired (stage={} form={} seed=0x{:016x})",
				setupCopy.stageId, setupCopy.stageForm, setupCopy.matchSeed);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookOnSimStart(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		g_matchCtrlThis.store(0u, std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
		{
			bool deferToUnpaused = false;
			{
				std::lock_guard lk(g_mtx);
				deferToUnpaused = g_activeSetup.startNetSession || Rollback::IsReplayPlaybackActive();
				g_unpausedTickCount = 0;
				if (!deferToUnpaused)
					g_pendingOnSimStartEngage = true;
			}
			Smash4Online::ReseedMatchPrngNow();
			if (!deferToUnpaused)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} — arming Frame-0 Local Gameplay Rollback",
					Rollback::GetBootSwapCount());
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} — waiting for post-load MeleePause::State_Unpaused to arm Network/Replay Rollback",
					Rollback::GetBootSwapCount());
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookSetSlotKeyConfig(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const State st = g_state.load(std::memory_order_relaxed);
		if (st != State::LaunchingMatch && st != State::InMatchRollback && !g_inPracticeQueue.load(std::memory_order_relaxed))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t mapperPtr = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		if (slot >= 8 || mapperPtr < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		bool hasKc = false;
		std::array<uint8_t, 60> kc{};
		{
			std::lock_guard lk(g_mtx);
			if (g_activeSetup.players[slot].hasKeyConfig)
			{
				hasKc = true;
				kc = g_activeSetup.players[slot].keyConfig;
			}
		}
		if (!hasKc)
			return PoyoBridge::GuestHookAction::RunOriginal;

		// Copy 60-byte KeyConfig into mapper + slot * 60 AND write derived action9_mask at mapper + 0x2C8 + slot * 4.
		const uint32_t dstAddr = mapperPtr + slot * 60u;
		if (IsGuestWritable(dstAddr, 60))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(dstAddr);
			Rollback::EnsureWritable(dst, 60);
			std::memcpy(dst, kc.data(), 60);
		}
		WriteBE32(mapperPtr + 0x2C8u + slot * 4u, ComputeAction9Mask(kc));
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookUpdateResult(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		const State st = g_state.load(std::memory_order_relaxed);
		if (st == State::InMatchRollback || st == State::ReturningToCss)
		{
			std::lock_guard lk(g_mtx);
			if (g_activeSetup.autoSkipResults || g_abortingToCss.load(std::memory_order_relaxed))
				return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookIsResultFinished(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const State st = g_state.load(std::memory_order_relaxed);
		if (st == State::InMatchRollback || st == State::ReturningToCss)
		{
			std::lock_guard lk(g_mtx);
			if (g_activeSetup.autoSkipResults || g_abortingToCss.load(std::memory_order_relaxed))
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCheckMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ctx.gpr[3] >= 0x10000000u)
			g_matchCtrlThis.store(ctx.gpr[3], std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookFinalizeWinner(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			std::lock_guard lk(g_mtx);
			g_finalizeWinnerSeen = true;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookOnMatchEnd(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			std::lock_guard lk(g_mtx);
			g_matchEndedSeen = true;
			RecordMatchResultFromGuestLocked();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCheckLras(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u)
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
		if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
		{
			ApplyMeleeAbortFlags(meleePause);
			bool expected = false;
			if (g_loggedLrasFadeAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] State_CheckLRAS applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookGetQuitState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u && g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
		if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
			ApplyMeleeAbortFlags(meleePause);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookOnExitResult(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (g_abortingToCss.load(std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeScene::onExitResult");
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			std::lock_guard lk(g_mtx);
			if (g_abortingToCss.load(std::memory_order_relaxed))
			{
				g_pendingSaltyRunback = false;
				g_pendingReturnToCss = true;
			}
			else
			{
				RecordMatchResultFromGuestLocked();
				if (g_pendingBo3NextGame)
					g_pendingReturnToCss = true;
				else if (g_activeSetup.saltyRunback)
					g_pendingSaltyRunback = true;
				else
					g_pendingReturnToCss = true;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookState5ReturnToCss(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (g_abortingToCss.load(std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeLocalSequenceScene::State5_ReturnToCSS");
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			std::lock_guard lk(g_mtx);
			if (g_abortingToCss.load(std::memory_order_relaxed))
			{
				g_pendingSaltyRunback = false;
				g_pendingReturnToCss = true;
			}
			else
			{
				RecordMatchResultFromGuestLocked();
				if (g_pendingBo3NextGame)
					g_pendingReturnToCss = true;
				else if (g_activeSetup.saltyRunback)
				{
					g_pendingSaltyRunback = true;
					return PoyoBridge::GuestHookAction::Return;
				}
				else
					g_pendingReturnToCss = true;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPushCss(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		g_matchCtrlThis.store(0u, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		g_btn08Widget.store(0u, std::memory_order_release);
		bool isOnlineCss = false;
		{
			std::lock_guard lk(g_mtx);
			g_desyncDetectedInGame = false;
			g_desyncCountdownFrames = 0;
			g_panelNothingCtrWidgets.fill(0u);
			g_panelNothingCtrCount = 0u;
			g_panelWinWidgets.fill(0u);
			g_panelWinCount = 0u;
			g_panelLastWins.fill(0xFFFFu);
			isOnlineCss = g_onlineCssSession;
			if (isOnlineCss)
			{
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onCssLive = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
			}
			if (!g_seenCssEnterState)
			{
				g_seenCssEnterState = true;
				g_cssEnteredBootFrame = Rollback::GetBootSwapCount();
				g_pendingBaseCapture = true;
				cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::PushCSS (0x02176FAC) at bootFrame={} (this=0x{:08x}) — arming BaseSnapshot capture",
					g_cssEnteredBootFrame, g_seqSceneThis);
			}
		}
		if (isOnlineCss)
			ApplyOnlineCssRulesAndAutoJoin(true);
		if (g_state.load(std::memory_order_relaxed) == State::ReturningToCss)
		{
			// Restore remembered local player CSS selection on return to local CSS.
			int retSlot = 0;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
			}
			if (inRoomNow)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				if (rm.localSlot >= 0 && rm.localSlot < 4)
					retSlot = rm.localSlot;
			}
			const uint32_t sb0 = kVaCssSelectionBlock + static_cast<uint32_t>(retSlot) * kCssSlotStride;
			WriteU8(sb0 + 0x18u + 0x02u, g_rememberedFighterId);
			WriteU8(sb0 + 0x18u + 0x04u, g_rememberedCostumeId);
			WriteU8(sb0 + 0x18u + 0x07u, g_rememberedFighterId);
			WriteU8(sb0 + 0x18u + 0x08u, g_rememberedCostumeId);
			g_pendingLrasAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_abortingToCss.store(false, std::memory_order_release);
			g_battleCtrlThis.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				g_lrasHoldFrames = 0;
				g_lrasLastSimFrame = UINT64_MAX;
				g_peerDisconnectedLatched = false;
				g_disconnectCountdownFrames = 0;
				g_abortReturnDeadlineFrame = 0;
				g_onlineCssLock = false;
				g_roomLocalReady = false;
				g_finalizeWinnerSeen = false;
				g_matchEndedSeen = false;
			}
			g_state.store(State::LocalCssIdle, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4Online] Native return complete: PushCSS entered (state -> local_css_idle)");
			if (isOnlineCss)
				UpdateOnlineCssMsbtOverrides();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMeleePauseUnpaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u)
		{
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
			{
				ApplyMeleeAbortFlags(meleePause);
				bool expected = false;
				if (g_loggedUnpausedAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
				{
					cemuLog_log(LogType::Force, "[Smash4Online] MeleePause::State_Unpaused applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
				}
			}
		}
		if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
		{
			bool shouldArmNet = false;
			uint32_t unpausedTick = 0;
			{
				std::lock_guard lk(g_mtx);
				if ((g_activeSetup.startNetSession || Rollback::IsReplayPlaybackActive()) && !g_pendingOnSimStartEngage)
				{
					++g_unpausedTickCount;
					unpausedTick = g_unpausedTickCount;
					if (g_unpausedTickCount >= 12u)
					{
						g_pendingOnSimStartEngage = true;
						shouldArmNet = true;
					}
				}
			}
			if (shouldArmNet)
			{
				Smash4Online::ReseedMatchPrngNow();
				cemuLog_log(LogType::Force, "[Smash4Online] Post-load MeleePause::State_Unpaused tick={} (0x{:08x}) at bootFrame={} loopTopDrained={} — arming Frame-0 Network Rollback!",
					unpausedTick, meleePause, Rollback::GetBootSwapCount(), GX2::IsLoopTopDrained() ? 1 : 0);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPauseUpdatePaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ctx.gpr[3] >= 0x10000000u && g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
			g_battleCtrlThis.store(ctx.gpr[3], std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			std::lock_guard lk(g_mtx);
			if ((g_activeSetup.rankedMode || g_activeSetup.startNetSession) && !g_activeSetup.pauseEnabled)
				return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPracticeUpdateMatchState(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Prevent PracticeScene's native NEX matchmaking state machine from interfering while queuing online.
		if (g_inPracticeQueue.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	MatchSetup BuildSelfTestSetup()
	{
		MatchSetup s{};
		s.stageId = 1;       // Battlefield (UI stage ID 1)
		s.stageForm = 0;     // Normal
		s.bgmId = 0xFF;
		s.stockCount = 2;
		s.timeMinutes = 6;
		s.pauseEnabled = false;
		s.autoSkipResults = true;
		s.saltyRunback = false;
		s.startNetSession = false;
		s.matchSeed = 0x534D345300000001ULL;
		// Slot 0: Mario (CSS ID 4), Alt 0
		s.players[0].active = true;
		s.players[0].isCpu = false;
		s.players[0].fighterId = 4u;
		s.players[0].costumeId = 0;
		s.players[0].padSlot = 0;
		s.players[0].nametag = "P1TEST";
		// Slot 1: Luigi (CSS ID 12), Alt 0
		s.players[1].active = true;
		s.players[1].isCpu = false;
		s.players[1].fighterId = 12u;
		s.players[1].costumeId = 0;
		s.players[1].padSlot = 1;
		s.players[1].nametag = "P2TEST";
		return s;
	}

} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void OnTitleLoaded()
	{
		if (!IsGameplayRollbackEnvSet())
			return;
		if (!PoyoBridge::IsEnabled())
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay-only rollback requires Poyo JIT — staying disabled");
			return;
		}

		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t updHash = CafeSystem::GetRPXHashUpdated();
		if (titleId != kSmash4UsaTitleId || updHash != kSmash4UsaV304RpxHash)
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Title/RPX mismatch (titleId={:016x} updHash={:08x}) — failing closed to whole-machine rollback",
				titleId, updHash);
			return;
		}

		// Verify every required sig4 before arming a single hook (4xM / Project 4 safety gate).
		size_t verified = 0;
		for (const auto& h : kV304Hooks)
		{
			if (!PoyoBridge::VerifyGuestSig4(h.va, h.sig4))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] sig4 mismatch at 0x{:08x} ({}) — failing closed to whole-machine rollback",
					h.va, h.name);
				if (h.required)
					return;
			}
			else
			{
				++verified;
			}
		}

		// Install hooks (MainLoopSeam and SceneChange use leaf=false because they invoke guest helpers).
		PoyoBridge::RegisterGuestHook(0x033F3868u, &HookMainLoopSeam, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033B9F18u, &HookSceneChange, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033BA034u, &HookSceneChange, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02177468u, &HookEnterState, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02176C80u, &HookSeqUpdate, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x0217721Cu, &HookLaunchMelee, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x02FF69A8u, &HookOnSimStart, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x030B6B74u, &HookSetSlotKeyConfig, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBC9F8u, &HookUpdateResult, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD100u, &HookIsResultFinished, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD1E0u, &HookOnExitResult, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x021773A8u, &HookState5ReturnToCss, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02176FACu, &HookPushCss, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FC5A24u, &HookPauseUpdatePaused, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC5D54u, { 0x9421FFC0u, 0xBF210024u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC5D54u, &HookMeleePauseUnpaused, nullptr, true);
		// Layer A/C Phase 4: MatchResult winner finalization, BattleController end & LRAS/abort hooks
		if (PoyoBridge::VerifyGuestSig4(0x02FD5158u, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x02FD5158u, &HookFinalizeWinner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FD6420u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD6420u, &HookOnMatchEnd, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FD53ACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD53ACu, &HookCheckMatchEnd, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC6300u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasStateLrasDone = true;
		if (PoyoBridge::VerifyGuestSig4(0x02FC6374u, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC6374u, &HookCheckLras, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC577Cu, { 0x8803018Cu, 0x2C000000u, 0x4182000Cu, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x02FC577Cu, &HookGetQuitState, nullptr, true);
		// Layer C: Runtime MSBT override + Online menu button hooks (verified above)
		if (PoyoBridge::VerifyGuestSig4(0x0337A100u, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x0337A100u, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x036720BCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x036720BCu, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ABBE8u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABBE8u, &HookMenuDecideSlot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ABDF0u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ABDF0u, &HookMenuViewUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029ABF58u, { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABF58u, &HookMenuSetActive, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029AD320u, { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu }))
		{
			PoyoBridge::RegisterGuestHook(0x029AD320u, &HookMenuBtnSeqUpdate, nullptr, true);
			g_hasMenuBtnSeqUpdate = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x029ABC68u, { 0x81430144u, 0x554C103Au, 0x7D636214u, 0x7D835214u }))
			PoyoBridge::RegisterGuestHook(0x029ABC68u, &HookMenuViewAddButtonEntry, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutCtrlGetRootHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C9F2378u }))
			g_hasLayoutCtrlGetRootHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcDtor, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcDtor = true;
		if (PoyoBridge::VerifyGuestSig4(0x029ACE04u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ACE04u, &HookMenuButtonOpenView, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02028920u, { 0x7C0802A6u, 0x9421FF58u, 0x93E100A4u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x02028920u, &HookBootSeqEnterState, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02C881D4u, { 0x9421FF40u, 0xBF2100A4u, 0x7C0802A6u, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(0x02C881D4u, &HookMenuSeqTransition, nullptr, true);
			g_hasMenuSeqTransition = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x029EE0A0u, { 0x3D80102Fu, 0x818C79E0u, 0x880C0001u, 0x2C000000u }))
			PoyoBridge::RegisterGuestHook(0x029EE0A0u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE2A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029EE2A4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EB78Cu, { 0x3D801034u, 0x818C08F4u, 0x886C0000u, 0x4E800020u }))
			PoyoBridge::RegisterGuestHook(0x029EB78Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE0E8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x029EE0E8u, &HookReturnVoid, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ED8A8u, { 0x3D830001u, 0x800C3794u, 0x68000001u, 0x7C000034u }))
			PoyoBridge::RegisterGuestHook(0x029ED8A8u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE23Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x39600001u }))
			PoyoBridge::RegisterGuestHook(0x029EE23Cu, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0223FE40u, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0223FE40u, &HookStageSelectCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0231811Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0231811Cu, &HookFriendListCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0293B030u, { 0x9421FFD0u, 0xBF61001Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x0293B030u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02946220u, { 0x80C30000u, 0x38600001u, 0x2C060000u, 0x4D820020u }))
			PoyoBridge::RegisterGuestHook(0x02946220u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C8F4u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301C8F4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C96Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0301C96Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301CA00u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301CA00u, &HookReturnZero, nullptr, true);
		// Layer C: Native Online CSS integration hooks
		if (PoyoBridge::VerifyGuestSig4(0x020469A0u, { 0x9421FFC8u, 0xBF410020u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020469A0u, &HookCssNormalSetupLayout, nullptr, false);
		// Note: 0x02049D14 is a shared 31-vtable CSS event lookup, NOT btn_03 — never hook/block it!
		if (PoyoBridge::VerifyGuestSig4(kVaCssBtn03ClickRules, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(kVaCssBtn03ClickRules, &HookCssBtn03ClickRules, nullptr, true);
			g_hasCssBtn03ClickRules = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028AD898u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AD898u, &HookCssBtn02Click, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028AB1B8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AB1B8u, &HookCssBtn08Click, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02051650u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02051650u, &HookCssBlockOfflineExitReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x020523B8u, { 0x9421F518u, 0x7C0802A6u, 0xBF610AD4u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x020523B8u, &HookCssBlockOfflineExitVoid, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x020532A4u, { 0x9421FFD8u, 0xBF410010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020532A4u, &HookCssUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02051A58u, { 0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x93A1003Cu }))
			PoyoBridge::RegisterGuestHook(0x02051A58u, &HookCssOnReadyBannerPressed, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290CD88u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0290CD88u, &HookCssIsReadyToFight, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02049BC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x02049BC0u, &HookCssSetReadyBanner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028954F4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x028954F4u, &HookLumenSetTextUtf16, nullptr, true);
		// Layer C Phase 2: Native 4-Panel Room CSS panel click, nametag & team color hooks
		if (PoyoBridge::VerifyGuestSig4(0x028BB95Cu, { 0x9421FF48u, 0xBEE10094u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB95Cu, &HookCssPanelNameClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCD28u, { 0x7C0802A6u, 0x9421FF68u, 0x93E10094u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCD28u, &HookCssTeamFlagClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B191Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x88630018u }))
			PoyoBridge::RegisterGuestHook(0x028B191Cu, &HookCssFace2CollideClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8A08u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8A08u, &HookCssPanelWidgetDispatch, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290BB6Cu, { 0x9421FF78u, 0xBF21006Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x0290BB6Cu, &HookCssRegisterSlotNametag, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BB4E4u, { 0x9421FF50u, 0xBF61009Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB4E4u, &HookCssPanelNameRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0309A41Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x0309A41Cu, &HookCssLumenSetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCE7Cu, { 0x9421FF88u, 0xBF610064u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCE7Cu, &HookCssTeamFlagUpdate, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8E98u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B8E98u, &HookCssPanelFrameUpdateTeam, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8C64u, { 0x9421FF28u, 0xBF2100BCu, 0x7C0802A6u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B8C64u, &HookCssPanelFrameBuildLabel, nullptr, true);
		// Layer C Phase 3: Native StageSelectScene stage striking & counterpicking hooks
		if (PoyoBridge::VerifyGuestSig4(0x02176C04u, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x38610008u }))
			g_hasBuildMatchFromCss = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateMachineRequestState, { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u }))
			g_hasStateStackReplaceTop = true;
		if (PoyoBridge::VerifyGuestSig4(0x02176FF0u, { 0x9421FF88u, 0x7C0802A6u, 0xBF410060u, 0x9001007Cu }))
		{
			PoyoBridge::RegisterGuestHook(0x02176FF0u, &HookEnterState2, nullptr, true);
			g_hasEnterState2 = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x0301B858u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x0301B858u, &HookShouldEnterStageSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02246218u, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02246218u, &HookStageSelectUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02245B18u, { 0x9421FF30u, 0xBE210084u, 0xDBE100C0u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x02245B18u, &HookStageSelectDecideStage, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02245840u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7CBF2B78u }))
			PoyoBridge::RegisterGuestHook(0x02245840u, &HookStageSelectCanSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244A44u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244CE0u, { 0x9421FD78u, 0xBFA1027Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244CE0u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x030A9354u, { 0x280400C7u, 0x81430000u, 0x3920FFFFu, 0x40810040u }))
			PoyoBridge::RegisterGuestHook(0x030A9354u, &HookStageParamGetMaxPlayers, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0298D068u, { 0x9421FCE8u, 0xBDC102D0u, 0x7D1C4378u, 0x7CFB3B78u }))
			PoyoBridge::RegisterGuestHook(0x0298D068u, &HookStageIconGridSetup, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02896360u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFFACu }))
			PoyoBridge::RegisterGuestHook(0x02896360u, &HookLumenSetTextByLabelBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenSetTextUtf16BySlot, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u }))
		{
			PoyoBridge::RegisterGuestHook(kVaLumenSetTextUtf16BySlot, &HookLumenSetTextUtf16BySlot, nullptr, true);
			g_hasLumenSetTextUtf16BySlot = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028961FCu, { 0x9421F7E0u, 0xBF61080Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028961FCu, &HookLumenSetTextByLabelFmtBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCommitSlotEntry, { 0x9421F5F0u, 0x7C0802A6u, 0xBF0109F0u, 0x7C7E1B79u }))
			g_hasCommitSlotEntry = true;
		// Keep 0x029098C4/0x02909BB4 unhooked (1:1 entry[slot].field9 == slot == visual panel);
		// hook only 0x0290953C + 0x0204CC08 + 0x0204CD6C so local cursor 0 drives entry[localRoomSlot] & coin[localRoomSlot]!
		if (PoyoBridge::VerifyGuestSig4(0x0290953Cu, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x0290953Cu, &HookCursorIdxToSlot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CC08u, { 0x9421FF50u, 0x7C0802A6u, 0xBF410098u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x0204CC08u, &HookCssOnClickFighter, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CD6Cu, { 0x7C0802A6u, 0x9421FF90u, 0x93C10068u, 0x93E1006Cu }))
			PoyoBridge::RegisterGuestHook(0x0204CD6Cu, &HookCssUnselectFighter, nullptr, true);
		// Native Smash 4 Rules, Stage Switch & Item Switch (RuleSequenceScene)
		if (PoyoBridge::VerifyGuestSig4(0x021F70C8u, { 0x7C0802A6u, 0x9421FF58u, 0x93810098u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x021F70C8u, &HookRuleViewSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F4A14u, { 0x28050001u, 0x41800010u, 0x41820098u, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x021F4A14u, &HookRuleViewIsRowEditable, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F7728u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F7728u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FA928u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FA928u, &HookRuleViewExitScene, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F48FCu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38A00002u }))
			PoyoBridge::RegisterGuestHook(0x021F48FCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8348u, { 0x9421FF98u, 0xBF610034u, 0x7C0802A6u, 0xDBC10048u }))
			PoyoBridge::RegisterGuestHook(0x021F8348u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F879Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F879Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F88A8u, { 0x9421FFA0u, 0xBF410028u, 0x7C0802A6u, 0xDBE10050u }))
			PoyoBridge::RegisterGuestHook(0x021F88A8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8B8Cu, { 0x7C0802A6u, 0x9421FFA0u, 0xDBC10040u, 0x13DEF4A0u }))
			PoyoBridge::RegisterGuestHook(0x021F8B8Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8F10u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			PoyoBridge::RegisterGuestHook(0x021F8F10u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8FD8u, { 0x7C0802A6u, 0x9421FF60u, 0xDBE10090u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F8FD8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F9990u, { 0x7C0802A6u, 0x9421FFB0u, 0xDBE10040u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F9990u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FF994u, { 0x9421FF48u, 0x7C0802A6u, 0xBFA100ACu, 0x900100BCu }))
			PoyoBridge::RegisterGuestHook(0x021FF994u, &HookRuleStageSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x022005D4u, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x022005D4u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFE8Cu, { 0x9421FFB0u, 0xBE010010u, 0x7C0802A6u, 0x7C771B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFE8Cu, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFDB4u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFDB4u, &HookRuleStageSwitchExit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2944u, { 0x9421FEB0u, 0xBEC10128u, 0x7C0802A6u, 0x90010154u }))
			PoyoBridge::RegisterGuestHook(0x021F2944u, &HookRuleItemSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F35CCu, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F35CCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2828u, { 0x9421FEB0u, 0x7C0802A6u, 0xBFA10144u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x021F2828u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2F74u, { 0x9421FFD0u, 0xBF210014u, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2F74u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2E8Cu, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2E8Cu, &HookRuleItemSwitchExit, nullptr, true);
		// Native PopupManager (ui/lumen/popup2)
		g_hasNativePopup =
			PoyoBridge::VerifyGuestSig4(kVaPopupParamCtor, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x7C7F1B79u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerOpen, { 0x9421FE78u, 0xBDE10134u, 0xDBE10178u, 0x13FFFCA0u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerShow, { 0x39800001u, 0x91830AE0u, 0x4E800020u, 0x80630AD8u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerGetResult, { 0x80630AD8u, 0x4E800020u, 0x80630AD4u, 0x4E800020u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerClose, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerIsBusy, { 0x81630AE0u, 0x396BFFFEu, 0x280B0001u, 0x39800001u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFixedStrDtor, { 0x2C030000u, 0x4D820020u, 0x548007FFu, 0x4D820020u });
		// Native CSS Lumen polish (btn_08 wrench, panel nothing/ctr, win counter)
		if (PoyoBridge::VerifyGuestSig4(0x028AB270u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028AB270u, &HookBtn08CustomWidgetRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BAF80u, { 0x9421FFD8u, 0x7C0802A6u, 0xBF610014u, 0x7C7E1B79u }))
			PoyoBridge::RegisterGuestHook(0x028BAF80u, &HookPanelNothingCtrCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BC764u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC764u, &HookPanelNothingSetVisible, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028BC824u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC824u, &HookPanelCtrRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B83F8u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B83F8u, &HookPanelWinCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8508u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8508u, &HookPanelWinRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B7430u, { 0x9421FE60u, 0xBEE1017Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B7430u, &HookPanelNametagRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B204Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B204Cu, &HookCpuDialRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B20E4u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B20E4u, &HookCpuDialHitTest, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcCopyHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcCopyHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcSetVisible, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcSetVisible = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenGetRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x7C6C1B78u, 0x93E1000Cu }))
			g_hasLumenGetRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenWrapRoot, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			g_hasLumenWrapRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenReleaseRawRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasLumenReleaseRawRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChildByPath, { 0x7C0802A6u, 0x9421FF78u, 0xBFA1007Cu, 0x7C7F1B78u }))
			g_hasLumenMcGetChildByPath = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutGetMovieClip, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			g_hasLayoutGetMovieClip = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxPlay, { 0x80630000u, 0x4BFFFD84u, 0x9421FF70u, 0x7C0802A6u }))
			g_hasUiSfxPlay = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxRelease, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasUiSfxRelease = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChild, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C9F2378u }))
			g_hasLumenMcGetChild = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcSetLabel, { 0x7C0802A6u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }))
			g_hasLumenMcSetLabel = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGotoAndStop, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcGotoAndStop = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcReleaseHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcReleaseHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaGetGameState, { 0x9421FFE0u, 0xBF410008u, 0x7C0802A6u, 0x90010024u }))
			g_hasGetGameState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaResolveAppState, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x9001001Cu }))
			g_hasResolveAppState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSetTeamRules, { 0x7C0802A6u, 0x9421FB58u, 0xBFA1049Cu, 0x7C7E1B78u }))
			g_hasSetTeamRules = true;

		if (PoyoBridge::VerifyGuestSig4(0x033FD92Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasSceneReqSetName = true;
		if (PoyoBridge::VerifyGuestSig4(kVaMenuTearDown, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasMenuTearDown = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerPopScene, { 0x81830044u, 0x880C0051u, 0x2C000000u, 0x4C820020u }))
			g_hasPopScene = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerReplaceIfNamed, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }))
			g_hasReplaceSceneIfNamed = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerPushScene, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }))
			g_hasScenePush = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateQueueClear, { 0x39800000u, 0x91830008u, 0x99830010u, 0x9183000Cu }))
			g_hasStateQueueClear = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateQueuePush, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasStateQueuePush = true;
		if (PoyoBridge::VerifyGuestSig4(kVaPracticeSceneUpdateMatchState, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
		{
			PoyoBridge::RegisterGuestHook(kVaPracticeSceneUpdateMatchState, &HookPracticeUpdateMatchState, nullptr, true);
			g_hasPracticeUpdateMatchState = true;
		}
		g_hasPracticeActivateHelpers =
			PoyoBridge::VerifyGuestSig4(kVaStageInit1, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageInit2, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageSetPractice, { 0x9421FEB8u, 0xBF610134u, 0x7C0802A6u, 0x7C7B1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageInit3, { 0x9421FFD0u, 0xBEE1000Cu, 0x7C0802A6u, 0x90010034u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterForceWaitFromEntry, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterEnableControls, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterSetActive, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x7C9E2378u });

		if (const char* lm = std::getenv("CEMU_SMASH4_LOG_MSBT"); lm && lm[0] && lm[0] != '0')
			g_logMsbtLabels = true;

		g_selfTest.enabled = IsSelfTestEnvSet();
		bool bootToOnline = true;
		if (const char* bto = std::getenv("CEMU_SMASH4_BOOT_TO_ONLINE"); bto && bto[0] == '0' && bto[1] == '\0')
			bootToOnline = false;
		g_bootToOnlinePending.store(bootToOnline, std::memory_order_release);
		g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
		g_activeMenuViewId.store(-1, std::memory_order_release);
		g_activeMenuViewVtbl.store(0u, std::memory_order_release);
		g_wifiHiddenBtnMask.store(0u, std::memory_order_release);
		g_eligible.store(true, std::memory_order_release);
		g_enabled.store(true, std::memory_order_release);
		g_state.store(State::Booting, std::memory_order_release);
		EnsureBrawlOnlineCoreInit();
		SeedDefaultBrawlOnlineMsbtOverrides();

		cemuLog_log(LogType::Force, "[Smash4Online] Armed Gameplay-Only Rollback for Smash 4 USA v304 ({}/{} sig4 hooks verified, brawl_online_core={}, selfTest={})",
			verified, std::size(kV304Hooks), BrawlOnlineCore::IsAvailable() ? "linked" : "stub",
			g_selfTest.enabled ? 1 : 0);
	}


} // namespace Smash4Online
