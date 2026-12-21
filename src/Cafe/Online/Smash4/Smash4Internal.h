#pragma once

// Internal shared state and cross-module declarations for the Smash 4 USA v304
// online plugin (src/Cafe/Online/Smash4/*). Not intended for external inclusion.

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/PeerUdpSocket.h"
#include "Cafe/Online/Smash4/Smash4Addresses.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4Persistence.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Smash4Online::Detail
{
	using namespace Smash4Online::Addresses;

	// ---- Guest memory R/W helpers ----
	inline bool IsGuestWritable(uint32_t addr, uint32_t size) noexcept
	{
		return memory_isAddressRangeAccessible(addr, size);
	}

	inline void WriteU8(uint32_t addr, uint8_t val) noexcept
	{
		if (!IsGuestWritable(addr, 1))
			return;
		*reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr)) = val;
	}

	inline void WriteBE16(uint32_t addr, uint16_t val) noexcept
	{
		if (!IsGuestWritable(addr, 2))
			return;
		auto* p = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		p[0] = static_cast<uint8_t>((val >> 8) & 0xFFu);
		p[1] = static_cast<uint8_t>(val & 0xFFu);
	}

	inline void WriteBE32(uint32_t addr, uint32_t val) noexcept
	{
		if (!IsGuestWritable(addr, 4))
			return;
		auto* p = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		p[0] = static_cast<uint8_t>((val >> 24) & 0xFFu);
		p[1] = static_cast<uint8_t>((val >> 16) & 0xFFu);
		p[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
		p[3] = static_cast<uint8_t>(val & 0xFFu);
	}

	inline uint8_t ReadU8(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 1))
			return 0;
		return *reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
	}

	inline uint16_t ReadBE16(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 2))
			return 0;
		const auto* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
	}

	inline uint32_t ReadBE32(uint32_t addr) noexcept
	{
		if (!memory_isAddressRangeAccessible(addr, 4))
			return 0;
		const auto* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(addr));
		return (static_cast<uint32_t>(p[0]) << 24) |
		       (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) |
		       static_cast<uint32_t>(p[3]);
	}

	// ---- Internal shared structs ----
	struct CommittedPanelState
	{
		uint8_t kind = 0xFFu;
		uint8_t fid = 0xFFu;
		uint8_t cid = 0xFFu;
		uint8_t team = 0xFFu;
		uint32_t mockVer = UINT32_MAX;
	};

	enum class NativePopupPurpose : uint8_t
	{
		None = 0,
		OnlineMenuNotice = 1,
		RankedPingCheck = 2,
	};

	struct PendingNativePopup
	{
		bool valid = false;
		uint32_t kind = 0;
		uint32_t focusBtn = 0;
		std::string bodyUtf8;
		NativePopupPurpose purpose = NativePopupPurpose::None;
	};

	struct SourceInputState
	{
		uint64_t lastTickFrame = UINT64_MAX;
		uint32_t prevHold = 0u;
		uint32_t prevDir = 0u;
		int dirHoldFrames = 0;
		int bHoldFramesWhileLocked = 0;
		int practiceCancelHoldFrames = 0;
		bool practiceWaitStartRelease = false;
		bool practiceBlockCssStart = false;
		bool lastFrameConsumedByModal = false;
	};

	struct PanelLumenBinding
	{
		uint32_t lumenDoc = 0;
		uint32_t textId = 0;
		uint32_t poolVa = 0;
		int8_t panelSlot = -1;
		bool isStatus = false;
	};

	struct BoundLumenText
	{
		uint32_t lumenDoc = 0;
		uint32_t textId = 0;
		uint32_t poolVa = 0;
	};

	struct SavedOfflineRules
	{
		bool saved = false;
		std::array<uint8_t, 0x18> live{};
		std::array<uint8_t, 0x18> backup{};
		std::array<uint8_t, 0x10> items{};
		uint32_t globalMode = 0;
	};

	struct MatchResultPlayer
	{
		int8_t kind = 2;
		uint16_t stocks = 0;
		uint8_t rank = 0xFF;
		uint32_t kos = 0;
		uint32_t falls = 0;
		uint16_t sds = 0;
		uint32_t elimFrame = 0;
	};

	struct MatchResultSummary
	{
		bool valid = false;
		bool isTeamBattle = false;
		uint8_t numWinners = 0;
		uint8_t winnerSlot = 0xFF;
		uint8_t winnerTeam = 0xFF;
		uint8_t displayWinnerSlot = 0xFF;
		uint8_t lastPlaceSlot = 0xFF;
		uint32_t gameNumber = 0;
		std::array<MatchResultPlayer, 8> players{};
	};

	struct GameplayTraceEntry
	{
		int32_t frame = -1;
		uint32_t checksum = 0;
		std::string desc;
	};

	struct RemoteSssHover
	{
		bool valid = false;
		uint8_t stageId = 0xFF;
		uint8_t isOmega = 0;
		int16_t cursorX = 0;
		int16_t cursorY = 0;
	};

	enum class PreMatchOutcome : uint8_t
	{
		Ok = 0,
		Mismatch = 1,
		PendingPingCheck = 2,
	};

	struct SelfTestState
	{
		bool enabled = false;
		int stage = 0; // 0=wait_base, 1=game1_launching, 2=game1_running, 3=game2_launching, 4=game2_running, 5=done
		uint64_t game1ThrPostRestore = 0;
		uint64_t game1HashAt0 = 0;
		uint64_t game1ThrAt0 = 0;
		uint64_t game1VcycAt0 = 0;
		uint64_t game1HashAt60 = 0;
		uint64_t game2HashAt60 = 0;
	};

	struct MsbtSlot
	{
		uint32_t slotIdx = 0;
		std::string utf8;
	};

	// ---- Shared global state (defined in Smash4State.cpp) ----
	extern std::mutex g_mtx;
	extern std::atomic<bool> g_enabled;
	extern std::atomic<bool> g_eligible;
	extern bool g_coreInited;
	extern std::atomic<State> g_state;
	extern std::string g_currentScene;
	extern uint32_t g_seqSceneThis;
	extern uint32_t g_sceneMgrThis;
	extern uint32_t g_baseSnapshotSeqSceneThis;
	extern uint32_t g_baseSnapshotSceneMgrThis;
	extern uint32_t g_baseSnapshotCssSceneThis;
	extern uint64_t g_cssEnteredBootFrame;
	extern bool g_seenCssEnterState;
	extern bool g_pendingBaseCapture;
	extern bool g_pendingLaunch;
	extern std::atomic<bool> g_pendingForceLaunchGuest;
	extern std::atomic<bool> g_pendingEnterPractice;
	extern std::atomic<bool> g_awaitingPracticeLaunch;
	extern std::atomic<bool> g_inPracticeQueue;
	extern std::atomic<bool> g_practiceFighterActivated;
	extern std::atomic<bool> g_pendingExitPracticeToCss;
	extern std::atomic<bool> g_awaitingEnterState3;
	extern bool g_hasReplaceSceneIfNamed;
	extern bool g_hasScenePush;
	extern bool g_hasStateQueueClear;
	extern bool g_hasStateQueuePush;
	extern bool g_hasPracticeUpdateMatchState;
	extern bool g_hasPracticeActivateHelpers;
	extern std::atomic<bool> g_bootToOnlinePending;
	extern std::atomic<bool> g_bootToOnlineWantWifiView;
	extern std::atomic<int32_t> g_activeMenuViewId;
	extern std::atomic<uint32_t> g_activeMenuViewVtbl;
	extern std::atomic<uint32_t> g_wifiHiddenBtnMask;
	extern bool g_hasLayoutCtrlGetRootHandle;
	extern bool g_hasLumenMcDtor;
	extern std::atomic<uint32_t> g_pendingReplaceSceneNameVa;
	extern bool g_pendingOnSimStartEngage;
	extern uint32_t g_unpausedTickCount;
	extern bool g_pendingReturnToCss;
	extern bool g_pendingSaltyRunback;
	extern MatchSetup g_activeSetup;
	extern MatchSetup g_queuedSetup;
	extern uint8_t g_rememberedFighterId;
	extern uint8_t g_rememberedCostumeId;
	extern bool g_hasRememberedPick;
	extern bool g_restoredPickThisVisit;
	extern bool g_restoredPickActive;
	extern std::string g_rememberedNameTag;
	extern std::atomic<uint64_t> g_activeMatchSeedAtomic;
	extern std::array<bool, 3> g_prevInMatchPlus;
	extern bool g_prevLocalNetPlus;
	extern bool g_hasRememberedKeyConfig;
	extern std::array<uint8_t, 60> g_rememberedKeyConfig;
	extern bool g_testKeyConfigOverride;
	extern std::array<uint8_t, 60> g_testKeyConfig;
	extern std::atomic<uint8_t> g_gcSlotMask;
	extern std::atomic<uint8_t> g_activeHumanSlotMask;
	extern std::atomic<uint8_t> g_activeLocalSource;
	extern std::atomic<uint32_t> g_activeLocalGcPort;
	extern std::atomic<uint32_t> g_lastPrimaryHoldCanonical;
	extern std::atomic<uint32_t> g_pendingCssSfx;
	extern int g_roomRulesTab;
	extern int g_roomStageSwitchCursor;
	extern std::string g_roomRulesToast;
	extern std::chrono::steady_clock::time_point g_roomRulesToastUntil;
	extern std::string g_lastSyncedRulesSig;
	extern bool g_rulesSigInitialized;
	extern std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
	extern int g_selectedRulesetIdx;
	extern int g_lastRoomLocalSlot;
	extern uint32_t g_roomSlotTransitionFrame;
	extern bool g_panelP1McForced;
	extern std::string g_onlineDir;
	extern std::string g_loadedPickUid;
	extern bool g_loadedPickAttempted;
	extern bool g_pendingSavePick;
	extern uint8_t g_pendingSavePickFid;
	extern uint8_t g_pendingSavePickCid;
	extern uint8_t g_lastSavedPickFid;
	extern uint8_t g_lastSavedPickCid;
	extern std::string g_lastSavedPickUid;
	extern bool g_pendingLocalCommit;
	extern int g_pendingLocalCommitSlot;
	extern uint8_t g_pendingLocalCommitFid;
	extern uint8_t g_pendingLocalCommitCid;
	extern uint8_t g_pendingLocalCommitTeam;
	extern bool g_onlineMenuBlockedNotice;
	extern std::string g_onlineMenuBannerText;
	extern std::chrono::steady_clock::time_point g_onlineMenuBannerUntil;
	extern int g_directKickHoldSlot;
	extern int g_directKickHoldFrames;
	extern bool g_roomShortcutRBlocked;
	extern uint32_t g_panelLumenDoc;
	extern std::array<uint32_t, 4> g_panelNametagObj;
	extern std::array<std::string, 4> g_panelTexts;
	extern std::array<uint8_t, 4> g_panelPortraits;
	extern std::array<CommittedPanelState, 4> g_lastCommittedPanel;
	extern std::array<bool, 4> g_prevRoomOccupied;
	extern bool g_hasCommitSlotEntry;
	extern bool g_hasCssBtn03ClickRules;
	extern bool g_hasLumenMcCopyHandle;
	extern bool g_hasLumenMcSetVisible;
	extern bool g_hasLumenGetRoot;
	extern bool g_hasLumenWrapRoot;
	extern bool g_hasLumenReleaseRawRoot;
	extern bool g_hasLumenMcGetChildByPath;
	extern bool g_hasLayoutGetMovieClip;
	extern bool g_hasNativePopup;
	extern std::atomic<bool> g_inNativeRuleFlow;
	extern std::atomic<bool> g_pendingOpenNativeRules;
	extern PendingNativePopup g_pendingNativePopup;
	extern std::atomic<bool> g_nativePopupOpen;
	extern std::atomic<bool> g_nativePopupDrainRelease;
	extern NativePopupPurpose g_activeNativePopupPurpose;
	extern std::atomic<bool> g_pendingCloseNativePopup;
	extern std::atomic<uint32_t> g_btn08Widget;
	extern std::array<uint32_t, 4> g_panelNothingCtrWidgets;
	extern uint32_t g_panelNothingCtrCount;
	extern std::array<uint32_t, 4> g_panelWinWidgets;
	extern uint32_t g_panelWinCount;
	extern std::array<uint16_t, 4> g_panelLastWins;
	extern uint32_t g_sssBottomBarHiddenCount;
	extern thread_local bool g_inCommitSlotEntry;
	extern thread_local bool g_inPanelTextWrite;
	extern std::array<SourceInputState, 3> g_srcInput;
	extern std::atomic<uint8_t> g_resetInputEdgesMask;

	extern BrawlOnlineCore::SearchMode g_activeSearchMode;
	extern std::string g_activeConnectCode;
	extern bool g_pendingOnlineMenuIntent;
	extern bool g_pendingDirectPromptOnCss;
	extern std::chrono::steady_clock::time_point g_searchStartedAt;
	extern CodePromptKind g_codePrompt;
	extern std::string g_codePromptError;
	extern std::string g_quickChatBanner;
	extern std::chrono::steady_clock::time_point g_quickChatUntil;
	extern bool g_hasSceneReqSetName;
	extern bool g_hasMenuTearDown;
	extern bool g_hasPopScene;
	extern bool g_hasMenuSeqTransition;
	extern bool g_hasMenuBtnSeqUpdate;
	extern bool g_hasSetTeamRules;
	extern bool g_hasGetGameState;
	extern bool g_hasResolveAppState;
	extern bool g_hasStateLrasDone;
	extern std::atomic<bool> g_pendingMenuSeqToCss;
	extern std::atomic<bool> g_pendingMenuViewExit;
	extern bool g_mockRoomActive;
	extern BrawlOnlineCore::RoomSnapshot g_mockRoomSnapshot;
	extern std::array<std::string, 4> g_lastPanelNameText;
	extern std::array<std::string, 4> g_lastPanelStatusText;
	extern std::vector<PanelLumenBinding> g_panelLumenBindings;
	extern std::unordered_set<std::string> g_loggedCssTextCalls;
	extern int8_t g_activePanelWidgetSlot;
	extern int g_cssLastTeamModeApplied;
	extern uint32_t g_liveAppStateVa;
	extern uint32_t g_cssMockVersion;
	extern uint32_t g_cssLastMockVersionApplied;
	extern uint8_t g_lastReportedRoomCoinFid;
	extern uint8_t g_lastReportedRoomCoinCid;
	extern bool g_lastReportedRoomCoinPlaced;
	extern bool g_lastReportedRoomReady;
	extern bool g_pendingRoomKickSync;
	extern bool g_onlineCssSession;
	extern bool g_onCssLive;
	extern bool g_cssAutoJoinedThisEntry;
	extern bool g_onlineCssLock;
	extern bool g_localCoinPlaced;
	extern uint8_t g_localLiveFighterId;
	extern uint8_t g_localLiveCostumeId;
	extern uint32_t g_cssSceneThis;
	extern uint32_t g_cssUpdateFrame;
	extern bool g_cssReadyBannerShown;
	extern bool g_cssLumenTextDirty;
	extern bool g_cssMsbtRefreshPending;
	extern uint32_t g_cssLastSearchSecRendered;
	extern bool g_cssHadTransientErrRendered;
	extern bool g_roomOptHasTeams;
	extern BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode;
	extern bool g_roomOptHasVis;
	extern BrawlOnlineCore::RoomVisibility g_roomOptVisibility;
	extern std::string g_cssLastRoomRenderKey;
	extern bool g_inRoomSessionMode;
	extern std::vector<BoundLumenText> g_cssBoundLumenTexts;
	extern bool g_roomLocalReady;
	extern bool g_wasOnCss;
	extern bool g_inTwosPartyMode;
	extern bool g_directPeerConnected;
	extern std::string g_directOpponentName;
	extern std::string g_rankedOpponentName;
	extern bool g_roomBarFocused;
	extern int g_roomBarFocusIdx;
	extern int g_roomKickHoldFrames;
	extern int g_roomKickHoldSlot;
	extern RoomRulesConfig g_roomRules;
	extern int g_withFriendsCursor;
	extern int g_roomRulesCursor;
	extern int g_pingPopupCursor;
	extern int g_pingPopupGuardFrames;
	extern std::string g_keypadSuggestionFull;
	extern std::string g_keypadGhostSuffix;
	extern uint32_t g_keypadSuggestIndex;
	extern SavedOfflineRules g_savedOfflineRules;

	extern std::atomic<uint32_t> g_pingCheckThresholdMs;
	extern bool g_pingCheckActive;
	extern uint32_t g_pingCheckMeasuredMs;
	extern uint8_t g_pingCheckMyAnswer;
	extern uint8_t g_pingCheckPeerAnswer;
	extern std::chrono::steady_clock::time_point g_pingCheckOpenedAt;
	extern BrawlOnlineCore::MatchHandover g_pingCheckHandover;
	extern MatchSetup g_pingCheckSetup;
	extern bool g_pingCheckEnableCharPick;
	extern bool g_pingCheckSkipStageStrike;

	extern bool g_charPickActive;
	extern bool g_charPickMyLocked;
	extern bool g_charPickPeerLocked;
	extern int g_charPickWinnerSlot;
	extern uint8_t g_charPickPeerFighter;
	extern uint8_t g_charPickPeerCostume;
	extern std::string g_charPickPeerName;
	extern std::chrono::steady_clock::time_point g_charPickDeadline;
	extern BrawlOnlineCore::MatchHandover g_charPickHandover;
	extern bool g_charPickSkipStageStrike;
	extern bool g_pendingEnableCharPick;
	extern bool g_pendingSkipPingCheck;
	extern bool g_injectedEnableCharPick;
	extern bool g_injectedSkipPingCheck;

	extern bool g_desyncDetectedInGame;
	extern int g_desyncCountdownFrames;
	extern uint32_t g_desyncRecoveryCount;
	extern std::atomic<bool> g_testDesyncTrigger;
	extern std::atomic<int> g_pauseQuitHintFrames;
	extern uint64_t g_lastChatSerial;
	extern uint64_t g_lastSeenChatLineId;
	extern std::string g_keypadText;
	extern int g_keypadRow;
	extern int g_keypadCol;
	extern bool g_keypadOpenedFromCss;
	extern std::vector<std::string> g_recentCodes;
	extern int g_recentCodeIdx;
	extern std::string g_onlineCssTransientError;
	extern std::chrono::steady_clock::time_point g_onlineCssErrorUntil;
	extern uint64_t g_lastVpadTickFrame;
	extern bool g_pendingReturnToMenusFromLocked;
	extern uint8_t g_lastLauncherJoinSeq;
	extern uint8_t g_lastLauncherCreateSeq;
	extern uint8_t g_lastLauncherDirectSeq;
	extern bool g_launcherSeqInitialized;
	extern uint32_t g_stageSelectCtorHits;
	extern uint32_t g_friendListCtorHits;
	extern uint32_t g_disabledBtnBlockHits;
	extern uint32_t g_cssOfflineBtnSuppressedHits;
	extern uint32_t g_cssOfflineExitBlockedHits;
	extern uint8_t g_lastObservedStageId;
	extern std::string g_activeMatchId;
	extern uint32_t g_activeGameNumber;
	extern std::string g_lastReportedRoomScene;
	extern uint8_t g_lastReportedRoomScreen;

	extern MatchResultSummary g_lastMatchResult;
	extern std::array<uint16_t, 8> g_setWins;
	extern uint32_t g_recordedResultForGame;
	extern bool g_hasActiveHandover;
	extern BrawlOnlineCore::MatchHandover g_activeHandover;
	extern bool g_hasInjectedTestHandover;
	extern bool g_injectedSkipStageStrike;
	extern BrawlOnlineCore::MatchHandover g_injectedTestHandover;
	extern bool g_pendingBo3NextGame;
	extern bool g_pendingClearHandoverOnReturn;
	extern bool g_pendingReenterStageSelectAfterCss;
	extern std::atomic<bool> g_pendingLrasAbort;
	extern std::atomic<bool> g_pendingMeleeAbortFlags;
	extern std::atomic<bool> g_loggedUnpausedAbort;
	extern std::atomic<bool> g_loggedLrasFadeAbort;
	extern std::atomic<bool> g_abortingToCss;
	extern std::atomic<uint32_t> g_battleCtrlThis;
	extern std::atomic<uint32_t> g_matchCtrlThis;

	extern std::mutex g_gpTraceMtx;
	extern std::array<GameplayTraceEntry, 64> g_gpTraceRing;
	extern int32_t g_lastLoggedChkFrame;
	extern std::atomic<uint32_t> g_lastInMatchVpadHold;
	extern uint64_t g_abortReturnDeadlineFrame;
	extern int g_lrasHoldFrames;
	extern uint64_t g_lrasLastSimFrame;
	extern bool g_peerDisconnectedLatched;
	extern int g_disconnectCountdownFrames;
	extern bool g_finalizeWinnerSeen;
	extern bool g_matchEndedSeen;

	extern std::atomic<bool> g_inOnlineStageStrike;
	extern std::atomic<bool> g_pendingEnterStageSelect;
	extern std::atomic<bool> g_sssLocksDirty;
	extern std::atomic<int> g_sssPendingSfx;
	extern uint32_t g_sssSceneThis;
	extern uint32_t g_sssIconGridPtr;
	extern uint32_t g_sssHeaderDoc;
	extern uint32_t g_sssHeaderTextId;
	extern uint32_t g_sssHeaderPoolSlot;
	extern std::string g_sssLastHeaderText;
	extern std::string g_sssLastTimerText;
	extern bool g_sssDumpedStageTable;
	extern std::unordered_set<uint32_t> g_sssLoggedMaxPIds;
	extern std::unordered_set<std::string> g_sssLoggedTitleTexts;
	extern std::unordered_set<std::string> g_sssLoggedUtf16Texts;
	extern bool g_logMsbtLabels;
	extern bool g_hasBuildMatchFromCss;
	extern bool g_hasStateStackReplaceTop;
	extern bool g_hasEnterState2;
	extern bool g_hasLumenSetTextUtf16BySlot;
	extern bool g_hasUiSfxPlay;
	extern bool g_hasUiSfxRelease;
	extern bool g_hasLumenMcGetChild;
	extern bool g_hasLumenMcSetLabel;
	extern bool g_hasLumenMcGotoAndStop;
	extern bool g_hasLumenMcReleaseHandle;
	extern bool g_hasPendingNetHandover;
	extern BrawlOnlineCore::MatchHandover g_pendingNetHandover;
	extern uint32_t g_sssIllegalClickRejects;

	extern std::array<RemoteSssHover, 4> g_s4ssRemoteHover;
	extern std::atomic<uint8_t> g_s4ssLocalHoverStage;
	extern std::atomic<uint8_t> g_s4ssLocalIsOmega;
	extern uint32_t g_s4ssFrameTick;

	extern std::mutex g_msbtMtx;
	extern std::unordered_map<std::string, MsbtSlot> g_msbtOverrides;
	extern uint32_t g_msbtNextSlot;
	extern std::unordered_set<std::string> g_loggedMsbtLabels;
	extern SelfTestState g_selfTest;

	// ---- Smash4State.cpp ----
	BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot();
	const char* Smash4StageShortName(uint8_t stageId) noexcept;
	const char* Smash4FighterName(uint8_t fid) noexcept;

	// ---- Smash4MatchSetup.cpp ----
	uint32_t Crc32Bytes(const uint8_t* data, size_t len) noexcept;
	uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept;
	uint64_t Fnv1a64(const std::string& s) noexcept;
	uint32_t ComputeAction9Mask(const std::array<uint8_t, 60>& kc) noexcept;
	void WriteUtf16BeNametag(uint32_t slotBase, const std::string& utf8) noexcept;
	void ResolveRandomFighters(MatchSetup& setup, const std::string& matchId) noexcept;
	uint8_t PickTeamColorCostume(uint8_t teamId, uint8_t baseCostume, uint8_t maxCostumes) noexcept;
	void ResolveColorClashes(MatchSetup& setup, bool enforceTeamColors = false) noexcept;
	uint64_t ComputeMatchSetupKey(const MatchSetup& setup, uint8_t gcSlotMask) noexcept;
	void WriteCssRuleBlock(bool writeTeamBattle, bool teamBattle, uint8_t stockCount, uint8_t timeMinutes,
	                       bool teamAttack, bool pauseEnabled, uint8_t style = 1u, uint8_t damageRatio = 10u,
	                       bool scoreDisplay = false, bool damageGauge = true) noexcept;
	bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
	                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut) noexcept;
	void InjectPreBuildMatchSetup(const MatchSetup& setup) noexcept;
	void ApplyPostBuildMatchSetup(const MatchSetup& setup) noexcept;
	bool ReadLocalCssKeyConfig(std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept;
	uint32_t SnapshotGameplayState(std::string& descOut);
	MatchSetup BuildSetupFromHandover(const BrawlOnlineCore::MatchHandover& ho);
	void RecordMatchResultFromGuestLocked() noexcept;
	void ApplyMeleeAbortFlags(uint32_t meleePausePtr) noexcept;

	// ---- Smash4PeerTransport.cpp ----
	void CloseS4pgSocket() noexcept;
	void CloseS4cpSocket() noexcept;
	void SendS4pgAnswer(uint8_t answer, uint32_t rttMs) noexcept;
	void CloseS4ssSocket() noexcept;
	void StartS4ssSocket(uint16_t localPort, int localSlot, const std::vector<BrawlOnlineCore::MatchedPlayer>& players,
	                     uint32_t matchHash) noexcept;
	void SendS4ssPacket() noexcept;
	bool PumpS4ssSocket() noexcept;
	void SendS4cpPacket() noexcept;
	void StartRankedCharPick(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                         int winnerSlot, bool skipStageStrike) noexcept;
	void StartAfterPreMatch(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                        bool enableCharPick, bool skipStageStrike) noexcept;
	void PumpS4pgSocket() noexcept;
	void PumpS4cpSocket() noexcept;
	PreMatchOutcome ExchangePreMatchPicks(const BrawlOnlineCore::MatchHandover& ho, MatchSetup& setup, uint8_t& gcSlotMaskOut,
	                                      bool enforceTeamColors, bool enableCharPick, bool skipPingCheck, bool skipStageStrike) noexcept;

	// ---- Smash4LumenBridge.cpp ----
	void PlayUiSfx(PoyoBridge::GuestHookContext& ctx, uint32_t seCode) noexcept;
	void WriteRawUtf16Be(uint32_t dstVa, std::string_view utf8, size_t maxChars) noexcept;
	void PrepareSlotEntry92(uint8_t* dst, int slotIdx, bool isLocalHeldEmpty, uint8_t kind,
	                        uint8_t fid, uint8_t cid, uint8_t team) noexcept;
	uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept;
	uint32_t LookupMsbtOverrideGuestVa(uint32_t labelPtr) noexcept;
	void SeedDefaultBrawlOnlineMsbtOverrides();
	void QueueNativePopup(uint32_t kind, const std::string& bodyUtf8, uint32_t focusBtn, NativePopupPurpose purpose);
	void DrainAndPollNativePopup(PoyoBridge::GuestHookContext& ctx) noexcept;
	void UpdateSceneNameFromGuestArg(uint32_t strPtr) noexcept;
	void HidePanelNothingCtrNative(PoyoBridge::GuestHookContext& ctx, uint32_t w) noexcept;
	bool ShouldHidePanelPrompt(int slotIdx, bool inRoom);
	PoyoBridge::GuestHookAction HookReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookReturnOne(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookReturnVoid(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookMsbtGetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextUtf16(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextUtf16BySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextByLabelFmtBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLumenSetTextByLabelBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNametagRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCpuDialRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCpuDialHitTest(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBtn08CustomWidgetRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNothingCtrCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelNothingSetVisible(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelCtrRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelWinCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept;

	// ---- Smash4BootAndMenu.cpp ----
	bool ShouldBlockOnlineMenuAction(std::string& bannerOut);
	void HideDisabledWifiMenuTiles(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept;
	bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept;
	PoyoBridge::GuestHookAction HookFriendListCtor(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookIsMenuButtonEnabled(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuSeqTransition(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuViewAddButtonEntry(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuDecideSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookBootSeqEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept;

	// ---- Smash4Css.cpp ----
	int RoomSlotToPanelIdx(const BrawlOnlineCore::RoomSnapshot&, int roomSlot) noexcept;
	int PanelIdxToRoomSlot(const BrawlOnlineCore::RoomSnapshot&, int panelIdx) noexcept;
	std::string BuildNonRoomPanelDisplayName(int panelIdx);
	std::string BuildPanelDisplayName(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady);
	std::string BuildPanelStatusText(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady, bool localCoinPlaced);
	void EnsurePersistedPickLoaded(const std::string& uid);
	void FlushPendingSavedPick();
	void SetTransientCssErrorLocked(const std::string& msg, int seconds = 4);
	void PushRecentCodeLocked(const std::string& code);
	void SaveOfflineRulesIfNeeded() noexcept;
	void RestoreOfflineRulesIfSaved() noexcept;
	void ApplyOnlineCssRulesAndAutoJoin(bool clearRemoteSlots) noexcept;
	void UpdateOnlineCssMsbtOverrides();
	void ClearOnlineCssMsbtOverrides();
	bool IsLocalCoinHeldInHand() noexcept;
	void SyncNativeTeamMode(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle) noexcept;
	void TriggerOnlineCssStart();
	PoyoBridge::GuestHookAction HookCursorIdxToSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssOnClickFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssUnselectFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssNormalSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn02Click(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn08Click(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBtn03ClickRules(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBlockOfflineExitReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssBlockOfflineExitVoid(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelNameClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssTeamFlagClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssFace2CollideClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelWidgetDispatch(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssRegisterSlotNametag(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelNameRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssTeamFlagUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelFrameUpdateTeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssPanelFrameBuildLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssLumenSetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssOnReadyBannerPressed(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssIsReadyToFight(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssSetReadyBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCssUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;

	// ---- Smash4RulesUi.cpp ----
	const char* StageChoiceToWire(uint8_t sc) noexcept;
	uint8_t StageChoiceFromWire(const std::string& s) noexcept;
	std::vector<std::vector<uint8_t>> ValidStrikePatternsForCount(size_t starterCount);
	void EnsureValidStrikesForStarters(RoomRulesConfig& cfg);
	std::string ComputeRoomRulesSignature(const BrawlOnlineCore::RoomSnapshot& room);
	void SyncGuestRulesFromRoomSnapshot(const BrawlOnlineCore::RoomSnapshot& room, bool allowToast);
	void RefreshAvailableRulesets();
	void PushRoomRulesToWire(const RoomRulesConfig& cfg, bool pushStages, bool pushFormat);
	void WriteStageMask16(uint32_t baseVa, const std::vector<uint16_t>& ids) noexcept;
	std::vector<uint16_t> ReadStageMask16(uint32_t baseVa);
	uint8_t RoomStageChoiceToNative(uint8_t sc) noexcept;
	uint8_t NativeStageChoiceToRoom(uint8_t n) noexcept;
	void WriteRoomRulesToAppState(const RoomRulesConfig& cfg) noexcept;
	void SetNativeRuleMsbtOverrides();
	void ClearNativeRuleMsbtOverrides();
	void PrepareAndEnterNativeRules();
	bool IsRoomModeActive() noexcept;
	PoyoBridge::GuestHookAction HookRuleGuestNoWrite(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleGuestBlockEdit(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewIsRowEditable(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleViewExitScene(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleStageSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleStageSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleItemSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookRuleItemSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept;

	// ---- Smash4StageSelect.cpp ----
	std::string FormatSssHeaderText(const BrawlOnlineCore::StageSetupView& ss);
	bool IsStageInList(const std::vector<uint8_t>& list, uint8_t stageId) noexcept;
	void RefreshStageIconLocks(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis) noexcept;
	std::string FormatSssBarTitle(const BrawlOnlineCore::StageSetupView& ss);
	void UpdateSssHeaderNative(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis, const BrawlOnlineCore::StageSetupView& ss) noexcept;
	void FinishOnlineStageStrike(uint16_t decidedStage);
	PoyoBridge::GuestHookAction HookStageSelectCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookEnterState2(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookShouldEnterStageSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageIconGridSetup(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageParamGetMaxPlayers(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectCanSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectDecideStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectBlockCancel(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookStageSelectUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;

	// ---- Smash4MatchHooks.cpp ----
	PoyoBridge::GuestHookAction HookSceneChange(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookMainLoopSeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookLaunchMelee(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnSimStart(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookSetSlotKeyConfig(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookUpdateResult(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookIsResultFinished(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCheckMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookFinalizeWinner(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookCheckLras(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookGetQuitState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookOnExitResult(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookState5ReturnToCss(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookPushCss(PoyoBridge::GuestHookContext&, void*) noexcept;
	PoyoBridge::GuestHookAction HookMeleePauseUnpaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPauseUpdatePaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	PoyoBridge::GuestHookAction HookPracticeUpdateMatchState(PoyoBridge::GuestHookContext& ctx, void*) noexcept;
	MatchSetup BuildSelfTestSetup();

	// ---- Smash4InputRouter.cpp ----
	bool IsRoomCodeCharAllowed(char c) noexcept;
	bool IsKeypadCellEnabled(CodePromptKind kind, int r, int c) noexcept;
	void UpdateKeypadSuggestion(uint8_t scrollMode);

	// ---- Smash4Session.cpp ----
	void EnsureBrawlOnlineCoreInit();
	bool IsSelfTestEnvSet();
	bool IsGameplayRollbackEnvSet();

	// ---- Smash4Replay.cpp ----
	std::string SerializeMatchSetupJson(const MatchSetup& s, uint8_t gcMask);
} // namespace Smash4Online::Detail
