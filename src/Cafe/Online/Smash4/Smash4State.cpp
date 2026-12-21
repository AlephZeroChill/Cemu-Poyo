#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{

	// ---- Global state ----
	std::mutex g_mtx;
	std::atomic<bool> g_enabled{ false };
	std::atomic<bool> g_eligible{ false };
	bool g_coreInited = false;
	std::atomic<State> g_state{ State::Disabled };
	std::string g_currentScene;
	uint32_t g_seqSceneThis = 0;
	uint32_t g_sceneMgrThis = 0;
	uint32_t g_baseSnapshotSeqSceneThis = 0;
	uint32_t g_baseSnapshotSceneMgrThis = 0;
	uint32_t g_baseSnapshotCssSceneThis = 0;
	uint64_t g_cssEnteredBootFrame = 0;
	bool g_seenCssEnterState = false;
	bool g_pendingBaseCapture = false;
	bool g_pendingLaunch = false;
	std::atomic<bool> g_pendingForceLaunchGuest{ false };
	std::atomic<bool> g_pendingEnterPractice{ false };
	std::atomic<bool> g_awaitingPracticeLaunch{ false };
	std::atomic<bool> g_inPracticeQueue{ false };
	std::atomic<bool> g_practiceFighterActivated{ false };
	std::atomic<bool> g_pendingExitPracticeToCss{ false };
	std::atomic<bool> g_awaitingEnterState3{ false };
	bool g_hasReplaceSceneIfNamed = false;
	bool g_hasScenePush = false;
	bool g_hasStateQueueClear = false;
	bool g_hasStateQueuePush = false;
	bool g_hasPracticeUpdateMatchState = false;
	bool g_hasPracticeActivateHelpers = false;
	std::atomic<bool> g_bootToOnlinePending{ false };
	std::atomic<bool> g_bootToOnlineWantWifiView{ false };
	std::atomic<int32_t> g_activeMenuViewId{ -1 };
	std::atomic<uint32_t> g_activeMenuViewVtbl{ 0u };
	std::atomic<uint32_t> g_wifiHiddenBtnMask{ 0u };
	bool g_hasLayoutCtrlGetRootHandle = false;
	bool g_hasLumenMcDtor = false;
	std::atomic<uint32_t> g_pendingReplaceSceneNameVa{ 0 };
	bool g_pendingOnSimStartEngage = false;
	uint32_t g_unpausedTickCount = 0;
	bool g_pendingReturnToCss = false;
	bool g_pendingSaltyRunback = false;
	MatchSetup g_activeSetup{};
	MatchSetup g_queuedSetup{};
	uint8_t g_rememberedFighterId = 4u; // Mario CSS ID 4 (never Mii Brawler 0)
	uint8_t g_rememberedCostumeId = 0;
	bool g_hasRememberedPick = false;
	bool g_restoredPickThisVisit = false;
	bool g_restoredPickActive = false;
	std::string g_rememberedNameTag;
	std::atomic<uint64_t> g_activeMatchSeedAtomic{ 0 };
	std::array<bool, 3> g_prevInMatchPlus{};
	bool g_prevLocalNetPlus = false;
	bool g_hasRememberedKeyConfig = false;
	std::array<uint8_t, 60> g_rememberedKeyConfig{};
	bool g_testKeyConfigOverride = false;
	std::array<uint8_t, 60> g_testKeyConfig{};
	std::atomic<uint8_t> g_gcSlotMask{ 0u };
	std::atomic<uint8_t> g_activeHumanSlotMask{ 0u };
	std::atomic<uint8_t> g_activeLocalSource{ static_cast<uint8_t>(LocalPadSource::Vpad) };
	std::atomic<uint32_t> g_activeLocalGcPort{ 0u };
	std::atomic<uint32_t> g_lastPrimaryHoldCanonical{ 0u };
	std::atomic<uint32_t> g_pendingCssSfx{ 0u };
	int g_roomRulesTab = 0; // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
	int g_roomStageSwitchCursor = 0;
	std::string g_roomRulesToast;
	std::chrono::steady_clock::time_point g_roomRulesToastUntil{};
	std::string g_lastSyncedRulesSig;
	bool g_rulesSigInitialized = false;
	std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
	int g_selectedRulesetIdx = 0;
	int g_lastRoomLocalSlot = -1;
	uint32_t g_roomSlotTransitionFrame = 0;
	bool g_panelP1McForced = false;
	// Persistence state (flushed off-hook on OnFrameBoundary / Shutdown)
	std::string g_onlineDir;
	std::string g_loadedPickUid;
	bool g_loadedPickAttempted = false;
	bool g_pendingSavePick = false;
	uint8_t g_pendingSavePickFid = 0xFFu;
	uint8_t g_pendingSavePickCid = 0u;
	uint8_t g_lastSavedPickFid = 0xFFu;
	uint8_t g_lastSavedPickCid = 0u;
	std::string g_lastSavedPickUid;
	// Pending kVaCommitSlotEntry requests issued outside PoyoBridge hook context (e.g. START auto-drop, X/Y team shade)
	bool g_pendingLocalCommit = false;
	int g_pendingLocalCommitSlot = 0;
	uint8_t g_pendingLocalCommitFid = 0xFFu;
	uint8_t g_pendingLocalCommitCid = 0u;
	uint8_t g_pendingLocalCommitTeam = 0u;
	// Online menu logged-out / update-required banner
	bool g_onlineMenuBlockedNotice = false;
	std::string g_onlineMenuBannerText;
	std::chrono::steady_clock::time_point g_onlineMenuBannerUntil{};
	// Direct face2 Hold-A kick state
	int g_directKickHoldSlot = -1;
	int g_directKickHoldFrames = 0;
	// Room R-release guard (avoid cycling teams if R was part of L+R+A+START)
	bool g_roomShortcutRBlocked = false;
	uint32_t g_panelLumenDoc = 0;
	std::array<uint32_t, 4> g_panelNametagObj{};
	std::array<std::string, 4> g_panelTexts{};
	std::array<uint8_t, 4> g_panelPortraits{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };

	std::array<CommittedPanelState, 4> g_lastCommittedPanel{};
	std::array<bool, 4> g_prevRoomOccupied{};
	bool g_hasCommitSlotEntry = false;
	bool g_hasCssBtn03ClickRules = false;
	bool g_hasLumenMcCopyHandle = false;
	bool g_hasLumenMcSetVisible = false;
	bool g_hasLumenGetRoot = false;
	bool g_hasLumenWrapRoot = false;
	bool g_hasLumenReleaseRawRoot = false;
	bool g_hasLumenMcGetChildByPath = false;
	bool g_hasLayoutGetMovieClip = false;
	bool g_hasNativePopup = false;
	std::atomic<bool> g_inNativeRuleFlow{ false };
	std::atomic<bool> g_pendingOpenNativeRules{ false };

	PendingNativePopup g_pendingNativePopup{};
	std::atomic<bool> g_nativePopupOpen{ false };
	std::atomic<bool> g_nativePopupDrainRelease{ false };
	NativePopupPurpose g_activeNativePopupPurpose = NativePopupPurpose::None;
	std::atomic<bool> g_pendingCloseNativePopup{ false };
	std::atomic<uint32_t> g_btn08Widget{ 0u };
	std::array<uint32_t, 4> g_panelNothingCtrWidgets{};
	uint32_t g_panelNothingCtrCount = 0u;
	std::array<uint32_t, 4> g_panelWinWidgets{};
	uint32_t g_panelWinCount = 0u;
	std::array<uint16_t, 4> g_panelLastWins{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
	uint32_t g_sssBottomBarHiddenCount = 0u;
	thread_local bool g_inCommitSlotEntry = false;
	thread_local bool g_inPanelTextWrite = false;

	std::array<SourceInputState, 3> g_srcInput{}; // 0=VPAD, 1=KPAD, 2=GC
	std::atomic<uint8_t> g_resetInputEdgesMask{ 0u };

	// Layer C: Search/mode HUD + Direct/Room code prompt state
	BrawlOnlineCore::SearchMode g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
	std::string g_activeConnectCode;
	bool g_pendingOnlineMenuIntent = false;
	bool g_pendingDirectPromptOnCss = false;
	std::chrono::steady_clock::time_point g_searchStartedAt{};
	CodePromptKind g_codePrompt = CodePromptKind::None;
	std::string g_codePromptError;
	std::string g_quickChatBanner;
	std::chrono::steady_clock::time_point g_quickChatUntil{};
	bool g_hasSceneReqSetName = false;
	bool g_hasMenuTearDown = false;
	bool g_hasPopScene = false;
	bool g_hasMenuSeqTransition = false;
	bool g_hasMenuBtnSeqUpdate = false;
	bool g_hasSetTeamRules = false;
	bool g_hasGetGameState = false;
	bool g_hasResolveAppState = false;
	bool g_hasStateLrasDone = false;
	std::atomic<bool> g_pendingMenuSeqToCss{ false };
	std::atomic<bool> g_pendingMenuViewExit{ false };
	// Test-only mock room state (zero effect unless smash4_mock_room_state is called)
	bool g_mockRoomActive = false;
	BrawlOnlineCore::RoomSnapshot g_mockRoomSnapshot{};
	// Per-panel Room CSS Lumen text bindings & live state tracking
	std::array<std::string, 4> g_lastPanelNameText{};
	std::array<std::string, 4> g_lastPanelStatusText{};

	std::vector<PanelLumenBinding> g_panelLumenBindings;
	std::unordered_set<std::string> g_loggedCssTextCalls;
	int8_t g_activePanelWidgetSlot = -1;
	int g_cssLastTeamModeApplied = -1; // -1=unknown, 0=FFA, 1=Teams
	uint32_t g_liveAppStateVa = 0;     // Resolved via sub_02868080(sub_0300266C(0x104D162C))
	uint32_t g_cssMockVersion = 0;
	uint32_t g_cssLastMockVersionApplied = 0;
	uint8_t g_lastReportedRoomCoinFid = 0xFF;
	uint8_t g_lastReportedRoomCoinCid = 0;
	bool g_lastReportedRoomCoinPlaced = false;
	bool g_lastReportedRoomReady = false;
	bool g_pendingRoomKickSync = false;
	// Milestone 3 & Full Online CSS state: Rooms, Stage Striking, QuickChat, Controller Keypad & CSS Lock
	bool g_onlineCssSession = false;
	bool g_onCssLive = false;
	bool g_cssAutoJoinedThisEntry = false;
	bool g_onlineCssLock = false;
	bool g_localCoinPlaced = false;
	uint8_t g_localLiveFighterId = 0xFF;
	uint8_t g_localLiveCostumeId = 0;
	uint32_t g_cssSceneThis = 0;
	uint32_t g_cssUpdateFrame = 0;
	bool g_cssReadyBannerShown = false;
	bool g_cssLumenTextDirty = false;
	bool g_cssMsbtRefreshPending = false;
	uint32_t g_cssLastSearchSecRendered = UINT32_MAX;
	bool g_cssHadTransientErrRendered = false;
	bool g_roomOptHasTeams = false;
	BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode = BrawlOnlineCore::RoomTeamsMode::Ffa;
	bool g_roomOptHasVis = false;
	BrawlOnlineCore::RoomVisibility g_roomOptVisibility = BrawlOnlineCore::RoomVisibility::Public;
	std::string g_cssLastRoomRenderKey;

	BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot()
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				return g_mockRoomSnapshot;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			return BrawlOnlineCore::GetRoomSnapshot();
		return {};
	}

	// True room slot ordering (panelIdx == roomSlot), matching PPOnline so P1..P4 match identically on every screen.

	bool g_inRoomSessionMode = false;


	std::vector<BoundLumenText> g_cssBoundLumenTexts;
	bool g_roomLocalReady = false;
	bool g_wasOnCss = false;
	bool g_inTwosPartyMode = false;
	bool g_directPeerConnected = false;
	std::string g_directOpponentName;
	std::string g_rankedOpponentName;
	bool g_roomBarFocused = false;
	int g_roomBarFocusIdx = 0; // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
	int g_roomKickHoldFrames = 0;
	int g_roomKickHoldSlot = -1;
	RoomRulesConfig g_roomRules{};
	int g_withFriendsCursor = 0;
	int g_roomRulesCursor = 0;
	int g_pingPopupCursor = 1;
	int g_pingPopupGuardFrames = 0;
	std::string g_keypadSuggestionFull;
	std::string g_keypadGhostSuffix;
	uint32_t g_keypadSuggestIndex = 0u;


	SavedOfflineRules g_savedOfflineRules{};

	std::atomic<uint32_t> g_pingCheckThresholdMs{ 180u };
	bool g_pingCheckActive = false;
	uint32_t g_pingCheckMeasuredMs = 0;
	uint8_t g_pingCheckMyAnswer = 0;   // 0=none, 1=play, 2=cancel
	uint8_t g_pingCheckPeerAnswer = 0; // 0=none, 1=play, 2=cancel
	std::chrono::steady_clock::time_point g_pingCheckOpenedAt{};
	BrawlOnlineCore::MatchHandover g_pingCheckHandover{};
	MatchSetup g_pingCheckSetup{};
	bool g_pingCheckEnableCharPick = false;
	bool g_pingCheckSkipStageStrike = false;

	bool g_charPickActive = false;
	bool g_charPickMyLocked = false;
	bool g_charPickPeerLocked = false;
	int g_charPickWinnerSlot = -1; // -1 = Game 1 blind, >=0 = Game 2+ winner-first
	uint8_t g_charPickPeerFighter = 0xFF;
	uint8_t g_charPickPeerCostume = 0;
	std::string g_charPickPeerName;
	std::chrono::steady_clock::time_point g_charPickDeadline{};
	BrawlOnlineCore::MatchHandover g_charPickHandover{};
	bool g_charPickSkipStageStrike = false;
	bool g_pendingEnableCharPick = false;
	bool g_pendingSkipPingCheck = false;
	bool g_injectedEnableCharPick = false;
	bool g_injectedSkipPingCheck = false;

	bool g_desyncDetectedInGame = false;
	int g_desyncCountdownFrames = 0;
	uint32_t g_desyncRecoveryCount = 0;
	std::atomic<bool> g_testDesyncTrigger{ false };
	std::atomic<int> g_pauseQuitHintFrames{ 0 };
	uint64_t g_lastChatSerial = 0;
	uint64_t g_lastSeenChatLineId = 0;
	std::string g_keypadText;
	int g_keypadRow = 0;
	int g_keypadCol = 0;
	bool g_keypadOpenedFromCss = false;
	std::vector<std::string> g_recentCodes;
	int g_recentCodeIdx = 0;
	std::string g_onlineCssTransientError;
	std::chrono::steady_clock::time_point g_onlineCssErrorUntil{};
	// Controller edge/repeat tracking (deduplicated once per bootSwapCount)
	uint64_t g_lastVpadTickFrame = UINT64_MAX;
	bool g_pendingReturnToMenusFromLocked = false;
	uint8_t g_lastLauncherJoinSeq = 0;
	uint8_t g_lastLauncherCreateSeq = 0;
	uint8_t g_lastLauncherDirectSeq = 0;
	bool g_launcherSeqInitialized = false;
	uint32_t g_stageSelectCtorHits = 0;
	uint32_t g_friendListCtorHits = 0;
	uint32_t g_disabledBtnBlockHits = 0;
	uint32_t g_cssOfflineBtnSuppressedHits = 0;
	uint32_t g_cssOfflineExitBlockedHits = 0;
	uint8_t g_lastObservedStageId = 0xFF;
	std::string g_activeMatchId;
	uint32_t g_activeGameNumber = 0;
	std::string g_lastReportedRoomScene;
	uint8_t g_lastReportedRoomScreen = 0xFF;

	// Layer C Phase 4: MatchResult winner tracking, Bo3 progression, LRAS & disconnect state

	MatchResultSummary g_lastMatchResult{};
	std::array<uint16_t, 8> g_setWins{};
	uint32_t g_recordedResultForGame = 0;
	bool g_hasActiveHandover = false;
	BrawlOnlineCore::MatchHandover g_activeHandover{};
	bool g_hasInjectedTestHandover = false;
	bool g_injectedSkipStageStrike = false;
	BrawlOnlineCore::MatchHandover g_injectedTestHandover{};
	bool g_pendingBo3NextGame = false;
	bool g_pendingClearHandoverOnReturn = false;
	bool g_pendingReenterStageSelectAfterCss = false;
	std::atomic<bool> g_pendingLrasAbort{ false };
	std::atomic<bool> g_pendingMeleeAbortFlags{ false };
	std::atomic<bool> g_loggedUnpausedAbort{ false };
	std::atomic<bool> g_loggedLrasFadeAbort{ false };
	std::atomic<bool> g_abortingToCss{ false };
	std::atomic<uint32_t> g_battleCtrlThis{ 0 };
	std::atomic<uint32_t> g_matchCtrlThis{ 0 };


	std::mutex g_gpTraceMtx;
	std::array<GameplayTraceEntry, 64> g_gpTraceRing{};
	int32_t g_lastLoggedChkFrame = -1;

	std::atomic<uint32_t> g_lastInMatchVpadHold{ 0 };
	uint64_t g_abortReturnDeadlineFrame = 0;
	int g_lrasHoldFrames = 0;
	uint64_t g_lrasLastSimFrame = UINT64_MAX;
	bool g_peerDisconnectedLatched = false;
	int g_disconnectCountdownFrames = 0;
	bool g_finalizeWinnerSeen = false;
	bool g_matchEndedSeen = false;

	// Layer C Phase 3: Native StageSelectScene stage striking & real-time P2P "S4SS" UDP sync state
	std::atomic<bool> g_inOnlineStageStrike{ false };
	std::atomic<bool> g_pendingEnterStageSelect{ false };
	std::atomic<bool> g_sssLocksDirty{ false };
	std::atomic<int> g_sssPendingSfx{ -1 };
	uint32_t g_sssSceneThis = 0;
	uint32_t g_sssIconGridPtr = 0;
	uint32_t g_sssHeaderDoc = 0;
	uint32_t g_sssHeaderTextId = 0;
	uint32_t g_sssHeaderPoolSlot = UINT32_MAX;
	std::string g_sssLastHeaderText;
	std::string g_sssLastTimerText;
	bool g_sssDumpedStageTable = false;
	std::unordered_set<uint32_t> g_sssLoggedMaxPIds;
	std::unordered_set<std::string> g_sssLoggedTitleTexts;
	std::unordered_set<std::string> g_sssLoggedUtf16Texts;
	bool g_logMsbtLabels = false;
	bool g_hasBuildMatchFromCss = false;
	bool g_hasStateStackReplaceTop = false;
	bool g_hasEnterState2 = false;
	bool g_hasLumenSetTextUtf16BySlot = false;
	bool g_hasUiSfxPlay = false;
	bool g_hasUiSfxRelease = false;
	bool g_hasLumenMcGetChild = false;
	bool g_hasLumenMcSetLabel = false;
	bool g_hasLumenMcGotoAndStop = false;
	bool g_hasLumenMcReleaseHandle = false;
	bool g_hasPendingNetHandover = false;
	BrawlOnlineCore::MatchHandover g_pendingNetHandover{};
	uint32_t g_sssIllegalClickRejects = 0;


	std::array<RemoteSssHover, 4> g_s4ssRemoteHover{};
	std::atomic<uint8_t> g_s4ssLocalHoverStage{ 0xFF };
	std::atomic<uint8_t> g_s4ssLocalIsOmega{ 0 };
	uint32_t g_s4ssFrameTick = 0;


	const char* Smash4StageShortName(uint8_t stageId) noexcept
	{
		switch (stageId)
		{
		case 1:  return "BF";
		case 2:  return "FD";
		case 3:  return "MarioGal";
		case 4:  return "Mushroom";
		case 5:  return "Delfino";
		case 6:  return "Mariocir";
		case 7:  return "MarioU";
		case 8:  return "LuigiMan";
		case 9:  return "JungleH";
		case 11: return "Kongo";
		case 12: return "Skyloft";
		case 13: return "BridgeEl";
		case 14: return "Temple";
		case 15: return "Pyrosph";
		case 16: return "Norfair";
		case 17: return "PortTown";
		case 18: return "Woolly";
		case 19: return "YoshiIsl";
		case 20: return "Lylat";
		case 21: return "Kalos";
		case 23: return "Halberd";
		case 24: return "Stadium2";
		case 25: return "Coliseum";
		case 26: return "CastleSg";
		case 27: return "FlatZone";
		case 28: return "Palutena";
		case 29: return "T&C";
		case 30: return "SV";
		case 31: return "Gaur";
		case 32: return "Boxing";
		case 33: return "Windy";
		case 34: return "Wuhu";
		case 35: return "Wily";
		case 36: return "Boxing";
		case 37: return "Xeno";
		case 38: return "Cave";
		case 39: return "DuckHunt";
		case 40: return "Pilot";
		case 41: return "Wreck";
		case 43: return "Onett";
		case 45: return "PacLand";
		case 47: return "BigBF";
		case 48: return "DL64";
		case 49: return "Suzaku";
		case 50: return "Midgar";
		case 51: return "Umbra";
		default: return "Stage";
		}
	}

	const char* Smash4FighterName(uint8_t fid) noexcept
	{
		switch (fid)
		{
		case 0: case 200: return "Random";
		case 1:  return "Mii Brawler";
		case 2:  return "Mii Sword";
		case 3:  return "Mii Gunner";
		case 4:  return "Mario";
		case 5:  return "Donkey Kong";
		case 6:  return "Link";
		case 7:  return "Samus";
		case 8:  return "Yoshi";
		case 9:  return "Kirby";
		case 10: return "Fox";
		case 11: return "Pikachu";
		case 12: return "Luigi";
		case 13: return "Captain Falcon";
		case 14: return "Ness";
		case 15: return "Peach";
		case 16: return "Bowser";
		case 17: return "Zelda";
		case 18: return "Sheik";
		case 19: return "Marth";
		case 20: return "Ganondorf";
		case 21: return "Falco";
		case 22: return "Dr. Mario";
		case 23: return "Jigglypuff";
		case 24: return "Meta Knight";
		case 25: return "Pit";
		case 26: return "Zero Suit Samus";
		case 27: return "Olimar";
		case 28: return "Diddy Kong";
		case 29: return "King Dedede";
		case 30: return "Ike";
		case 31: return "Lucario";
		case 32: return "R.O.B.";
		case 33: return "Toon Link";
		case 34: return "Charizard";
		case 35: return "Sonic";
		case 36: return "Wii Fit Trainer";
		case 37: return "Rosalina & Luma";
		case 38: return "Villager";
		case 39: return "Little Mac";
		case 40: return "Greninja";
		case 41: return "Palutena";
		case 42: return "Pac-Man";
		case 43: return "Robin";
		case 44: return "Shulk";
		case 45: return "Bowser Jr.";
		case 46: return "Duck Hunt";
		case 47: return "Mega Man";
		case 48: return "Dark Pit";
		case 49: return "Lucina";
		case 50: return "Mewtwo";
		case 51: return "Lucas";
		case 52: return "Roy";
		case 53: return "Ryu";
		case 54: return "Cloud";
		case 55: return "Corrin";
		case 56: return "Bayonetta";
		default: return "Fighter";
		}
	}


	std::mutex g_msbtMtx;
	std::unordered_map<std::string, MsbtSlot> g_msbtOverrides;
	uint32_t g_msbtNextSlot = 0;
	std::unordered_set<std::string> g_loggedMsbtLabels;


	SelfTestState g_selfTest;


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	const std::vector<StageCatalogEntry>& GetStageCatalog()
	{
		static const std::vector<StageCatalogEntry> kCatalog = {
			// Default Starters (5)
			{ 1,  "BF",       "Battlefield",          true,  false },
			{ 2,  "FD",       "Final Destination",    true,  false },
			{ 20, "Lylat",    "Lylat Cruise",         true,  false },
			{ 29, "T&C",      "Town and City",        true,  false },
			{ 30, "SV",       "Smashville",           true,  false },
			// Default Counterpicks (2)
			{ 39, "DuckHunt", "Duck Hunt",            false, true  },
			{ 48, "DL64",     "Dream Land 64",        false, true  },
			// Additional toggleable (14)
			{ 46, "Umbra",    "Umbra Clock Tower",    false, false },
			{ 23, "Halberd",  "Halberd",              false, false },
			{ 5,  "Delfino",  "Delfino Plaza",        false, false },
			{ 26, "CastleSg", "Castle Siege",         false, false },
			{ 11, "Kongo64",  "Kongo Jungle 64",      false, false },
			{ 41, "Miiverse", "Miiverse",             false, false },
			{ 19, "YoshiIsl", "Yoshi's Island",       false, false },
			{ 12, "Skyloft",  "Skyloft",              false, false },
			{ 34, "Wuhu",     "Wuhu Island",          false, false },
			{ 21, "Kalos",    "Kalos Pokemon League", false, false },
			{ 24, "Stadium2", "Pokemon Stadium 2",    false, false },
			{ 3,  "MarioGal", "Mario Galaxy",         false, false },
			{ 8,  "LuigiMan", "Luigi's Mansion",      false, false },
			{ 6,  "MarioCir", "Mario Circuit",        false, false },
		};
		return kCatalog;
	}


} // namespace Smash4Online
