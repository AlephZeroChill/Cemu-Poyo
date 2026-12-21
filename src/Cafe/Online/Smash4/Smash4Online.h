#pragma once

// Layer A (Gameplay-Only Rollback) & Layer C (Native Online UI) controller for
// Super Smash Bros. for Wii U (USA Update v304 / cross_f.rpx hash 0xc80dd694).
//
// All guest hooks are gated by exact 4-instruction big-endian opcode signatures (sig4)
// and fail closed to whole-machine rollback if any signature mismatches (4xM / Project 4 safety).

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

namespace OnlinePlugin
{
	class IPlugin;
}

namespace Rollback
{
	struct PadInput;
}

namespace Smash4Online
{
	struct PlayerSetup
	{
		bool active = false;
		bool isCpu = false;
		uint8_t fighterId = 0xFF;  // Smash 4 CSS UI fighter ID (0 = Mario, 1 = Luigi, ...)
		uint8_t costumeId = 0;     // 0..7 (0..15 for Little Mac)
		uint8_t teamId = 0;        // 0..3
		uint8_t cpuLevel = 0;
		int8_t padSlot = -1;       // 0..7 for human pads
		std::string nametag;       // UTF-8 up to 10 chars (converted to UTF-16BE)
		bool hasKeyConfig = false;
		std::array<uint8_t, 60> keyConfig{};
	};

	struct MatchSetup
	{
		uint8_t stageId = 1;       // UI stage ID (1 = Battlefield)
		uint8_t stageForm = 0;     // 0 = normal, 1 = Omega
		uint8_t bgmId = 0xFF;      // 0xFF = default
		int8_t substageVariant = 0;
		uint8_t stockCount = 2;
		uint8_t timeMinutes = 6;
		bool teamBattle = false;
		bool teamAttack = true;
		bool pauseEnabled = false;
		bool autoSkipResults = true;
		bool saltyRunback = false;
		bool rankedMode = false;
		bool startNetSession = false;
		uint64_t matchSeed = 0x534D345355533330ULL;
		std::array<PlayerSetup, 8> players{};
	};

	enum class State : uint8_t
	{
		Disabled = 0,
		Booting,
		LocalCssIdle,        // Base snapshot captured; zero-rollback native CSS/SSS
		Searching,           // Active BrawlOnline matchmaking search
		RankedCharPick,      // Ranked character-first pick phase (Game 1 blind 45s / Game 2+ winner-first)
		StageStriking,       // Native StageSelectScene stage striking & counterpicking
		LaunchingMatch,      // Base snapshot restored, MatchSetup injected, loading MeleeScene
		InMatchRollback,     // Active gameplay-only rollback (since BattleScene::OnSimStart)
		ReturningToCss,      // Disengaging rollback -> back to zero-rollback CSS
	};

	// Called once after RPLLoader_Link() (from RollbackGameOpt::ApplyBootPatches) to verify sig4
	// signatures and install Layer A guest hooks when USA v304 is loaded and gameplay rollback is enabled.
	void OnTitleLoaded();

	// Called at every frame swap boundary on g_idleLoopFiber[0] (off all guest fiber stacks).
	void OnFrameBoundary(int32_t& coreIndex);

	// Eligibility & current state diagnostics.
	bool IsGameplayRollbackEnabled();
	bool IsGameplayRollbackEligible();
	State GetState();
	const char* StateToString(State s);
	std::string GetCurrentSceneName();
	uint8_t GetActiveHumanSlotMask();
	uint8_t GetGcSlotMask();
	bool IsLocalPreferringGcAdapter();
	void SetLocalInputDelay(int delay);
	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc);

	// Gameplay-state desync detection, deterministic stage clock & PRNG re-seeding.
	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept;
	uint32_t ComputeGameplayChecksum(int32_t simFrame);
	std::string DescribeGameplayState();
	std::string LookupGameplayChecksumTrace(int32_t simFrame);
	void ReseedMatchPrngNow();

	// Read local player's current CSS selection (slot 0) from 0x1048BDCC.
	bool ReadLocalCssPick(uint8_t& fighterIdOut, uint8_t& costumeIdOut);

	// Queue an atomic Base-Snapshot restore + MatchSetup injection + LaunchMelee transition.
	bool RequestMatchLaunch(const MatchSetup& setup);
	void RequestReturnToCss();

	// Matchmaking controls (BrawlOnlineCore).
	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode = {});
	void CancelMatchmaking();

	// Layer C Native Online UI helpers: synthetic NNID/FPD identity + runtime MSBT patching.
	uint32_t GetSyntheticPrincipalId();
	std::string GetSyntheticAccountId();
	void SetMsbtOverride(const std::string& label, const std::string& utf8Text);
	void ClearMsbtOverride(const std::string& label);

	// Non-intrusive BrawlOnline CSS HUD + controller-driven With Friends / Keypad / Room Rules / Ping Check UI (rendered by LatteOverlay).
	enum class CodePromptKind : uint8_t
	{
		None = 0,
		WithFriendsMenu = 1,   // 3-choice selector: Direct 1v1 / Create Room / Join Room (rooms.md §1 #2)
		DirectConnectCode = 2, // Controller-driven keypad for opponent connect code (e.g. ABCD#123)
		JoinRoomCode = 3,      // Controller-driven keypad for 4-letter room code (BCDFGHJKLMNPQRSTVWXZ)
		RoomRulesModal = 4,    // Host/guest Room Rules & Set Format modal (6 tabs: RULES/MORE/MATCH/STAGES/ITEMS/LOCAL)
		RankedPingPopup = 5,   // Ranked high-ping confirmation popup (PLAY / CANCEL)
		RulesetCode = 6,       // Controller-driven keypad for 6-char consonant ruleset code
	};

	struct StageCatalogEntry
	{
		uint16_t stageId = 0;
		const char* shortName = "";
		const char* fullName = "";
		bool defaultStarter = false;
		bool defaultCounterpick = false;
	};
	const std::vector<StageCatalogEntry>& GetStageCatalog();

	struct RoomRulesConfig
	{
		uint8_t style = 1;         // 0=Time, 1=Stock, 2=Coin
		uint8_t stocks = 2;        // 1..99
		uint8_t timeMinutes = 6;   // 0=Infinite, 1..99
		uint8_t damageRatio = 10;  // x10 (5..20 => 0.5x..2.0x)
		bool teamAttack = true;
		bool pauseNormal = false;  // false=Hold/Off, true=Normal
		bool scoreDisplay = false;
		bool damageGauge = true;
		uint8_t itemFrequency = 0; // 0=Off, 1=VeryLow, 2=Low, 3=Medium, 4=High, 5=VeryHigh
		bool hazards = false;
		bool stockControl = false;
		uint8_t bestOf = 1;        // 1=FreePlay, 3=Bo3, 5=Bo5, 7=Bo7
		uint8_t stageChoice = 0;   // 0=LoserPicks, 1=LoserPicksList, 2=StageStrike, 3=RandomLegal, 4=AnyonePicks
		uint8_t bans = 1;          // 0..3
		bool dsr = false;
		bool alternateStages = false;
		std::vector<uint8_t> strikes{ 1, 2, 1 };
		std::vector<uint16_t> starters{ 1, 2, 20, 29, 30 };
		std::vector<uint16_t> counterpicks{ 39, 48 };
		std::string rulesetCode;
		std::string rulesetName;
		bool rulesetCustom = false;
	};

	struct OverlayHudState
	{
		bool active = false;
		State state = State::Disabled;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool onlineCssSession = false; // True when entered CSS via Online menus (For Fun / For Glory / Direct / Room)
		bool onOnlineCss = false;      // True when live on CharacterSelectBaseScene inside an Online session
		bool inRoomMode = false;       // True for 4-panel Room CSS
		bool inPracticeQueue = false;  // True while practicing in Online Training (PracticeScene) during queue
		bool cssLocked = false;        // True while searching or locked-in ready on CSS (edits blocked)
		bool localCoinPlaced = false;  // True when P1 has coin placed on a fighter (not held in hand)
		uint8_t localFighterId = 0xFF;
		uint8_t localCostumeId = 0;
		uint32_t searchElapsedSecs = 0;

		std::string accountTag;      // e.g. "Player (ABCD#123)"
		std::string accountName;     // e.g. "Player"
		std::string connectCode;     // Own connect code e.g. "ABCD#123"
		std::string targetCode;      // Direct target connect code
		float rankedRating = 0.0f;
		bool showRank = true;
		uint32_t rankedSetsPlayed = 0;
		bool rankedRatingReady = false;
		bool loggedIn = false;

		std::string modeLabel;       // e.g. "RANKED 1V1", "UNRANKED 1V1", "DIRECT 1V1", "ROOM"
		std::string statusLine;      // Exact BrawlOnline single-line status (white)
		std::string errorLine;       // Exact BrawlOnline error status (red)
		std::string opponentName;
		std::string opponentCode;
		int opponentPingMs = -1;

		std::string roomSummary;     // e.g. "Room KFQB [2/4, 1 ready]"
		BrawlOnlineCore::RoomSnapshot roomSnapshot{};
		RoomRulesConfig roomRules{};
		bool roomLocalReady = false;
		bool roomBarFocused = false;
		int roomBarFocusIdx = 0;     // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
		float roomKickHoldProgress = 0.0f; // 0..1 while holding A on an occupied slot (48f kick)

		std::string stageStrikeLine; // e.g. "Strike 1 starter (28s): BF, FD, SV, T&C, Lylat"
		std::string spectateLine;    // e.g. "Live spectate stream active"
		std::string quickChatBanner; // transient QuickChat message banner
		bool quickChatOpen = false;
		int quickChatGroup = 0;
		std::array<std::string, 4> quickChatGroupPhrases{};
		uint64_t quickChatSinceMs = 0;
		uint64_t quickChatLastPressMs = 0;
		uint64_t quickChatNowMs = 0;
		uint64_t quickChatOpenMs = 3000;
		uint8_t quickChatPortSlot = 0;
		std::string quickChatErrorNotice;
		std::vector<BrawlOnlineCore::ChatMessageView> recentChatLines;

		// In-match online HUD & disconnect state (rendered ONLY when state == InMatchRollback && inMatchNet)
		bool inMatchNet = false;
		int rollbackDepth = 0;
		int inputDelay = 0;
		uint32_t setGameNumber = 1;
		uint16_t setWinsP1 = 0;
		uint16_t setWinsP2 = 0;
		bool peerDisconnected = false;
		int disconnectCountdownFrames = 0;

		// Controller-driven modal state (With Friends / Keypad / Room Rules / Ranked Ping Check)
		CodePromptKind codePrompt = CodePromptKind::None;
		std::string codePromptTitle;
		std::string codePromptHint;
		std::string codePromptError;
		int withFriendsCursor = 0;   // 0=Direct 1v1, 1=Create Room, 2=Join Room
		int roomRulesCursor = 0;     // row cursor inside active tab
		int roomRulesTab = 0;        // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
		int roomStageSwitchCursor = 0;
		std::string roomRulesToast;
		std::vector<BrawlOnlineCore::RoomRulesetEntry> availableRulesets;
		int selectedRulesetIdx = 0;
		bool roomSetActive = false;
		bool roomSetPaused = false;
		bool roomSetCanResume = false;
		bool roomSetFinished = false;
		uint8_t roomSetWinner = 0xFF;
		std::array<uint8_t, 2> roomSetScore{};
		uint32_t roomSetGame = 1;
		int localInputDelay = 2;     // 0..9 frames
		int pingPopupCursor = 1;     // 0=PLAY, 1=CANCEL (default CANCEL)
		bool pingCheckMySubmitted = false;
		bool pingCheckWaitingPeer = false;
		std::string keypadText;
		std::string keypadGhostSuffix;
		std::string keypadSuggestionFull;
		int keypadCursorRow = 0;
		int keypadCursorCol = 0;
		std::vector<std::string> recentCodes;
		int recentCodeIdx = 0;
		// Online menu blocked / update notice
		bool onlineMenuBlockedNotice = false;
		std::string onlineMenuBannerText;
		// Room Bar & Panel state for visible native-styled Room CSS overlay (no invisible MINUS trap!)
		std::array<uint16_t, 4> roomSlotWins{};
		std::array<bool, 4> roomSlotReady{};
		std::array<bool, 4> roomSlotSitOut{};
		std::array<bool, 4> roomSlotWatching{};
		std::array<uint8_t, 4> roomSlotTeams{};
		std::array<bool, 4> roomSlotOccupied{};
		std::array<bool, 4> roomSlotOpen{};
		std::array<bool, 4> roomSlotIsHost{};
		std::array<std::string, 4> roomPanelNames{};
		std::array<std::string, 4> roomPanelBadges{};
		std::string roomRulesSummaryTag;
		std::string roomHostTag;
		std::string roomBarHoverTooltip;
		int roomKickHoldSlot = -1;

		// Wave 2: Ranked ping check, char-first pick, 2v2 party, Stage Select cards/DSR/hovers, desync & pause hint
		bool inTwosPartyMode = false;
		bool directPeerConnected = false;
		uint32_t pingCheckRttMs = 0;
		int pingCheckSecondsLeft = 0;
		bool charPickActive = false;
		int charPickTurnSlot = -1;
		bool charPickMyLocked = false;
		bool charPickPeerLocked = false;
		int charPickSeconds = 0;
		std::string charPickWinnerFighter;
		bool desyncDetectedInGame = false;
		uint32_t desyncRecoveryCount = 0;
		int desyncCountdownFrames = 0;
		int pauseQuitHintFrames = 0;
		bool localPadIsGc = false;
		float rankedRatingChange = 0.0f;
		bool hasRankedRatingChange = false;
		std::array<std::string, 4> sssPlayerNames{};
		std::array<std::string, 4> sssFighterNames{};
		std::array<bool, 4> sssSlotActive{};
		std::string sssDsrLockedText;
		std::string sssRemoteHoverText;
		std::string sssLegendText;
		int sssRemoteHoverStageId = -1;
		int sssRemoteHoverSlot = -1;
		std::vector<uint8_t> sssStruckStages;
		std::vector<uint8_t> sssDsrLockedStages;
	};
	OverlayHudState GetOverlayHudState();

	// Controller input hooks called from VPADRead, _KPADRead, and GameCubeAdapter::SampleEffectivePorts
	// so Online CSS, With Friends, Keypad, Room Bar, Room Rules, Ping Check, Stage Striking, and QuickChat
	// are 100% controller-operable across GamePad, Pro Controller, and GameCube Adapter.
	enum class LocalPadSource : uint8_t
	{
		Vpad = 0,
		Kpad = 1,
		GameCube = 2,
	};
	LocalPadSource GetActiveLocalPadSource();
	uint32_t GetActiveLocalGcPort();
	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);

	void OpenCodePrompt(CodePromptKind kind);
	void ChooseWithFriendsOption(int optionIndex); // 0=Direct 1v1, 1=Create Room, 2=Join Room
	void SetKeypadText(const std::string& text);
	void KeypadAppendChar(char ch);
	void KeypadBackspace();
	void KeypadClear();
	void SubmitCodePrompt(const std::string& code);
	void CancelCodePrompt();
	void SetRoomRules(const RoomRulesConfig& rules);
	void SetRoomRulesTab(int tab);
	void CycleRoomRuleRow(int row, int delta);
	void RespondRankedPingCheck(bool accept);
	void SetPingCheckThresholdMs(uint32_t ms);
	void TriggerTestDesync(bool enabled);
	bool SendChatText(const std::string& text);
	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4], const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum);
	bool StartReplayPlayback(const std::string& path, std::string& errOut);
	void SetRoomBarFocus(bool focused, int idx = 0);
	void TriggerRoomBarButton(int idx); // 0=Rules, 1=Teams, 2=Vis, 3=SitOut
	void ToggleStageSwitchEntry(uint16_t stageId);
	void SetStageSwitchCursor(int idx);
	void SelectRulesetByIndex(int idx);
	void TriggerRoomSetAction(bool resume);
	void AcceptKeypadSuggestion();
	void CycleKeypadSuggestion(int delta);

	// Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate controls.
	void EnsureOnlineCoreInit();
	bool RoomCreate(bool isPublic = true, bool teams = false);
	bool RoomJoin(const std::string& roomCode);
	bool RoomLeave();
	void RoomSetReady(bool ready);
	bool RoomSetSlot(int slot0to3, bool open);
	bool RoomCycleVisibility();
	bool RoomCycleTeamsMode();
	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis);
	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode);
	bool RoomSetTeamColor(uint8_t team0to2);
	bool RoomSetSitOut(int slot0to3, bool sitOut);
	void EnterStageSelectForStrike(const MatchSetup& setup, int localPort,
	                               const std::vector<uint16_t>& starters = {},
	                               const std::vector<uint16_t>& counterpicks = {},
	                               bool beginSetup = true);
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters = {},
	                     const std::vector<uint16_t>& counterpicks = {},
	                     bool enterStageSelect = false);
	bool StageSetupAct(uint8_t stageId);
	void StageSetupEnd();
	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut);
	void AbortSpectate();

	// Trigger clean LRAS / quit-to-CSS abort (L+R+A+START held 15f or harness helper).
	void TriggerLras();

	// Inject a MatchHandover through the exact production path (S4MS -> S4SS -> GekkoNet -> MeleeScene).
	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike = false,
	                        bool enableCharPick = false, bool skipPingCheck = false);

	// Configure post-match behavior for the active online match.
	void SetSaltyRunback(bool enabled);
	void SetAutoSkipResults(bool enabled);

	// Test-only mock room state injection for headless Room CSS verification (zero effect unless called).
	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap);
	void ClearMockRoomState();

	// Telemetry snapshot for RollbackHarness (`smash4_status`).
	void FillHarnessStatusJson(picojson::object& out);

	// Shutdown / reset state on emulator exit.
	void Shutdown();

	// Generic OnlinePlugin::IPlugin singleton registered into OnlinePlugin.
	OnlinePlugin::IPlugin* GetPlugin();
} // namespace Smash4Online
