#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	// 4x10 controller keypad table (shared with LatteOverlay rendering)
	constexpr int kKeypadRows = 4;
	constexpr int kKeypadCols = 10;
	constexpr char kKeypadGrid[kKeypadRows][kKeypadCols] = {
		{ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P' },
		{ 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', '#' },
		{ 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '1', '2', '3' },
		{ '4', '5', '6', '7', '8', '9', '0', '<', '!', '+' }, // '<'=DEL, '!'=CLR, '+'=OK
	};

	bool IsRoomCodeCharAllowed(char c) noexcept
	{
		switch (c)
		{
		case 'B': case 'C': case 'D': case 'F': case 'G':
		case 'H': case 'J': case 'K': case 'L': case 'M':
		case 'N': case 'P': case 'Q': case 'R': case 'S':
		case 'T': case 'V': case 'W': case 'X': case 'Z':
			return true;
		default:
			return false;
		}
	}

	bool IsKeypadCellEnabled(CodePromptKind kind, int r, int c) noexcept
	{
		if (r < 0 || r >= kKeypadRows || c < 0 || c >= kKeypadCols)
			return false;
		const char ch = kKeypadGrid[r][c];
		if (ch == '<' || ch == '!' || ch == '+')
			return true;
		if (kind == CodePromptKind::JoinRoomCode || kind == CodePromptKind::RulesetCode)
			return IsRoomCodeCharAllowed(ch);
		return true; // DirectConnectCode allows A-Z, 0-9, #
	}


	void UpdateKeypadSuggestion(uint8_t scrollMode)
	{
		CodePromptKind kind = CodePromptKind::None;
		std::string text;
		uint32_t curIdx = 0u;
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			kind = g_codePrompt;
			text = g_keypadText;
			curIdx = g_keypadSuggestIndex;
			onlineDir = g_onlineDir;
		}
		if (kind != CodePromptKind::DirectConnectCode)
		{
			std::lock_guard lk(g_mtx);
			g_keypadSuggestionFull.clear();
			g_keypadGhostSuffix.clear();
			g_keypadSuggestIndex = 0u;
			return;
		}

		std::string full;
		uint32_t newIdx = curIdx;
		std::vector<std::string> refreshedCodes;
		bool hasRefreshedCodes = false;

		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto sug = BrawlOnlineCore::RecentCodesSuggest(acc.uid, text, curIdx, scrollMode);
			if (sug.found)
			{
				full = sug.code;
				newIdx = sug.index;
			}
			if (scrollMode == 3u)
			{
				refreshedCodes = BrawlOnlineCore::RecentCodesList(acc.uid);
				hasRefreshedCodes = true;
			}
		}
		else
		{
			std::vector<std::string> codes;
			{
				std::lock_guard lk(g_mtx);
				codes = g_recentCodes;
			}
			if (codes.empty() && !onlineDir.empty())
			{
				codes = Smash4Persistence::LoadDirectCodes(onlineDir, "");
				refreshedCodes = codes;
				hasRefreshedCodes = true;
			}
			std::vector<std::string> matches;
			for (const auto& c : codes)
			{
				if (text.empty() || (c.size() >= text.size() && c.compare(0, text.size(), text) == 0))
					matches.push_back(c);
			}
			if (!matches.empty())
			{
				const uint32_t n = static_cast<uint32_t>(matches.size());
				if (scrollMode == 3u) newIdx = 0u;
				else if (scrollMode == 1u) newIdx = (curIdx + 1u) % n;
				else if (scrollMode == 2u) newIdx = (curIdx + n - 1u) % n;
				else newIdx = std::min(curIdx, n - 1u);
				full = matches[newIdx];
			}
			else
			{
				newIdx = 0u;
			}
		}

		std::string ghost;
		if (!full.empty() && full.size() >= text.size())
		{
			bool prefixMatch = true;
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (std::toupper(static_cast<unsigned char>(full[i])) !=
				    std::toupper(static_cast<unsigned char>(text[i])))
				{
					prefixMatch = false;
					break;
				}
			}
			if (prefixMatch)
				ghost = full.substr(text.size());
		}
		std::lock_guard lk(g_mtx);
		g_keypadSuggestionFull = std::move(full);
		g_keypadGhostSuffix = std::move(ghost);
		g_keypadSuggestIndex = newIdx;
		if (hasRefreshedCodes)
		{
			g_recentCodes = std::move(refreshedCodes);
			g_recentCodeIdx = g_recentCodes.empty() ? 0 : static_cast<int>(std::min<uint32_t>(newIdx, static_cast<uint32_t>(g_recentCodes.size() - 1)));
		}
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void OpenCodePrompt(CodePromptKind kind)
	{
		if (kind == CodePromptKind::RoomRulesModal)
		{
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			return;
		}
		if (kind == CodePromptKind::RankedPingPopup && g_hasNativePopup)
		{
			uint32_t rttMs = 0u;
			{
				std::lock_guard lk(g_mtx);
				rttMs = g_pingCheckMeasuredMs;
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
			}
			QueueNativePopup(1u, "High Ping (" + std::to_string(rttMs) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
			return;
		}
		{
			std::lock_guard lk(g_mtx);
			g_codePrompt = kind;
			g_codePromptError.clear();
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			if (kind == CodePromptKind::WithFriendsMenu)
			{
				g_withFriendsCursor = std::clamp(g_withFriendsCursor, 0, 2);
			}
			else if (kind == CodePromptKind::DirectConnectCode || kind == CodePromptKind::JoinRoomCode || kind == CodePromptKind::RulesetCode)
			{
				g_keypadText.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_keypadSuggestIndex = 0u;
				g_keypadRow = 0;
				g_keypadCol = 0;
				if (!IsKeypadCellEnabled(kind, g_keypadRow, g_keypadCol))
				{
					for (int r = 0; r < kKeypadRows; ++r)
					{
						bool found = false;
						for (int c = 0; c < kKeypadCols; ++c)
						{
							if (IsKeypadCellEnabled(kind, r, c))
							{
								g_keypadRow = r;
								g_keypadCol = c;
								found = true;
								break;
							}
						}
						if (found) break;
					}
				}
			}
			else if (kind == CodePromptKind::RankedPingPopup)
			{
				g_pingPopupCursor = 1; // Default to CANCEL
				g_pingPopupGuardFrames = 30;
			}
		}
		if (kind == CodePromptKind::DirectConnectCode)
			UpdateKeypadSuggestion(3u);
	}

	void SetKeypadText(const std::string& text)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			std::string clean;
			const size_t maxLen = (g_codePrompt == CodePromptKind::JoinRoomCode) ? 4u
				: ((g_codePrompt == CodePromptKind::RulesetCode) ? 6u : 12u);
			for (char raw : text)
			{
				char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
				if (clean.size() >= maxLen)
					break;
				if (g_codePrompt == CodePromptKind::JoinRoomCode || g_codePrompt == CodePromptKind::RulesetCode)
				{
					if (IsRoomCodeCharAllowed(ch))
						clean.push_back(ch);
				}
				else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#')
				{
					clean.push_back(ch);
				}
			}
			g_keypadText = std::move(clean);
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadAppendChar(char raw)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
			if (g_codePrompt == CodePromptKind::JoinRoomCode)
			{
				if (!IsRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Room codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				if (g_keypadText.size() < 4u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::RulesetCode)
			{
				if (!IsRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				if (g_keypadText.size() < 6u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::DirectConnectCode)
			{
				if (ch == '#' && g_keypadText.find('#') != std::string::npos)
					return;
				if (((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#') && g_keypadText.size() < 10u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
				isDirect = true;
			}
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadBackspace()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_keypadText.empty())
			{
				g_keypadText.pop_back();
				g_codePromptError.clear();
			}
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadClear()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			g_keypadText.clear();
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void AcceptKeypadSuggestion()
	{
		bool accepted = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt == CodePromptKind::DirectConnectCode && !g_keypadSuggestionFull.empty())
			{
				g_keypadText = g_keypadSuggestionFull;
				g_codePromptError.clear();
				accepted = true;
			}
		}
		if (accepted)
		{
			UpdateKeypadSuggestion(3u);
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
	}

	void CycleKeypadSuggestion(int delta)
	{
		UpdateKeypadSuggestion(delta >= 0 ? 1u : 2u);
	}


	void ChooseWithFriendsOption(int optionIndex)
	{
		if (optionIndex == 0)
		{
			// Direct 1v1 (docs/game-code.md §6 & rooms.md §1 #2-3):
			// Jump straight into Direct 1v1 CSS in IDLE (player picks character -> presses START for keypad),
			// unless CEMU_BRAWL_ONLINE_DIRECT_CODE is explicitly set for automation.
			std::string envCode;
			if (const char* dc = std::getenv("CEMU_BRAWL_ONLINE_DIRECT_CODE"); dc && dc[0])
				envCode = dc;
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_inTwosPartyMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Direct;
				g_activeConnectCode = envCode;
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			WriteBE32(kVaGlobalModeId, 0x01u);
			if (!envCode.empty())
				StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, envCode);
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Direct 1v1 -> jumping to Direct CSS (idle={})",
				envCode.empty() ? 1 : 0);
		}
		else if (optionIndex == 1)
		{
			// Create Room -> open 4-Panel Room CSS immediately & post ROOM_CREATE (public, slots 1-2 open, 3-4 closed)
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_inTwosPartyMode = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			RoomCreate(true, false);
			UpdateOnlineCssMsbtOverrides();
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Create Room -> jumping immediately to 4-Panel Room CSS");
		}
		else if (optionIndex == 2)
		{
			// Join Room -> 4-letter Room Code controller keypad (BCDFGHJKLMNPQRSTVWXZ only, no vowels/Y)
			{
				std::lock_guard lk(g_mtx);
				g_inTwosPartyMode = false;
				g_keypadOpenedFromCss = false;
			}
			OpenCodePrompt(CodePromptKind::JoinRoomCode);
		}
	}

	void SubmitCodePrompt(const std::string& code)
	{
		CodePromptKind kind = CodePromptKind::None;
		bool alreadyOnCss = false;
		bool wasInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			kind = g_codePrompt;
			alreadyOnCss = g_onCssLive && g_onlineCssSession;
			wasInRoom = g_inRoomSessionMode;
		}
		if (code.empty())
		{
			std::lock_guard lk(g_mtx);
			g_codePromptError = (kind == CodePromptKind::JoinRoomCode) ? "Enter a 4-letter room code."
				: ((kind == CodePromptKind::RulesetCode) ? "Enter a 6-letter ruleset code." : "Enter a connect code (e.g. ABCD#123).");
			return;
		}
		if (kind == CodePromptKind::DirectConnectCode)
		{
			auto norm = BrawlOnlineCore::NormalizeConnectCode(code);
			if (!norm.has_value())
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Invalid connect code (use e.g. ABCD#123).";
				return;
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				BrawlOnlineCore::RecentCodesAdd(acc.uid, *norm);
				auto list = BrawlOnlineCore::RecentCodesList(acc.uid);
				std::lock_guard lk(g_mtx);
				g_recentCodes = std::move(list);
				g_recentCodeIdx = 0;
			}
			else
			{
				std::string onlineDir;
				std::vector<std::string> codesCopy;
				{
					std::lock_guard lk(g_mtx);
					PushRecentCodeLocked(*norm);
					onlineDir = g_onlineDir;
					codesCopy = g_recentCodes;
				}
				if (!onlineDir.empty())
					(void)Smash4Persistence::SaveDirectCodes(onlineDir, "", codesCopy);
			}
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_inRoomSessionMode = false;
				g_onlineCssSession = true;
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Direct Connect Code '{}' -> searching (onCss={})", *norm, alreadyOnCss ? 1 : 0);
			StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, *norm);
			if (!alreadyOnCss)
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		}
		else if (kind == CodePromptKind::JoinRoomCode)
		{
			std::string err;
			if (!BrawlOnlineCore::RoomJoin(code, &err))
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = err.empty() ? "Room not found." : err;
				return;
			}
			const bool needRebuild = !alreadyOnCss || !wasInRoom;
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_onlineCssSession = true;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
				if (needRebuild)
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
			WriteBE32(kVaGlobalModeId, 0x01u);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Join Room Code '{}' -> joining room (rebuildCss={})", code, needRebuild ? 1 : 0);
			if (needRebuild)
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		}
		else if (kind == CodePromptKind::RulesetCode)
		{
			std::string norm;
			norm.reserve(code.size());
			for (char raw : code)
			{
				const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
				if (!IsRoomCodeCharAllowed(ch))
				{
					std::lock_guard lk(g_mtx);
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				norm.push_back(ch);
			}
			if (norm.size() != 6u)
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Enter a 6-letter consonant ruleset code.";
				return;
			}
			bool ok = false;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				ok = BrawlOnlineCore::RoomSetRuleset(norm);
			if (!ok)
			{
				std::string errMsg = "Invalid or rejected ruleset code.";
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto rm = BrawlOnlineCore::GetRoomSnapshot();
					if (!rm.rulesError.empty())
						errMsg = rm.rulesError;
				}
				std::lock_guard lk(g_mtx);
				g_codePromptError = errMsg;
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			g_pendingCssSfx.store(1u, std::memory_order_release);
			OpenCodePrompt(CodePromptKind::RoomRulesModal);
		}
	}

	void CancelCodePrompt()
	{
		std::lock_guard lk(g_mtx);
		g_codePrompt = CodePromptKind::None;
		g_codePromptError.clear();
	}


	namespace
	{
		constexpr uint32_t kMenuBtnA     = 0x8000u;
		constexpr uint32_t kMenuBtnB     = 0x4000u;
		constexpr uint32_t kMenuBtnX     = 0x2000u;
		constexpr uint32_t kMenuBtnY     = 0x1000u;
		constexpr uint32_t kMenuBtnLeft  = 0x0800u;
		constexpr uint32_t kMenuBtnRight = 0x0400u;
		constexpr uint32_t kMenuBtnUp    = 0x0200u;
		constexpr uint32_t kMenuBtnDown  = 0x0100u;
		constexpr uint32_t kMenuBtnZL    = 0x0080u;
		constexpr uint32_t kMenuBtnZR    = 0x0040u;
		constexpr uint32_t kMenuBtnL     = 0x0020u;
		constexpr uint32_t kMenuBtnR     = 0x0010u;
		constexpr uint32_t kMenuBtnPlus  = 0x0008u;
		constexpr uint32_t kMenuBtnMinus = 0x0004u;

		uint32_t ProButtonsToCanonical(uint32_t p) noexcept
		{
			uint32_t v = 0u;
			if (p & 0x0010u) v |= kMenuBtnA;
			if (p & 0x0040u) v |= kMenuBtnB;
			if (p & 0x0008u) v |= kMenuBtnX;
			if (p & 0x0020u) v |= kMenuBtnY;
			if (p & 0x2000u) v |= kMenuBtnL;
			if (p & 0x0200u) v |= kMenuBtnR;
			if (p & 0x0080u) v |= kMenuBtnZL;
			if (p & 0x0004u) v |= kMenuBtnZR;
			if (p & 0x0400u) v |= kMenuBtnPlus;
			if (p & 0x1000u) v |= kMenuBtnMinus;
			if (p & 0x0001u) v |= kMenuBtnUp;
			if (p & 0x4000u) v |= kMenuBtnDown;
			if (p & 0x0002u) v |= kMenuBtnLeft;
			if (p & 0x8000u) v |= kMenuBtnRight;
			return v;
		}

		uint32_t CanonicalToProButtons(uint32_t v) noexcept
		{
			uint32_t p = 0u;
			if (v & kMenuBtnA)     p |= 0x0010u;
			if (v & kMenuBtnB)     p |= 0x0040u;
			if (v & kMenuBtnX)     p |= 0x0008u;
			if (v & kMenuBtnY)     p |= 0x0020u;
			if (v & kMenuBtnL)     p |= 0x2000u;
			if (v & kMenuBtnR)     p |= 0x0200u;
			if (v & kMenuBtnZL)    p |= 0x0080u;
			if (v & kMenuBtnZR)    p |= 0x0004u;
			if (v & kMenuBtnPlus)  p |= 0x0400u;
			if (v & kMenuBtnMinus) p |= 0x1000u;
			if (v & kMenuBtnUp)    p |= 0x0001u;
			if (v & kMenuBtnDown)  p |= 0x4000u;
			if (v & kMenuBtnLeft)  p |= 0x0002u;
			if (v & kMenuBtnRight) p |= 0x8000u;
			return p;
		}

		uint32_t GcButtonsToCanonical(uint16_t b) noexcept
		{
			uint32_t v = 0u;
			if (b & GameCube::BTN_A)     v |= kMenuBtnA;
			if (b & GameCube::BTN_B)     v |= kMenuBtnB;
			if (b & GameCube::BTN_X)     v |= kMenuBtnX;
			if (b & GameCube::BTN_Y)     v |= kMenuBtnY;
			if (b & GameCube::BTN_L)     v |= kMenuBtnL;
			if (b & GameCube::BTN_R)     v |= kMenuBtnR;
			if (b & GameCube::BTN_Z)     v |= kMenuBtnZR;
			if (b & GameCube::BTN_START) v |= kMenuBtnPlus;
			if (b & GameCube::BTN_UP)    v |= kMenuBtnUp;
			if (b & GameCube::BTN_DOWN)  v |= kMenuBtnDown;
			if (b & GameCube::BTN_LEFT)  v |= kMenuBtnLeft;
			if (b & GameCube::BTN_RIGHT) v |= kMenuBtnRight;
			return v;
		}

		uint16_t CanonicalToGcButtons(uint32_t v) noexcept
		{
			uint16_t b = 0u;
			if (v & kMenuBtnA)     b |= GameCube::BTN_A;
			if (v & kMenuBtnB)     b |= GameCube::BTN_B;
			if (v & kMenuBtnX)     b |= GameCube::BTN_X;
			if (v & kMenuBtnY)     b |= GameCube::BTN_Y;
			if (v & kMenuBtnL)     b |= GameCube::BTN_L;
			if (v & kMenuBtnR)     b |= GameCube::BTN_R;
			if (v & (kMenuBtnZR | kMenuBtnZL)) b |= GameCube::BTN_Z;
			if (v & kMenuBtnPlus)  b |= GameCube::BTN_START;
			if (v & kMenuBtnUp)    b |= GameCube::BTN_UP;
			if (v & kMenuBtnDown)  b |= GameCube::BTN_DOWN;
			if (v & kMenuBtnLeft)  b |= GameCube::BTN_LEFT;
			if (v & kMenuBtnRight) b |= GameCube::BTN_RIGHT;
			return b;
		}

		bool HasActiveCanonicalInput(uint32_t hold, float lx, float ly, float rx, float ry) noexcept
		{
			return hold != 0u || std::fabs(lx) >= 0.35f || std::fabs(ly) >= 0.35f ||
			       std::fabs(rx) >= 0.35f || std::fabs(ry) >= 0.35f;
		}

		bool FilterCanonicalMenuInput(LocalPadSource src, int gcPort,
		                              uint32_t& hold, uint32_t& trig, uint32_t& release,
		                              float& lx, float& ly, float& rx, float& ry)
		{
			if (!g_enabled.load(std::memory_order_relaxed))
				return false;
			if (HasActiveCanonicalInput(hold, lx, ly, rx, ry))
			{
				g_activeLocalSource.store(static_cast<uint8_t>(src), std::memory_order_release);
				if (src == LocalPadSource::GameCube && gcPort >= 0 && gcPort < 4)
					g_activeLocalGcPort.store(static_cast<uint32_t>(gcPort), std::memory_order_release);
			}
			const State curState = g_state.load(std::memory_order_acquire);
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
			{
				if (curState == State::InMatchRollback &&
				    static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == src &&
				    (src != LocalPadSource::GameCube || static_cast<uint32_t>(gcPort) == g_activeLocalGcPort.load(std::memory_order_acquire)))
				{
					g_lastInMatchVpadHold.store(hold, std::memory_order_relaxed);
					g_lastPrimaryHoldCanonical.store(hold, std::memory_order_relaxed);
					const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					const bool plusNow = (hold & kMenuBtnPlus) != 0u;
					const bool plusEdge = plusNow && !g_prevInMatchPlus[srcIdx];
					g_prevInMatchPlus[srcIdx] = plusNow;
					if (plusEdge)
					{
						bool pauseOn = false;
						{
							std::lock_guard lk(g_mtx);
							pauseOn = g_activeSetup.pauseEnabled;
						}
						if (!pauseOn)
							g_pauseQuitHintFrames.store(180, std::memory_order_release);
					}
				}
				return false;
			}

			constexpr uint32_t kBtnA     = kMenuBtnA;
			constexpr uint32_t kBtnB     = kMenuBtnB;
			constexpr uint32_t kBtnX     = kMenuBtnX;
			constexpr uint32_t kBtnY     = kMenuBtnY;
			constexpr uint32_t kBtnLeft  = kMenuBtnLeft;
			constexpr uint32_t kBtnRight = kMenuBtnRight;
			constexpr uint32_t kBtnUp    = kMenuBtnUp;
			constexpr uint32_t kBtnDown  = kMenuBtnDown;
			constexpr uint32_t kBtnZL    = kMenuBtnZL;
			constexpr uint32_t kBtnZR    = kMenuBtnZR;
			constexpr uint32_t kBtnL     = kMenuBtnL;
			constexpr uint32_t kBtnR     = kMenuBtnR;
			constexpr uint32_t kBtnPlus  = kMenuBtnPlus;
			constexpr uint32_t kBtnMinus = kMenuBtnMinus;
			(void)kBtnY;

			// While waiting in Online Training (PracticeScene) during Unranked/Ranked search:
			// allow full fighter control, swallow START/+ taps so Pause never opens, and cancel on 30f hold.
			if (g_inPracticeQueue.load(std::memory_order_acquire))
			{
				const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
				auto& st = g_srcInput[srcIdx];
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const bool newFrame = (frameNow != st.lastTickFrame);
				if (newFrame)
				{
					st.lastTickFrame = frameNow;
					if (st.practiceWaitStartRelease)
					{
						if ((hold & kBtnPlus) == 0u)
							st.practiceWaitStartRelease = false;
						st.practiceCancelHoldFrames = 0;
					}
					else if (hold & kBtnPlus)
					{
						if (++st.practiceCancelHoldFrames >= 30)
						{
							st.practiceCancelHoldFrames = 0;
							st.practiceBlockCssStart = true;
							g_pendingCssSfx.store(2u, std::memory_order_release);
							CancelMatchmaking();
						}
					}
					else
					{
						st.practiceCancelHoldFrames = 0;
					}
				}
				if ((hold | trig | release) & kBtnPlus)
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					return true;
				}
				return false;
			}

			// While striking stages on native StageSelectScene: allow stick/A cursor freely,
			// strip B-cancel so accidental B-presses never leave Stage Select.
			if (curState == State::StageStriking || g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				if ((hold | trig | release) & kBtnB)
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					return true;
				}
				return false;
			}

			auto zeroAll = [&]() {
				hold = 0u;
				trig = 0u;
				release = 0u;
				lx = ly = rx = ry = 0.0f;
			};

			bool onCss = false;
			bool inRoom = false;
			bool locked = false;
			bool barFocused = false;
			CodePromptKind prompt = CodePromptKind::None;
			{
				std::lock_guard lk(g_mtx);
				onCss = g_onlineCssSession && g_onCssLive;
				inRoom = g_inRoomSessionMode;
				locked = g_onlineCssLock || (curState == State::Searching) || g_roomLocalReady;
				barFocused = g_roomBarFocused;
				prompt = g_codePrompt;
			}

			if (!onCss && prompt == CodePromptKind::None)
				return false;

			// Per-source edge/repeat tracking so idle VPAD polling never swallows KPAD/GC rising edges!
			const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
			auto& st = g_srcInput[srcIdx];
			const uint8_t bit = static_cast<uint8_t>(1u << srcIdx);
			if ((g_resetInputEdgesMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel) & bit) != 0u)
			{
				st.prevHold = 0xFFFFFFFFu;
				st.prevDir = 0xFFFFFFFFu;
				st.dirHoldFrames = 0;
			}
			const uint64_t frameNow = Rollback::GetBootSwapCount();
			const bool newFrame = (frameNow != st.lastTickFrame);

			uint32_t dirNow = 0u;
			if ((hold & kBtnUp) || ly >= 0.55f) dirNow |= kBtnUp;
			else if ((hold & kBtnDown) || ly <= -0.55f) dirNow |= kBtnDown;
			if ((hold & kBtnLeft) || lx <= -0.55f) dirNow |= kBtnLeft;
			else if ((hold & kBtnRight) || lx >= 0.55f) dirNow |= kBtnRight;

			uint32_t edgePress = 0u;
			uint32_t edgeRelease = 0u;
			uint32_t dirStep = 0u;
			if (newFrame)
			{
				st.lastTickFrame = frameNow;
				edgePress = hold & ~st.prevHold;
				edgeRelease = ~hold & st.prevHold;
				st.prevHold = hold;

				if (dirNow == 0u)
				{
					st.prevDir = 0u;
					st.dirHoldFrames = 0;
				}
				else if (dirNow != st.prevDir)
				{
					dirStep = dirNow;
					st.prevDir = dirNow;
					st.dirHoldFrames = 0;
				}
				else
				{
					++st.dirHoldFrames;
					if (st.dirHoldFrames >= 18 && ((st.dirHoldFrames - 18) % 5 == 0))
						dirStep = dirNow;
				}
			}

			// ---- PRIORITY 1: Controller-driven BrawlOnline Modals ----
			if (prompt != CodePromptKind::None)
			{
				if (newFrame)
				{
					if (prompt == CodePromptKind::WithFriendsMenu)
					{
						int cur = 0;
						{
							std::lock_guard lk(g_mtx);
							if (dirStep & kBtnUp) g_withFriendsCursor = (g_withFriendsCursor + 2) % 3;
							else if (dirStep & kBtnDown) g_withFriendsCursor = (g_withFriendsCursor + 1) % 3;
							cur = g_withFriendsCursor;
						}
						if (edgePress & (kBtnA | kBtnPlus))
							ChooseWithFriendsOption(cur);
						else if (edgePress & kBtnB)
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::DirectConnectCode || prompt == CodePromptKind::JoinRoomCode || prompt == CodePromptKind::RulesetCode)
					{
						auto moveKeypad = [&](int dr, int dc) {
							std::lock_guard lk(g_mtx);
							int r = g_keypadRow;
							int c = g_keypadCol;
							for (int tries = 0; tries < kKeypadRows * kKeypadCols; ++tries)
							{
								r = (r + dr + kKeypadRows) % kKeypadRows;
								c = (c + dc + kKeypadCols) % kKeypadCols;
								if (IsKeypadCellEnabled(prompt, r, c))
								{
									g_keypadRow = r;
									g_keypadCol = c;
									break;
								}
								if (dr != 0 && tries >= kKeypadRows - 1) c = (c + 1) % kKeypadCols;
								else if (dc != 0 && tries >= kKeypadCols - 1) r = (r + 1) % kKeypadRows;
							}
						};
						if (dirStep & kBtnUp) moveKeypad(-1, 0);
						else if (dirStep & kBtnDown) moveKeypad(1, 0);
						if (dirStep & kBtnLeft) moveKeypad(0, -1);
						else if (dirStep & kBtnRight) moveKeypad(0, 1);

						if (prompt == CodePromptKind::DirectConnectCode)
						{
							if (edgePress & kBtnL) CycleKeypadSuggestion(-1);
							else if (edgePress & kBtnR) CycleKeypadSuggestion(1);
							if (edgePress & (kBtnZL | kBtnZR)) AcceptKeypadSuggestion();
						}

						if (edgePress & kBtnA)
						{
							char cell = 0;
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								cell = kKeypadGrid[g_keypadRow][g_keypadCol];
								textCopy = g_keypadText;
							}
							if (cell == '<') KeypadBackspace();
							else if (cell == '!') KeypadClear();
							else if (cell == '+') SubmitCodePrompt(textCopy);
							else if (cell != 0) KeypadAppendChar(cell);
						}
						else if (edgePress & kBtnX) KeypadClear();
						else if (edgePress & kBtnPlus)
						{
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								textCopy = g_keypadText;
							}
							SubmitCodePrompt(textCopy);
						}
						else if (edgePress & kBtnB)
						{
							bool wasEmpty = false;
							bool fromCss = false;
							{
								std::lock_guard lk(g_mtx);
								wasEmpty = g_keypadText.empty();
								fromCss = g_keypadOpenedFromCss;
							}
							if (!wasEmpty) KeypadBackspace();
							else if (prompt == CodePromptKind::RulesetCode) OpenCodePrompt(CodePromptKind::RoomRulesModal);
							else if (fromCss) CancelCodePrompt();
							else OpenCodePrompt(CodePromptKind::WithFriendsMenu);
						}
					}
					else if (prompt == CodePromptKind::RoomRulesModal)
					{
						if (edgePress & (kBtnL | kBtnR))
						{
							int nextTab = 0;
							{
								std::lock_guard lk(g_mtx);
								nextTab = (g_roomRulesTab + ((edgePress & kBtnR) ? 1 : 5)) % 6;
							}
							SetRoomRulesTab(nextTab);
						}
						const auto rm = GetEffectiveRoomSnapshot();
						int tab = 0;
						{
							std::lock_guard lk(g_mtx);
							tab = g_roomRulesTab;
						}
						if (tab == 3) // STAGE SWITCH: 7-column 2D D-pad cursor + A toggle + Y Loser-Picks-From-List
						{
							const auto& cat = GetStageCatalog();
							const int count = static_cast<int>(cat.size());
							if (count > 0)
							{
								constexpr int kCols = 7;
								const int rows = (count + kCols - 1) / kCols;
								int idx = 0;
								{
									std::lock_guard lk(g_mtx);
									idx = std::clamp(g_roomStageSwitchCursor, 0, count - 1);
									int r = idx / kCols;
									int c = idx % kCols;
									if (dirStep & kBtnLeft) c = (c + kCols - 1) % kCols;
									else if (dirStep & kBtnRight) c = (c + 1) % kCols;
									if (dirStep & kBtnUp) r = (r + rows - 1) % rows;
									else if (dirStep & kBtnDown) r = (r + 1) % rows;
									idx = std::clamp(r * kCols + c, 0, count - 1);
									g_roomStageSwitchCursor = idx;
								}
								if (edgePress & kBtnA)
									ToggleStageSwitchEntry(cat[idx].stageId);
							}
							if (edgePress & kBtnY)
							{
								if (rm.inRoom && !rm.isHost)
								{
									g_pendingCssSfx.store(3u, std::memory_order_release);
								}
								else
								{
									RoomRulesConfig cfgCopy{};
									{
										std::lock_guard lk(g_mtx);
										g_roomRules.stageChoice = (g_roomRules.stageChoice == 1u) ? 0u : 1u;
										cfgCopy = g_roomRules;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
									PushRoomRulesToWire(cfgCopy, true, true);
								}
							}
						}
						else
						{
							if (tab == 0 && (edgePress & kBtnX))
							{
								OpenCodePrompt(CodePromptKind::RulesetCode);
							}
							else
							{
								int maxRows = 1;
								switch (tab)
								{
								case 0: maxRows = rm.set.active ? 7 : 6; break; // RULES
								case 1: maxRows = 5; break;                     // MORE RULES
								case 2: maxRows = 6; break;                     // MATCH SETUP
								case 4: maxRows = 2; break;                     // ITEMS
								case 5: maxRows = 1; break;                     // LOCAL
								default: maxRows = 1; break;
								}
								int cur = 0;
								{
									std::lock_guard lk(g_mtx);
									if (dirStep & kBtnUp) g_roomRulesCursor = (g_roomRulesCursor + maxRows - 1) % maxRows;
									else if (dirStep & kBtnDown) g_roomRulesCursor = (g_roomRulesCursor + 1) % maxRows;
									g_roomRulesCursor = std::clamp(g_roomRulesCursor, 0, maxRows - 1);
									cur = g_roomRulesCursor;
								}
								if (dirStep & kBtnLeft) CycleRoomRuleRow(cur, -1);
								else if ((dirStep & kBtnRight) || (edgePress & kBtnA)) CycleRoomRuleRow(cur, 1);
							}
						}
						if (edgePress & (kBtnB | kBtnPlus))
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::RankedPingPopup)
					{
						int cur = 1;
						int guard = 0;
						{
							std::lock_guard lk(g_mtx);
							if (g_pingPopupGuardFrames > 0)
								--g_pingPopupGuardFrames;
							guard = g_pingPopupGuardFrames;
							if (dirStep & (kBtnLeft | kBtnRight)) g_pingPopupCursor ^= 1;
							cur = g_pingPopupCursor;
						}
						if (guard == 0)
						{
							if (edgePress & (kBtnA | kBtnPlus))
								RespondRankedPingCheck(cur == 0);
							else if (edgePress & kBtnB)
								RespondRankedPingCheck(false);
						}
					}
				}
				st.lastFrameConsumedByModal = true;
				zeroAll();
				return true;
			}

			if (st.lastFrameConsumedByModal)
			{
				if (hold == 0u) st.lastFrameConsumedByModal = false;
				else { zeroAll(); return true; }
			}

			if (g_nativePopupOpen.load(std::memory_order_acquire))
				return false;
			if (g_nativePopupDrainRelease.load(std::memory_order_acquire))
			{
				if (hold == 0u)
					g_nativePopupDrainRelease.store(false, std::memory_order_release);
				else
				{
					zeroAll();
					return true;
				}
			}
			if (g_inNativeRuleFlow.load(std::memory_order_acquire))
				return false;

			// ---- PRIORITY 2: Visible Room Bar & Slot Focus Mode on 4-Panel Room CSS ----
			if (onCss && inRoom && barFocused)
			{
				if (newFrame)
				{
					int idx = 0;
					{
						std::lock_guard lk(g_mtx);
						if (dirStep & kBtnLeft)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 3) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 3) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & kBtnRight)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 1) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 1) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & (kBtnUp | kBtnDown))
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? (g_roomBarFocusIdx + 4) : (g_roomBarFocusIdx - 4);
							g_roomKickHoldFrames = 0;
						}
						idx = g_roomBarFocusIdx;
					}

					const auto rm = GetEffectiveRoomSnapshot();
					if (edgePress & (kBtnB | kBtnMinus))
					{
						SetRoomBarFocus(false);
					}
					else if (idx < 4)
					{
						if (edgePress & kBtnA)
							TriggerRoomBarButton(idx);
					}
					else
					{
						const int slotIdx = idx - 4;
						if (slotIdx >= 0 && slotIdx < static_cast<int>(rm.slots.size()))
						{
							const auto& sl = rm.slots[slotIdx];
							if (sl.occupied && rm.isHost && slotIdx != rm.localSlot && rm.roomStatus == 0)
							{
								if (hold & kBtnA)
								{
									bool doKick = false;
									{
										std::lock_guard lk(g_mtx);
										g_roomKickHoldSlot = slotIdx;
										if (++g_roomKickHoldFrames >= 48)
										{
											g_roomKickHoldFrames = 0;
											g_roomKickHoldSlot = -1;
											doKick = true;
										}
									}
									if (doKick)
									{
										RoomSetSlot(slotIdx, false);
										g_pendingCssSfx.store(2u, std::memory_order_release);
									}
								}
								else
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
							}
							else
							{
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
								if (edgePress & kBtnA)
								{
									if (!sl.occupied && rm.isHost && rm.roomStatus == 0)
									{
										int openCount = 0;
										for (const auto& s : rm.slots) if (s.open) ++openCount;
										if (!sl.open || openCount > 2)
											RoomSetSlot(slotIdx, !sl.open);
										else
											g_pendingCssSfx.store(3u, std::memory_order_release);
									}
									else if (slotIdx == rm.localSlot && rm.teams)
									{
										RoomSetTeamColor(static_cast<uint8_t>((sl.team + 1u) % 3u));
									}
								}
							}
						}
					}
				}
				zeroAll();
				return true;
			}

			// ---- PRIORITY 3: D-Pad QuickChat on Online CSS ----
			bool consumedQuickChat = false;
			if (onCss && newFrame && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				uint16_t gcDpad = 0u;
				if (hold & kBtnLeft)  gcDpad |= 0x0001u;
				if (hold & kBtnRight) gcDpad |= 0x0002u;
				if (hold & kBtnDown)  gcDpad |= 0x0004u;
				if (hold & kBtnUp)    gcDpad |= 0x0008u;
				if (hold & kBtnB)     gcDpad |= 0x0200u;
				const uint16_t beforeQc = gcDpad;
				BrawlOnlineCore::QuickChatFilterPad(0, &gcDpad);
				if ((beforeQc & 0x000Fu) != 0u && (gcDpad & 0x000Fu) == 0u)
				{
					hold &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					trig &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					release &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					consumedQuickChat = true;
				}
				if ((beforeQc & 0x0200u) != 0u && (gcDpad & 0x0200u) == 0u)
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					consumedQuickChat = true;
				}
			}

			// Tick direct face2 Hold-A kick (48f) in both locked and unlocked Room CSS.
			auto tickDirectKick = [&]() {
				int kickSlot = -1;
				{
					std::lock_guard lk(g_mtx);
					kickSlot = g_directKickHoldSlot;
				}
				if (kickSlot < 0)
					return;
				const auto rm = GetEffectiveRoomSnapshot();
				const bool validTarget = (hold & kBtnA) != 0u && rm.isHost && rm.roomStatus == 0 &&
				                         kickSlot != rm.localSlot && kickSlot < static_cast<int>(rm.slots.size()) &&
				                         rm.slots[kickSlot].occupied;
				if (!validTarget)
				{
					std::lock_guard lk(g_mtx);
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					return;
				}
				bool doKick = false;
				{
					std::lock_guard lk(g_mtx);
					if (++g_directKickHoldFrames >= 48)
					{
						g_directKickHoldFrames = 0;
						g_directKickHoldSlot = -1;
						doKick = true;
					}
				}
				if (doKick)
				{
					RoomSetSlot(kickSlot, false);
					g_pendingCssSfx.store(2u, std::memory_order_release);
				}
			};

			// ---- PRIORITY 4: Locked / Searching State on Online CSS ----
			if (onCss && locked)
			{
				if (newFrame)
				{
					if (inRoom)
						tickDirectKick();
					if (inRoom && (edgePress & kBtnMinus))
					{
						SetRoomBarFocus(true, 0);
					}
					else if (inRoom && (edgePress & kBtnL))
					{
						const auto rm = GetEffectiveRoomSnapshot();
						if (rm.isHost) { RoomCycleVisibility(); g_pendingCssSfx.store(1u, std::memory_order_release); }
						else g_pendingCssSfx.store(3u, std::memory_order_release);
					}
					else if (edgePress & kBtnZR)
					{
						if (inRoom) RoomSetReady(false);
						else CancelMatchmaking();
					}
					else if (hold & kBtnB)
					{
						++st.bHoldFramesWhileLocked;
					}
					else if (edgeRelease & kBtnB)
					{
						if (st.bHoldFramesWhileLocked < 38)
						{
							if (inRoom) RoomSetReady(false);
							else CancelMatchmaking();
						}
						st.bHoldFramesWhileLocked = 0;
					}
					else
					{
						st.bHoldFramesWhileLocked = 0;
					}
				}
				if ((hold & kBtnB) && st.bHoldFramesWhileLocked >= 10)
				{
					hold = kBtnB;
					trig = (st.bHoldFramesWhileLocked == 10) ? kBtnB : 0u;
					release = 0u;
					lx = ly = rx = ry = 0.0f;
				}
				else
				{
					zeroAll();
				}
				return true;
			}

			// ---- PRIORITY 5: Unlocked Online CSS (Choosing Fighter/Costume/Tag) ----
			if (onCss && !locked)
			{
				const bool isPrimary = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == src) &&
				                       (src != LocalPadSource::GameCube || static_cast<uint32_t>(gcPort) == g_activeLocalGcPort.load(std::memory_order_acquire));
				uint32_t cssF = 0;
				uint32_t transF = 0;
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					cssF = g_cssUpdateFrame;
					transF = g_roomSlotTransitionFrame;
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				BrawlOnlineCore::RoomSnapshot rm{};
				int localSlot = 0;
				if (inRoom)
				{
					rm = GetEffectiveRoomSnapshot();
					if (rm.localSlot >= 0 && rm.localSlot < 4)
						localSlot = rm.localSlot;
				}
				const bool inInitialAutoJoin = (cssF >= 22u && cssF <= 160u);
				const bool inTransitionAutoJoin = (inRoom && transF > 0u && cssF >= transF && cssF <= transF + 120u);
				if (isPrimary && (inInitialAutoJoin || inTransitionAutoJoin) &&
				    ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x1Eu) != 2u && hold == 0u)
				{
					const uint32_t baseF = inInitialAutoJoin ? 22u : transF;
					const uint32_t phase = (cssF - baseF) % 16u;
					if (phase < 4u)
					{
						hold = kBtnA;
						trig = (phase == 0u) ? kBtnA : 0u;
						release = 0u;
						return true;
					}
				}

				bool consumedXY = false;
				if (inRoom)
				{
					const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
					const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					if (enforceTeamColors && ((hold | trig | release) & (kBtnX | kBtnY)))
						consumedXY = true;

					if (newFrame)
					{
						tickDirectKick();
						if (edgePress & kBtnMinus)
						{
							SetRoomBarFocus(true, 0);
							zeroAll();
							return true;
						}
						if (edgePress & kBtnL)
						{
							if (rm.isHost) { RoomCycleVisibility(); g_pendingCssSfx.store(1u, std::memory_order_release); }
							else g_pendingCssSfx.store(3u, std::memory_order_release);
						}
						if (edgePress & kBtnR)
							g_roomShortcutRBlocked = (hold & (kBtnL | kBtnA | kBtnPlus)) != 0u;
						else if ((hold & kBtnR) && (hold & (kBtnL | kBtnA | kBtnPlus)))
							g_roomShortcutRBlocked = true;
						if (edgeRelease & kBtnR)
						{
							if (!g_roomShortcutRBlocked && rm.isHost && rm.roomStatus == 0)
							{
								RoomCycleTeamsMode();
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
							g_roomShortcutRBlocked = false;
						}
						if (edgePress & kBtnZL)
						{
							if (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa && rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
							{
								RoomSetTeamColor(static_cast<uint8_t>((rm.slots[rm.localSlot].team + 1u) % 3u));
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
						}
						if (enforceTeamColors && (edgePress & (kBtnX | kBtnY)))
						{
							const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
							const uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
							if (fid != 0xFFu)
							{
								const uint8_t maxC = CostumeCountForFighter(fid);
								const uint8_t curCid = ReadU8(sb + 0x18u + 0x04u);
								const uint8_t team = (localSlot < static_cast<int>(rm.slots.size())) ? rm.slots[localSlot].team : 0u;
								std::vector<uint8_t> shades;
								for (uint8_t c = 0; c < maxC; ++c)
								{
									const uint8_t sc = PickTeamColorCostume(team, c, maxC);
									if (std::find(shades.begin(), shades.end(), sc) == shades.end())
										shades.push_back(sc);
								}
								if (!shades.empty())
								{
									const int delta = (edgePress & kBtnX) ? 1 : -1;
									int curIdx = 0;
									for (int i = 0; i < static_cast<int>(shades.size()); ++i)
										if (shades[i] == curCid) { curIdx = i; break; }
									const uint8_t nextCid = shades[(curIdx + delta + static_cast<int>(shades.size())) % static_cast<int>(shades.size())];
									WriteU8(sb + 0x18u + 0x04u, nextCid);
									WriteU8(sb + 0x18u + 0x08u, nextCid);
									{
										std::lock_guard lk(g_mtx);
										g_localLiveCostumeId = nextCid;
										g_rememberedCostumeId = nextCid;
										g_pendingLocalCommit = true;
										g_pendingLocalCommitSlot = localSlot;
										g_pendingLocalCommitFid = fid;
										g_pendingLocalCommitCid = nextCid;
										g_pendingLocalCommitTeam = team;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
								}
							}
						}
						if (edgePress & kBtnPlus)
							TriggerOnlineCssStart();
					}
				}
				else if (newFrame)
				{
					if (st.practiceBlockCssStart)
					{
						if ((hold & kBtnPlus) == 0u)
							st.practiceBlockCssStart = false;
					}
					else if (edgePress & kBtnPlus)
					{
						TriggerOnlineCssStart();
					}
				}

				bool modified = consumedQuickChat;
				if (consumedXY)
				{
					hold &= ~(kBtnX | kBtnY);
					trig &= ~(kBtnX | kBtnY);
					release &= ~(kBtnX | kBtnY);
					modified = true;
				}
				if ((hold | trig | release) & kBtnPlus)
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					modified = true;
				}
				if (modified)
					return true;
			}

			return false;
		}
	} // namespace

	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (channel != 0)
		{
			bool block = false;
			{
				std::lock_guard lk(g_mtx);
				block = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
			}
			if (block || g_state.load(std::memory_order_acquire) == State::StageStriking ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			return false;
		}
		return FilterCanonicalMenuInput(LocalPadSource::Vpad, -1, hold, trig, release, lx, ly, rx, ry);
	}

	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (channel != 0)
		{
			bool block = false;
			{
				std::lock_guard lk(g_mtx);
				block = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
			}
			if (block || g_state.load(std::memory_order_acquire) == State::StageStriking ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			return false;
		}
		(void)devType;
		uint32_t ch = ProButtonsToCanonical(hold);
		uint32_t ct = ProButtonsToCanonical(trig);
		uint32_t cr = ProButtonsToCanonical(release);
		const bool modified = FilterCanonicalMenuInput(LocalPadSource::Kpad, -1, ch, ct, cr, lx, ly, rx, ry);
		if (modified)
		{
			hold = CanonicalToProButtons(ch);
			trig = CanonicalToProButtons(ct);
			release = CanonicalToProButtons(cr);
		}
		return modified;
	}

	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;
		const State curState = g_state.load(std::memory_order_acquire);
		if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (!ports[p].IsConnected())
					continue;
				if (ports[p].buttons != 0u || std::abs(static_cast<int>(ports[p].stickX) - 128) >= 35 ||
				    std::abs(static_cast<int>(ports[p].stickY) - 128) >= 35)
				{
					g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					g_lastPrimaryHoldCanonical.store(GcButtonsToCanonical(ports[p].buttons), std::memory_order_relaxed);
				}
			}
			return;
		}

		bool blockOthers = false;
		{
			std::lock_guard lk(g_mtx);
			blockOthers = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
		}
		if (curState == State::StageStriking || g_inOnlineStageStrike.load(std::memory_order_acquire))
			blockOthers = true;

		int activePort = static_cast<int>(g_activeLocalGcPort.load(std::memory_order_acquire));
		if (activePort < 0 || activePort >= static_cast<int>(GameCube::kNumPorts) || !ports[activePort].IsConnected())
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (ports[p].IsConnected())
				{
					activePort = p;
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					break;
				}
			}
		}

		for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
		{
			auto& pad = ports[p];
			if (!pad.IsConnected())
				continue;
			if (p != activePort)
			{
				if (blockOthers)
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				continue;
			}
			uint32_t ch = GcButtonsToCanonical(pad.buttons);
			uint32_t ct = 0u, cr = 0u;
			float lx = std::clamp((static_cast<float>(pad.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ly = std::clamp((static_cast<float>(pad.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float rx = std::clamp((static_cast<float>(pad.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ry = std::clamp((static_cast<float>(pad.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			if (FilterCanonicalMenuInput(LocalPadSource::GameCube, p, ch, ct, cr, lx, ly, rx, ry))
			{
				if (ch == 0u && lx == 0.0f && ly == 0.0f && rx == 0.0f && ry == 0.0f)
				{
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				}
				else
				{
					pad.buttons = CanonicalToGcButtons(ch);
					pad.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + lx * 100.0f)), 0, 255));
					pad.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ly * 100.0f)), 0, 255));
					pad.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + rx * 100.0f)), 0, 255));
					pad.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ry * 100.0f)), 0, 255));
				}
			}
		}
	}


} // namespace Smash4Online
