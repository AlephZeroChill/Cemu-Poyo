#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	void PlayUiSfx(PoyoBridge::GuestHookContext& ctx, uint32_t seCode) noexcept
	{
		if (!g_hasUiSfxPlay || !g_hasUiSfxRelease)
			return;
		if (!memory_isAddressRangeAccessible(kVaUiSfxGlobalPtr, 4) ||
		    !memory_isAddressRangeAccessible(kVaSfxHandleScratch, 8))
			return;
		const uint32_t mgr = ReadBE32(kVaUiSfxGlobalPtr);
		if (mgr < 0x10000000u)
			return;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		std::memset(memory_getPointerFromVirtualOffset(kVaSfxHandleScratch), 0, 8);
		PoyoBridge::CallGuest(ctx, kVaUiSfxPlay, mgr, kVaSfxHandleScratch, seCode);
		PoyoBridge::CallGuest(ctx, kVaUiSfxRelease, kVaSfxHandleScratch, 2u);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}


	void WriteRawUtf16Be(uint32_t dstVa, std::string_view utf8, size_t maxChars) noexcept
	{
		if (!memory_isAddressRangeAccessible(dstVa, static_cast<uint32_t>((maxChars + 1u) * 2u)))
			return;
		uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
		size_t outIdx = 0;
		for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
		{
			uint32_t cp = static_cast<unsigned char>(utf8[i]);
			if (cp < 0x80u)
			{
				++i;
			}
			else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
			{
				cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
				i += 2;
			}
			else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
			{
				cp = ((cp & 0x0Fu) << 12) |
				     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
				     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
				i += 3;
			}
			else
			{
				cp = '?';
				++i;
			}
			dst[outIdx * 2u] = static_cast<uint8_t>((cp >> 8) & 0xFFu);
			dst[outIdx * 2u + 1u] = static_cast<uint8_t>(cp & 0xFFu);
			++outIdx;
		}
		dst[outIdx * 2u] = 0u;
		dst[outIdx * 2u + 1u] = 0u;
	}

	// Prepare 92-byte payload for CSS::commitSlotEntry (0x0290ADA4).
	// Selection entries stay 1:1 with visual panels (entry[slot].field9 = slot = roomSlot 0..3).
	// entry92[3] (sb + 0x1B) is holderSlot: 0xFF = placed on grid / empty / remote; 0 = held by local cursor 0.
	// CursorManager (0x0289FF88) maps holderSlot -> cursors[sub_02909BB4(holderSlot)], so holderSlot=0 puts
	// coin[localRoomSlot] directly into local cursor 0's hand!
	void PrepareSlotEntry92(uint8_t* dst, int slotIdx, bool isLocalHeldEmpty, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team) noexcept
	{
		std::memset(dst, 0, 92);
		dst[0] = 0u; // handicap
		dst[1] = 0u; // cpuLevel (dial hidden)
		dst[2] = fid;
		dst[3] = isLocalHeldEmpty ? 0u : 0xFFu;
		dst[4] = cid;
		dst[5] = team;
		dst[6] = kind;
		dst[7] = fid;
		dst[8] = cid;
		dst[9] = static_cast<uint8_t>(slotIdx);
		// dst[0x10..0x15] (equipStats[3]) remain 0!
		dst[22] = 0xFFu;
		dst[23] = 0xFFu;
		dst[24] = 0xFFu;
	}


	void QueueNativePopup(uint32_t kind, const std::string& bodyUtf8, uint32_t focusBtn, NativePopupPurpose purpose)
	{
		std::lock_guard lk(g_mtx);
		g_pendingNativePopup = { true, kind, focusBtn, bodyUtf8, purpose };
	}

	void DrainAndPollNativePopup(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (!g_hasNativePopup || !memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
			return;
		const uint32_t mgr = ReadBE32(kVaPopupManagerPtr);
		if (mgr < 0x10000000u || !memory_isAddressRangeAccessible(mgr, 0xAE4u))
			return;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];

		if (g_pendingCloseNativePopup.exchange(false, std::memory_order_acq_rel))
		{
			if (g_nativePopupOpen.exchange(false, std::memory_order_acq_rel))
			{
				PoyoBridge::CallGuest(ctx, kVaPopupManagerClose, mgr);
				NativePopupPurpose prevPurpose = NativePopupPurpose::None;
				{
					std::lock_guard lk(g_mtx);
					prevPurpose = g_activeNativePopupPurpose;
					g_activeNativePopupPurpose = NativePopupPurpose::None;
					if (prevPurpose == NativePopupPurpose::OnlineMenuNotice)
						g_onlineMenuBlockedNotice = false;
				}
				if (prevPurpose == NativePopupPurpose::RankedPingCheck)
				{
					ClearMsbtOverride("MmenPopup_button_1");
					ClearMsbtOverride("MmenPopup_button_2");
				}
			}
		}

		if (g_nativePopupOpen.load(std::memory_order_acquire))
		{
			const uint32_t res = PoyoBridge::CallGuest(ctx, kVaPopupManagerGetResult, mgr);
			if (res == 4u)
			{
				std::lock_guard lk(g_mtx);
				if (g_activeNativePopupPurpose == NativePopupPurpose::OnlineMenuNotice)
				{
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				}
			}
			else
			{
				g_nativePopupOpen.store(false, std::memory_order_release);
				g_nativePopupDrainRelease.store(true, std::memory_order_release);
				NativePopupPurpose purpose = NativePopupPurpose::None;
				{
					std::lock_guard lk(g_mtx);
					purpose = g_activeNativePopupPurpose;
					g_activeNativePopupPurpose = NativePopupPurpose::None;
					if (purpose == NativePopupPurpose::OnlineMenuNotice)
						g_onlineMenuBlockedNotice = false;
				}
				if (purpose == NativePopupPurpose::RankedPingCheck)
				{
					ClearMsbtOverride("MmenPopup_button_1");
					ClearMsbtOverride("MmenPopup_button_2");
					if (res == 0u)
						RespondRankedPingCheck(true);
					else if (res == 1u || res == 3u)
						RespondRankedPingCheck(false);
				}
			}
		}

		bool hasReq = false;
		PendingNativePopup req{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingNativePopup.valid)
			{
				hasReq = true;
				req = g_pendingNativePopup;
			}
		}
		if (hasReq && !g_nativePopupOpen.load(std::memory_order_acquire) &&
		    memory_isAddressRangeAccessible(kVaPopupParamScratch, 0xAD0u) &&
		    PoyoBridge::CallGuest(ctx, kVaPopupManagerIsBusy, mgr) == 0u)
		{
			{
				std::lock_guard lk(g_mtx);
				if (!g_pendingNativePopup.valid)
					hasReq = false;
				else
					g_pendingNativePopup.valid = false;
			}
			if (hasReq)
			{
				if (req.purpose == NativePopupPurpose::RankedPingCheck)
				{
					SetMsbtOverride("MmenPopup_button_2", "Play");
					SetMsbtOverride("MmenPopup_button_1", "Cancel");
				}
				uint8_t* p = memory_getPointerFromVirtualOffset(kVaPopupParamScratch);
				std::memset(p, 0, 0xAC4u);
				PoyoBridge::CallGuest(ctx, kVaPopupParamCtor, kVaPopupParamScratch);
				WriteRawUtf16Be(kVaPopupParamScratch + 0x430u, req.bodyUtf8, 510u);
				p[0x52] = 1u;
				p[0x1C] = static_cast<uint8_t>((req.focusBtn >> 24) & 0xFFu);
				p[0x1D] = static_cast<uint8_t>((req.focusBtn >> 16) & 0xFFu);
				p[0x1E] = static_cast<uint8_t>((req.focusBtn >> 8) & 0xFFu);
				p[0x1F] = static_cast<uint8_t>(req.focusBtn & 0xFFu);
				p[0x58] = 0u; // 0 = accept controller input (1 disables PopupManager pad loop at 0x0287FAFC!)
				p[0x59] = 0u;
				PoyoBridge::CallGuest(ctx, kVaPopupManagerOpen, mgr, req.kind, kVaPopupParamScratch);
				PoyoBridge::CallGuest(ctx, kVaPopupManagerShow, mgr);
				static constexpr uint32_t kFixedStrOffsets[8] = {
					0xA30u, 0x394u, 0x30Cu, 0x284u, 0x1FCu, 0x174u, 0xECu, 0x64u
				};
				for (uint32_t off : kFixedStrOffsets)
					PoyoBridge::CallGuest(ctx, kVaFixedStrDtor, kVaPopupParamScratch + off, 2u);
				{
					std::lock_guard lk(g_mtx);
					g_activeNativePopupPurpose = req.purpose;
					if (req.purpose == NativePopupPurpose::OnlineMenuNotice)
					{
						g_onlineMenuBlockedNotice = true;
						g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					}
				}
				g_nativePopupOpen.store(true, std::memory_order_release);
			}
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;
	}


	uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept
	{
		if (slotIdx >= kMsbtPoolMaxSlots)
			return 0;
		const uint32_t dstVa = kVaMsbtPoolBase + slotIdx * kMsbtPoolSlotBytes;
		if (!memory_isAddressRangeAccessible(dstVa, kMsbtPoolSlotBytes))
			return 0;
		uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
		const size_t maxChars = (kMsbtPoolSlotBytes / 2u) - 1u;
		size_t outIdx = 0;
		// Simple UTF-8 -> UTF-16BE decoder (handles ASCII + 2/3-byte BMP)
		for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
		{
			uint32_t cp = static_cast<unsigned char>(utf8[i]);
			if (cp < 0x80u)
			{
				++i;
			}
			else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
			{
				cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
				i += 2;
			}
			else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
			{
				cp = ((cp & 0x0Fu) << 12) |
				     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
				     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
				i += 3;
			}
			else
			{
				cp = '?';
				++i;
			}
			dst[outIdx * 2]     = static_cast<uint8_t>((cp >> 8) & 0xFFu);
			dst[outIdx * 2 + 1] = static_cast<uint8_t>(cp & 0xFFu);
			++outIdx;
		}
		dst[outIdx * 2] = 0;
		dst[outIdx * 2 + 1] = 0;
		return dstVa;
	}

	uint32_t LookupMsbtOverrideGuestVa(uint32_t labelPtr) noexcept
	{
		if (labelPtr < 0x02000000u || !memory_isAddressRangeAccessible(labelPtr, 4))
			return 0;
		const char* raw = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
		char buf[96]{};
		size_t len = 0;
		for (; len + 1 < sizeof(buf); ++len)
		{
			const char c = raw[len];
			if (c == '\0')
				break;
			if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
				return 0;
			buf[len] = c;
		}
		if (len == 0)
			return 0;
		std::string key(buf, len);
		std::lock_guard lk(g_msbtMtx);
		if (g_logMsbtLabels && g_loggedMsbtLabels.insert(key).second)
		{
			cemuLog_log(LogType::Force, "[Smash4Msbt] label='{}' (scene='{}')", key, g_currentScene);
		}
		auto it = g_msbtOverrides.find(key);
		if (it == g_msbtOverrides.end())
			return 0;
		return WriteMsbtPoolUtf16Be(it->second.slotIdx, it->second.utf8);
	}

	void SeedDefaultBrawlOnlineMsbtOverrides()
	{
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		const std::string idTag = acc.loggedIn && !acc.connectCode.empty()
			? ("BrawlOnline [" + acc.connectCode + "]")
			: "BrawlOnline Rollback";
		// Main menu Online tile description (verified live: MmenMain_2h)
		SetMsbtOverride("MmenMain_2h", idTag + " — Unranked, Ranked, Direct & Rooms with rollback netcode.");
		SetMsbtOverride("MmenPopup_159", "Connect to BrawlOnline?");
		SetMsbtOverride("MmenPopup_37", "Connecting to BrawlOnline...");
		// Native MenuViewWifiScene overrides (verified live in online_ui7.log)
		SetMsbtOverride("MmenWifi_0", idTag);
		SetMsbtOverride("MmenWifi_1h", "Direct 1v1, Create Room, or Join Room (2-4P BrawlOnline rollback).");
		SetMsbtOverride("MmenWifi_2h", "For Fun (Unranked 1v1) or For Glory (Ranked Bo3 + Stage Striking).");
		SetMsbtOverride("MmenWifi_3h", "Unavailable in BrawlOnline.");
		SetMsbtOverride("MmenWifi_4", "Disabled");
		SetMsbtOverride("MmenWifi_5", "Disabled");
		SetMsbtOverride("MmenWifi_6", "Disabled");
		SetMsbtOverride("MmenWifi_7h", "Unavailable in BrawlOnline.");
		// Native With Anyone (For Fun -> Unranked CSS directly; For Glory -> Ranked CSS directly)
		SetMsbtOverride("MmenWifi_other_0", "Matchmaking");
		SetMsbtOverride("MmenWifi_other_1h", "Go straight into Unranked 1v1 CSS with gameplay-only rollback (no Elo change).");
		SetMsbtOverride("MmenWifi_other_2h", "Go straight into Ranked 1v1 CSS (Bo3 sets, Stage Striking & Elo rating).");
	}


	void UpdateSceneNameFromGuestArg(uint32_t strPtr) noexcept
	{
		if (strPtr < 0x02000000u || !memory_isAddressRangeAccessible(strPtr, 4))
			return;
		const char* s = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(strPtr));
		char buf[96]{};
		size_t len = 0;
		for (; len + 1 < sizeof(buf); ++len)
		{
			const char c = s[len];
			if (c == '\0')
				break;
			if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
				return;
			buf[len] = c;
		}
		if (len < 4)
			return;
		std::lock_guard lk(g_mtx);
		g_currentScene.assign(buf, len);
	}

	// ---- Guest Poyo hooks ----
	PoyoBridge::GuestHookAction HookReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		ctx.gpr[3] = 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookReturnOne(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		ctx.gpr[3] = 1u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookReturnVoid(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookMsbtGetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t overrideVa = LookupMsbtOverrideGuestVa(ctx.gpr[4]);
		if (overrideVa != 0)
		{
			ctx.gpr[3] = overrideVa;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextUtf16BySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=true: NEVER call CallGuest here — substitute ctx.gpr[5] in place!
		if (g_inPanelTextWrite || !g_onlineCssSession || !g_onCssLive)
			return PoyoBridge::GuestHookAction::RunOriginal;
		bool inRoom = false;
		uint32_t panelDoc = 0u;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			panelDoc = g_panelLumenDoc;
		}
		if (panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const int slot = static_cast<int>(ctx.gpr[4] - 11u);
		if (!inRoom && slot >= 2)
			return PoyoBridge::GuestHookAction::RunOriginal;
		std::string want;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			bool localReady = false;
			{
				std::lock_guard lk(g_mtx);
				localReady = g_roomLocalReady;
			}
			want = BuildPanelDisplayName(rm, slot, localReady);
		}
		else
		{
			want = BuildNonRoomPanelDisplayName(slot);
		}
		const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
		if (poolVa != 0u)
		{
			ctx.gpr[5] = poolVa;
			std::lock_guard lk(g_mtx);
			g_panelTexts[slot] = want;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextByLabelFmtBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: safe to call 0x02895AB4 to override panel nameplate (textIdx 11..14)
		if (g_inPanelTextWrite || !g_onlineCssSession || !g_onCssLive)
			return PoyoBridge::GuestHookAction::RunOriginal;
		bool inRoom = false;
		uint32_t panelDoc = 0u;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			panelDoc = g_panelLumenDoc;
		}
		if (panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const int slot = static_cast<int>(ctx.gpr[4] - 11u);
		if (!inRoom && slot >= 2)
			return PoyoBridge::GuestHookAction::RunOriginal;
		std::string want;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			bool localReady = false;
			{
				std::lock_guard lk(g_mtx);
				localReady = g_roomLocalReady;
			}
			want = BuildPanelDisplayName(rm, slot, localReady);
		}
		else
		{
			want = BuildNonRoomPanelDisplayName(slot);
		}
		const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
		if (poolVa != 0u)
		{
			g_inPanelTextWrite = true;
			PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
			g_inPanelTextWrite = false;
			std::lock_guard lk(g_mtx);
			g_panelTexts[slot] = want;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextByLabelBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: override panel nameplate (textIdx 11..14) on Room/1v1/2v2 CSS; keep StageSelect logging intact.
		if (!g_inPanelTextWrite && g_onlineCssSession && g_onCssLive)
		{
			bool inRoom = false;
			uint32_t panelDoc = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				panelDoc = g_panelLumenDoc;
			}
			if (panelDoc != 0u && ctx.gpr[3] == panelDoc && ctx.gpr[4] >= 11u && ctx.gpr[4] <= 14u)
			{
				const int slot = static_cast<int>(ctx.gpr[4] - 11u);
				if (inRoom || slot < 2)
				{
					std::string want;
					if (inRoom)
					{
						const auto rm = GetEffectiveRoomSnapshot();
						bool localReady = false;
						{
							std::lock_guard lk(g_mtx);
							localReady = g_roomLocalReady;
						}
						want = BuildPanelDisplayName(rm, slot, localReady);
					}
					else
					{
						want = BuildNonRoomPanelDisplayName(slot);
					}
					const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
					if (poolVa != 0u)
					{
						g_inPanelTextWrite = true;
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
						g_inPanelTextWrite = false;
						std::lock_guard lk(g_mtx);
						g_panelTexts[slot] = want;
						return PoyoBridge::GuestHookAction::Return;
					}
				}
			}
		}
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire) || !g_logMsbtLabels)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t lumen = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		const uint32_t lblPtr = ctx.gpr[5];
		if (lblPtr >= 0x02000000u && memory_isAddressRangeAccessible(lblPtr, 4))
		{
			char lbuf[64]{};
			std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(lblPtr)), sizeof(lbuf) - 1);
			std::string key = std::to_string(lumen) + ":" + std::to_string(slot) + ":" + lbuf;
			std::lock_guard lk(g_mtx);
			if (g_sssLoggedTitleTexts.size() < 48 && g_sssLoggedTitleTexts.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4SssText] lumen=0x{:08x} slot={} label='{}'", lumen, slot, lbuf);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookPanelNametagRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::panelNametag_refresh(widgetThis) at 0x028B7430.
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x38u, 4))
		{
			const uint8_t panelSlot = ReadU8(widgetThis + 0x18u);
			const uint32_t node = ReadBE32(widgetThis + 0x30u);
			const uint32_t doc = (node >= 0x10000000u && memory_isAddressRangeAccessible(node + 0x2Cu, 4))
				? ReadBE32(node + 0x2Cu) : 0u;
			std::lock_guard lk(g_mtx);
			if (panelSlot < 4u)
				g_panelNametagObj[panelSlot] = widgetThis;
			if (doc >= 0x10000000u)
				g_panelLumenDoc = doc;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCpuDialRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: hide "CPU Lv. 3" dial completely on Online CSS so SIT OUT / WATCHING cards stay clean grey.
		bool hide = false;
		{
			std::lock_guard lk(g_mtx);
			hide = g_onlineCssSession && g_onCssLive;
		}
		if (!hide || !g_hasLumenMcCopyHandle || !g_hasLumenMcSetVisible || !g_hasLumenMcReleaseHandle)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t dialThis = ctx.gpr[3];
		if (dialThis >= 0x10000000u && memory_isAddressRangeAccessible(dialThis + 0x24u, 8) &&
		    memory_isAddressRangeAccessible(kVaCpuDialHandleScratch, 8))
		{
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaCpuDialHandleScratch, dialThis + 0x24u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaCpuDialHandleScratch, 0u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaCpuDialHandleScratch, 2u);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCpuDialHitTest(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession && g_onCssLive)
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// ---- Native CSS Lumen polish hooks (btn_08 wrench, panel nothing/ctr, win counter) ----
	int FindPanelWidgetSlot(const std::array<uint32_t, 4>& arr, uint32_t widgetPtr) noexcept
	{
		for (int i = 0; i < 4; ++i)
		{
			if (arr[i] != 0u && arr[i] == widgetPtr)
				return i;
		}
		return -1;
	}

	bool ShouldHidePanelPrompt(int slotIdx, bool inRoom)
	{
		if (slotIdx < 0 || slotIdx >= 4)
			return false;
		if (!inRoom)
		{
			if (slotIdx != 1)
				return false;
			std::lock_guard lk(g_mtx);
			return !g_inTwosPartyMode && !g_charPickActive && !g_directPeerConnected && g_rankedOpponentName.empty();
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (slotIdx >= static_cast<int>(rm.slots.size()))
			return true;
		const auto& sl = rm.slots[slotIdx];
		if (!sl.occupied && !sl.open)
			return true; // CLOSED
		if (sl.occupied && (sl.sittingOut || sl.watching))
			return true; // SIT OUT / WATCHING
		const int localRoomSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		if (sl.occupied && slotIdx != localRoomSlot)
			return true; // occupied remote panel
		if (sl.occupied && slotIdx == localRoomSlot)
		{
			std::lock_guard lk(g_mtx);
			return g_localCoinPlaced || g_roomLocalReady;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookBtn08CustomWidgetRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ctx.gpr[3] >= 0x10000000u)
			g_btn08Widget.store(ctx.gpr[3], std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPanelNothingCtrCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		if (w >= 0x10000000u)
		{
			std::lock_guard lk(g_mtx);
			if (FindPanelWidgetSlot(g_panelNothingCtrWidgets, w) < 0 && g_panelNothingCtrCount < 4u)
				g_panelNothingCtrWidgets[g_panelNothingCtrCount++] = w;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void HidePanelNothingCtrNative(PoyoBridge::GuestHookContext& ctx, uint32_t w) noexcept
	{
		if (w < 0x10000000u || !g_hasLumenMcSetVisible)
			return;
		const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
		if (g_hasLumenMcCopyHandle && g_hasLumenMcGetChildByPath && g_hasLumenMcReleaseHandle &&
		    memory_isAddressRangeAccessible(w + 0x1Cu, 8u) &&
		    memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u) &&
		    memory_isAddressRangeAccessible(kVaNothingChildScratch, 8u) &&
		    memory_isAddressRangeAccessible(kVaNothingNameScratch, 16u))
		{
			char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaNothingNameScratch));
			std::memcpy(nmDst, "nothing_mc\0", 11u);
			std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
			std::memset(memory_getPointerFromVirtualOffset(kVaNothingChildScratch), 0, 8u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, w + 0x1Cu);
			if (ReadBE32(kVaNothingTmpScratch) != 0u)
			{
				PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaNothingChildScratch, kVaNothingTmpScratch, kVaNothingNameScratch);
				if (ReadBE32(kVaNothingChildScratch) != 0u)
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingChildScratch, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingChildScratch, 2u);
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
		}
		if (memory_isAddressRangeAccessible(w + 0x48u, 8u))
			PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, w + 0x48u, 0u);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
	}

	PoyoBridge::GuestHookAction HookPanelNothingSetVisible(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		int slotIdx = -1;
		if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
		{
			const uint8_t s = ReadU8(w + 0x18u);
			if (s < 4u)
				slotIdx = static_cast<int>(s);
		}
		bool active = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			active = g_onlineCssSession && g_onCssLive;
			inRoom = g_inRoomSessionMode;
			if (slotIdx >= 0 && slotIdx < 4)
				g_panelNothingCtrWidgets[slotIdx] = w;
			else
				slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
		}
		if (active && slotIdx >= 0 && ShouldHidePanelPrompt(slotIdx, inRoom))
		{
			HidePanelNothingCtrNative(ctx, w);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPanelCtrRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		int slotIdx = -1;
		if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
		{
			const uint8_t s = ReadU8(w + 0x18u);
			if (s < 4u)
				slotIdx = static_cast<int>(s);
		}
		bool active = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			active = g_onlineCssSession && g_onCssLive;
			inRoom = g_inRoomSessionMode;
			if (slotIdx >= 0 && slotIdx < 4)
				g_panelNothingCtrWidgets[slotIdx] = w;
			else
				slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
		}
		if (!active || slotIdx < 0 || !g_hasLumenMcSetVisible)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!ShouldHidePanelPrompt(slotIdx, inRoom))
			return PoyoBridge::GuestHookAction::RunOriginal;
		HidePanelNothingCtrNative(ctx, w);
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookPanelWinCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		if (w >= 0x10000000u)
		{
			std::lock_guard lk(g_mtx);
			if (FindPanelWidgetSlot(g_panelWinWidgets, w) < 0 && g_panelWinCount < 4u)
				g_panelWinWidgets[g_panelWinCount++] = w;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession && g_inRoomSessionMode && g_onCssLive)
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookLumenSetTextUtf16(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Lumen::SetTextUtf16(r3=lumenDoc, r4=textId, r5=utf16Ptr) at 0x028954F4.
		// Track every CSS Lumen text box bound to our runtime MSBT override pool so we can live-update it at 60fps!
		const uint32_t doc = ctx.gpr[3];
		const uint32_t textId = ctx.gpr[4];
		const uint32_t ptr = ctx.gpr[5];
		constexpr uint32_t kPoolEnd = kVaMsbtPoolBase + kMsbtPoolMaxSlots * kMsbtPoolSlotBytes;
		// Bind the wide "Stage Select" header bar (MmelStage_55) live in StageSelectScene!
		if (g_inOnlineStageStrike.load(std::memory_order_acquire) && doc >= 0x10000000u &&
		    ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
		{
			const uint32_t poolSlot = (ptr - kVaMsbtPoolBase) / kMsbtPoolSlotBytes;
			std::lock_guard lk(g_mtx);
			if (poolSlot == g_sssHeaderPoolSlot && g_sssHeaderPoolSlot != UINT32_MAX)
			{
				g_sssHeaderDoc = doc;
				g_sssHeaderTextId = textId;
				g_sssLastHeaderText.clear();
			}
		}
		// Log Lumen::SetTextUtf16 calls for our MSBT pool strings & panel slot docs when CEMU_SMASH4_LOG_MSBT=1
		if (g_logMsbtLabels && doc >= 0x10000000u && ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
		{
			const uint32_t poolSlot = (ptr - kVaMsbtPoolBase) / kMsbtPoolSlotBytes;
			std::string key = "utf16:" + std::to_string(doc) + ":" + std::to_string(textId) + ":" + std::to_string(poolSlot);
			if (g_loggedCssTextCalls.size() < 96 && g_loggedCssTextCalls.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4CssUtf16] doc=0x{:08x} textId={} poolSlot={}", doc, textId, poolSlot);
		}
		if (doc >= 0x10000000u && ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
			{
				bool found = false;
				for (auto& b : g_cssBoundLumenTexts)
				{
					if (b.lumenDoc == doc && b.textId == textId)
					{
						b.poolVa = ptr;
						found = true;
						break;
					}
				}
				if (!found && g_cssBoundLumenTexts.size() < 64)
				{
					g_cssBoundLumenTexts.push_back({ doc, textId, ptr });
				}
				// Record exact textId for any bound Room CSS panel nameplate/status doc!
				for (auto& pb : g_panelLumenBindings)
				{
					if (pb.lumenDoc == doc && pb.textId == 0u)
					{
						pb.textId = textId;
						pb.poolVa = ptr;
						break;
					}
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void SetMsbtOverride(const std::string& label, const std::string& utf8Text)
	{
		std::lock_guard lk(g_msbtMtx);
		auto it = g_msbtOverrides.find(label);
		if (it != g_msbtOverrides.end())
		{
			it->second.utf8 = utf8Text;
			WriteMsbtPoolUtf16Be(it->second.slotIdx, utf8Text);
			return;
		}
		if (g_msbtNextSlot >= kMsbtPoolMaxSlots)
			return;
		const uint32_t slot = g_msbtNextSlot++;
		g_msbtOverrides.emplace(label, MsbtSlot{ slot, utf8Text });
		WriteMsbtPoolUtf16Be(slot, utf8Text);
	}

	void ClearMsbtOverride(const std::string& label)
	{
		std::lock_guard lk(g_msbtMtx);
		g_msbtOverrides.erase(label);
	}


} // namespace Smash4Online
