#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online::Detail
{
	uint32_t Crc32Bytes(const uint8_t* data, size_t len) noexcept
	{
		uint32_t crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < len; ++i)
		{
			crc ^= data[i];
			for (int b = 0; b < 8; ++b)
				crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
		}
		return ~crc;
	}

	uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len, uint64_t seed) noexcept
	{
		uint64_t h = seed;
		for (size_t i = 0; i < len; ++i)
		{
			h ^= data[i];
			h *= 1099511628211ULL;
		}
		return h;
	}

	uint32_t ComputeAction9Mask(const std::array<uint8_t, 60>& kc) noexcept
	{
		uint32_t mask = 0u;
		if (kc[14] == 9u)
		{
			mask = 0x00000C00u;
			if (kc[17] == 9u)
				mask |= 0x00000030u;
			else
			{
				if (kc[15] == 9u) mask |= 0x00000010u;
				if (kc[16] == 9u) mask |= 0x00000020u;
			}
		}
		else
		{
			if (kc[12] == 9u) mask |= 0x00000400u;
			if (kc[13] == 9u) mask |= 0x00000800u;
			if (kc[17] == 9u)
				mask |= 0x00000030u;
			else
			{
				if (kc[15] == 9u) mask |= 0x00000010u;
				if (kc[16] == 9u) mask |= 0x00000020u;
			}
		}
		if (kc[18] == 9u) mask |= 0x00000008u;
		if (kc[19] == 9u) mask |= 0x00020000u;
		return mask;
	}

	void WriteUtf16BeNametag(uint32_t slotBase, const std::string& utf8) noexcept
	{
		if (utf8.empty())
		{
			WriteU8(slotBase + 0xE6u, 0u);
			for (uint32_t i = 0; i < 11; ++i)
				WriteBE16(slotBase + 0xE8u + i * 2u, 0u);
			return;
		}
		WriteU8(slotBase + 0xE6u, 1u);
		size_t outIdx = 0;
		for (size_t i = 0; i < utf8.size() && outIdx < 10; ++i)
		{
			const unsigned char ch = static_cast<unsigned char>(utf8[i]);
			if (ch >= 0x20 && ch < 0x7F)
				WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx++) * 2u, static_cast<uint16_t>(ch));
		}
		for (; outIdx < 11; ++outIdx)
			WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx) * 2u, 0u);
	}

	// Deterministically resolve Random picks (0 or 200) across all peers into guaranteed unlocked base starters.
	void ResolveRandomFighters(MatchSetup& setup, const std::string& matchId) noexcept
	{
		constexpr size_t kNumStarters = std::size(kUnlockedStarterFighterIds);
		for (size_t s = 0; s < setup.players.size(); ++s)
		{
			auto& p = setup.players[s];
			if (!p.active || !IsRandomFighterId(p.fighterId))
				continue;
			const std::string key = matchId + ":rand:" + std::to_string(s);
			const uint64_t h = Fnv1a64Bytes(reinterpret_cast<const uint8_t*>(key.data()), key.size());
			p.fighterId = kUnlockedStarterFighterIds[h % kNumStarters];
			p.costumeId = static_cast<uint8_t>((h >> 16) % CostumeCountForFighter(p.fighterId));
			cemuLog_log(LogType::Force, "[Smash4Online] Resolved Random slot {} -> fighter={} costume={}", s, p.fighterId, p.costumeId);
		}
	}

	// Map Smash 4 teamId (0=Red, 1=Blue, 2=Green) to a deterministic costume shade for plain Team Colors mode.
	// (Rainbow teams / FFA allow any costume index freely.)
	uint8_t PickTeamColorCostume(uint8_t teamId, uint8_t baseCostume, uint8_t maxCostumes) noexcept
	{
		// Conservative Smash 4 default palette stride offsets (slot 0=Red/Default, 1=Blue, 2=Green when available).
		// Idempotent so already-valid team shades (e.g. Blue 1 and 4) never oscillate every frame.
		const uint8_t teamBase = (teamId == 0u) ? 0u : ((teamId == 1u) ? 1u : 2u);
		if (maxCostumes >= 8u)
		{
			const uint8_t alt0 = static_cast<uint8_t>(teamBase % maxCostumes);
			const uint8_t alt1 = static_cast<uint8_t>((teamBase + 3u) % maxCostumes);
			if (baseCostume == alt0 || baseCostume == alt1)
				return baseCostume;
			const uint8_t shade = (baseCostume & 1u); // preserve subtle shade alternation for teammates
			return shade ? alt1 : alt0;
		}
		return static_cast<uint8_t>(teamBase % maxCostumes);
	}

	// Resolve identical (fighterId, costumeId) collisions deterministically; team-aware in plain Team Colors mode.
	void ResolveColorClashes(MatchSetup& setup, bool enforceTeamColors) noexcept
	{
		for (size_t i = 0; i < setup.players.size(); ++i)
		{
			auto& p = setup.players[i];
			if (!p.active || p.fighterId == 0xFF)
				continue;
			const uint8_t maxCostumes = CostumeCountForFighter(p.fighterId);
			if (enforceTeamColors && setup.teamBattle)
				p.costumeId = PickTeamColorCostume(p.teamId, p.costumeId, maxCostumes);
			else
				p.costumeId %= maxCostumes;

			for (uint8_t tries = 0; tries < maxCostumes; ++tries)
			{
				bool clash = false;
				for (size_t j = 0; j < i; ++j)
				{
					const auto& o = setup.players[j];
					if (o.active && o.fighterId == p.fighterId && o.costumeId == p.costumeId)
					{
						clash = true;
						break;
					}
				}
				if (!clash)
					break;
				if (enforceTeamColors && setup.teamBattle && maxCostumes >= 8u)
					p.costumeId = static_cast<uint8_t>((p.costumeId + 3u) % maxCostumes);
				else
					p.costumeId = static_cast<uint8_t>((p.costumeId + 1u) % maxCostumes);
			}
		}
	}

	uint64_t ComputeMatchSetupKey(const MatchSetup& setup, uint8_t gcSlotMask) noexcept
	{
		uint64_t h = 14695981039346656037ULL;
		auto mixU8 = [&](uint8_t v) { h ^= v; h *= 1099511628211ULL; };
		auto mixU32 = [&](uint32_t v) {
			mixU8(static_cast<uint8_t>((v >> 24) & 0xFFu));
			mixU8(static_cast<uint8_t>((v >> 16) & 0xFFu));
			mixU8(static_cast<uint8_t>((v >> 8) & 0xFFu));
			mixU8(static_cast<uint8_t>(v & 0xFFu));
		};
		mixU8(setup.stageId);
		mixU8(setup.stageForm);
		mixU8(static_cast<uint8_t>(setup.substageVariant));
		mixU8(setup.stockCount);
		mixU8(setup.timeMinutes);
		mixU8(setup.teamBattle ? 1u : 0u);
		mixU8(setup.teamAttack ? 1u : 0u);
		mixU8(setup.pauseEnabled ? 1u : 0u);
		mixU8(gcSlotMask);
		mixU32(static_cast<uint32_t>((setup.matchSeed >> 32) & 0xFFFFFFFFu));
		mixU32(static_cast<uint32_t>(setup.matchSeed & 0xFFFFFFFFu));
		for (size_t s = 0; s < setup.players.size(); ++s)
		{
			const auto& p = setup.players[s];
			if (!p.active)
			{
				mixU8(0u);
				continue;
			}
			mixU8(1u);
			mixU8(static_cast<uint8_t>(s));
			mixU8(p.fighterId);
			mixU8(p.costumeId);
			mixU8(p.teamId);
			mixU8(p.isCpu ? 1u : 0u);
			mixU8(static_cast<uint8_t>(p.padSlot));
			mixU8(p.hasKeyConfig ? 1u : 0u);
			mixU32(p.hasKeyConfig ? Crc32Bytes(p.keyConfig.data(), p.keyConfig.size()) : 0u);
		}
		return h;
	}

	void WriteCssRuleBlock(bool writeTeamBattle, bool teamBattle, uint8_t stockCount, uint8_t timeMinutes,
	                       bool teamAttack, bool pauseEnabled, uint8_t style, uint8_t damageRatio,
	                       bool scoreDisplay, bool damageGauge) noexcept
	{
		if (writeTeamBattle)
			WriteU8(kVaCssSelectionBlock + 0x458u, teamBattle ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x459u, 0u); // customs off
		WriteU8(kVaCssSelectionBlock + 0x45Au, 0u); // handicap off
		WriteU8(kVaCssSelectionBlock + 0x45Bu, style); // ruleMode: 0=Time, 1=Stock, 2=Coin
		WriteU8(kVaCssSelectionBlock + 0x45Cu, damageRatio); // launchRate (x10: 5..20)
		WriteBE32(kVaCssSelectionBlock + 0x460u, static_cast<uint32_t>(stockCount)); // Stock count (BE32!)
		WriteU8(kVaCssSelectionBlock + 0x467u, teamAttack ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x468u, timeMinutes); // Time minutes
		WriteU8(kVaCssSelectionBlock + 0x469u, pauseEnabled ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Au, scoreDisplay ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Bu, damageGauge ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Cu, 0xFFu); // sdPenalty = -1
	}


	void InjectPreBuildMatchSetup(const MatchSetup& setup) noexcept
	{
		uint8_t style = 1u;
		uint8_t damageRatio = 10u;
		uint8_t itemFreq = 0u;
		bool scoreDisplay = false;
		bool damageGauge = true;
		bool pauseEnabled = setup.pauseEnabled;
		(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisplay, damageGauge, pauseEnabled);

		// 1. Ruleset (live +0x00 and backup +0x4C pair inside appState)
		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, style);
			WriteU8(r + 0x01u, setup.timeMinutes);
			WriteU8(r + 0x02u, setup.stockCount);
			WriteU8(r + 0x03u, 0u); // Customs off
			WriteU8(r + 0x04u, damageRatio);
			WriteU8(r + 0x05u, 0u); // Stage choice: Choose
			WriteU8(r + 0x06u, 0u); // Handicap off
			WriteU8(r + 0x0Au, setup.timeMinutes);
			WriteU8(r + 0x0Bu, setup.teamAttack ? 1u : 0u);
			WriteU8(r + 0x0Cu, pauseEnabled ? 1u : 0u);
			WriteU8(r + 0x0Du, scoreDisplay ? 1u : 0u);
			WriteU8(r + 0x0Fu, damageGauge ? 1u : 0u);
			WriteU8(r + 0x10u, 0xFFu); // SD penalty -1
		}
		// Items (0=Off in competitive 1v1; room rules may override frequency)
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		if (itemFreq == 0u)
		{
			WriteBE32(kVaAppState + 0xE8u, 0u);
			WriteBE32(kVaAppState + 0xECu, 0u);
			WriteBE32(kVaAppState + 0xF0u, 0u);
		}
		// Regular 4-Player Smash mode (0x01) in appState+0x68 (0x104882A8)
		WriteBE32(kVaGlobalModeId, 0x01u);
		WriteCssRuleBlock(true, setup.teamBattle, setup.stockCount, setup.timeMinutes, setup.teamAttack,
			pauseEnabled, style, damageRatio, scoreDisplay, damageGauge);

		// 2. CSS selection block (0x1048BDCC): 8 x 0x80 slots + stage vote + selected_stage (+0x470)
		auto writeStage12 = [&](uint32_t addr) {
			if (!IsGuestWritable(addr, 12))
				return;
			uint8_t* dst = memory_getPointerFromVirtualOffset(addr);
			Rollback::EnsureWritable(dst, 12);
			std::memset(dst, 0, 12);
			dst[0] = setup.stageId;                          // raw/clicked UI stage ID
			dst[1] = setup.stageId;                          // resolved UI stage ID (read by sub_03019780 & sub_0301480C)
			dst[2] = (setup.stageForm == 0u) ? 1u : 0u;      // 1 = Normal, 0 = Omega (verified in sub_02245B18 & sub_030A9000)
			dst[8] = (setup.stageId == 20u)                  // Lylat (UI ID 20 -> internal 0x0C Assault)
				? static_cast<uint8_t>(std::clamp<int8_t>(setup.substageVariant, 0, 2))
				: 0u;
		};

		for (uint32_t slot = 0; slot < 8; ++slot)
		{
			const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
			const auto& p = setup.players[slot];
			if (p.active && p.fighterId != 0xFF)
			{
				WriteU8(sb + 0x18u + 0x00u, 0u); // handicap
				WriteU8(sb + 0x18u + 0x01u, p.isCpu ? p.cpuLevel : 0u);
				WriteU8(sb + 0x18u + 0x02u, p.fighterId); // display fighterId
				WriteU8(sb + 0x18u + 0x04u, p.costumeId); // display costumeId
				WriteU8(sb + 0x18u + 0x05u, setup.teamBattle ? p.teamId : 0u);
				WriteU8(sb + 0x18u + 0x06u, p.isCpu ? 0u : 2u); // CSS Selection Block: 0=CPU, 1=Empty, 2=HUMAN, 3=amiibo
				WriteU8(sb + 0x18u + 0x07u, p.fighterId);
				WriteU8(sb + 0x18u + 0x08u, p.costumeId);
				// Also bind pad slot in appState + 0xB58 (8 x 12B)
				const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
				WriteU8(padEntry + 0x00u, static_cast<uint8_t>(p.isCpu ? -1 : (p.padSlot >= 0 ? p.padSlot : static_cast<int8_t>(slot))));
				WriteU8(padEntry + 0x01u, 120u); // default keyconfig idx (overridden by SetSlotKeyConfig hook)
			}
			else
			{
				WriteU8(sb + 0x18u + 0x02u, 0xFFu);
				WriteU8(sb + 0x18u + 0x04u, 0u);
				WriteU8(sb + 0x18u + 0x06u, 1u); // 1=Empty/Disabled
				WriteU8(sb + 0x18u + 0x07u, 0xFFu);
				WriteU8(sb + 0x18u + 0x08u, 0u);
				const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
				WriteU8(padEntry + 0x00u, static_cast<uint8_t>(-1));
				WriteU8(padEntry + 0x01u, 120u);
			}
			writeStage12(sb + 0x74u);
		}
		writeStage12(kVaCssSelectionBlock + kCssStageBlockOff);

		// 3. Seed Master PRNG (0x105759C0..0x105759CF)
		const uint32_t sHi = static_cast<uint32_t>((setup.matchSeed >> 32) & 0xFFFFFFFFu);
		const uint32_t sLo = static_cast<uint32_t>(setup.matchSeed & 0xFFFFFFFFu);
		WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
		WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
		WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
		WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);
	}

	// Patch post-build MatchPlayerSetup[8] nametags, resolved costumes, and PRNG inside LaunchMelee.
	void ApplyPostBuildMatchSetup(const MatchSetup& setup) noexcept
	{
		uint8_t style = 1u, damageRatio = 10u, itemFreq = 0u;
		bool scoreDisp = false, damageGauge = true, pauseNorm = setup.pauseEnabled;
		(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisp, damageGauge, pauseNorm);
		for (uint32_t slot = 0; slot < 8; ++slot)
		{
			const auto& p = setup.players[slot];
			const uint32_t mpBase = kVaMatchPlayerSetupBase + slot * kMatchPlayerSetupStride;
			if (!p.active || p.fighterId == 0xFF)
				continue;
			WriteU8(mpBase + 0x02u, p.isCpu ? 1u : 0u); // MatchPlayerSetup kind: 0=Human, 1=CPU, 2=Empty
			WriteU8(mpBase + 0x05u, (style == 1u) ? setup.stockCount : 0u); // MatchPlayerSetup +0x05 = per-player stockCount (0=Time/Coin, >0=Stock)
			WriteU8(mpBase + 0x06u, p.costumeId);
			WriteU8(mpBase + 0x08u, p.costumeId);
			if (!p.isCpu && p.padSlot >= 0)
				WriteU8(mpBase + 0x09u, static_cast<uint8_t>(p.padSlot));
			WriteU8(mpBase + 0x26u, 120u); // default keyconfig idx so sub_030195F8 never dereferences stale local SaveData before HookSetSlotKeyConfig
			WriteUtf16BeNametag(mpBase, p.nametag);
		}
		// Re-seed Master PRNG right before MeleeScene consumes it in BattleScene::InitMatchAndSeed
		Smash4Online::ReseedMatchPrngNow();
		// MatchSetup base is 0x10470D30 (sub_02FFFF4C): +0x60=timeFrames, +0x64=stocks
		cemuLog_log(LogType::Force, "[Smash4Online] MatchSetup post-build: stocks={} timeFrames={} teamBattle={} ruleMode={} mode={} bits0=0x{:08x} bits1=0x{:08x} teamW={}",
			ReadBE32(0x10470D94u), ReadBE32(0x10470D90u), setup.teamBattle ? 1 : 0,
			static_cast<unsigned>(ReadU8(kVaCssSelectionBlock + 0x45Bu)),
			ReadBE32(0x10470D30u), ReadBE32(0x10470D44u), ReadBE32(0x10470D48u), ReadBE32(0x10470D88u));
	}

	bool ReadLocalCssKeyConfig(std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept
	{
		kcOut.fill(0);
		tagUtf8Out.clear();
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
		const uint32_t padEntry = kVaAppState + 0xB58u + static_cast<uint32_t>(localSlot) * 12u;
		if (!memory_isAddressRangeAccessible(padEntry + 2u, 1u))
			return false;
		const uint8_t kcIdx = ReadU8(padEntry + 1u);
		if (kcIdx >= 120u)
			return false;
		const uint32_t table = ReadBE32(kVaNameTagTablePtr);
		const uint32_t entryVa = table + static_cast<uint32_t>(kcIdx) * kNameTagEntryStride;
		if (table < 0x10000000u || !memory_isAddressRangeAccessible(entryVa, kNameTagKeyConfigOff + 60u))
			return false;
		std::memcpy(kcOut.data(), memory_getPointerFromVirtualOffset(entryVa + kNameTagKeyConfigOff), 60u);
		// Decode up to 10 UTF-16BE characters at entryVa + 0x00 into ASCII/UTF-8 tag name.
		for (uint32_t i = 0; i < 10u; ++i)
		{
			const uint16_t ch = ReadBE16(entryVa + i * 2u);
			if (ch == 0u)
				break;
			if (ch >= 0x20u && ch < 0x7Fu)
				tagUtf8Out.push_back(static_cast<char>(ch));
			else if (ch < 0x800u)
			{
				tagUtf8Out.push_back(static_cast<char>(0xC0u | (ch >> 6)));
				tagUtf8Out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
			}
		}
		return true;
	}

	bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
	                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (!g_inRoomSessionMode)
			return false;
		styleOut = g_roomRules.style;
		damageRatioOut = g_roomRules.damageRatio;
		itemFreqOut = g_roomRules.itemFrequency;
		scoreDispOut = g_roomRules.scoreDisplay;
		damageGaugeOut = g_roomRules.damageGauge;
		pauseNormOut = g_roomRules.pauseNormal;
		return true;
	}


	void Fnv1aMixU8(uint32_t& h, uint8_t v) noexcept
	{
		h ^= static_cast<uint32_t>(v);
		h *= 0x01000193u;
	}

	void Fnv1aMixBE32(uint32_t& h, uint32_t v) noexcept
	{
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 24) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 16) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 8) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>(v & 0xFFu));
	}

	float BitsToFloat(uint32_t bits) noexcept
	{
		float f = 0.0f;
		std::memcpy(&f, &bits, sizeof(f));
		return f;
	}

	uint32_t SnapshotGameplayState(std::string& descOut)
	{
		const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		uint32_t remainingFrames = 0;
		uint32_t liveMatchFrame = 0;
		if (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 0x18u))
		{
			remainingFrames = ReadBE32(matchCtrl + 0x310u); // Timer+0x04: live countdown frames (verified in sub_02FCF324 & sub_02FCF688)
			liveMatchFrame = ReadBE32(matchCtrl + 0x314u);  // Timer+0x08: elapsed match frames
		}
		uint32_t prng[4]{};
		for (uint32_t i = 0; i < 4; ++i)
			prng[i] = ReadBE32(kVaMasterPrng + i * 4u);

		uint32_t h = 0x811C9DC5u;
		Fnv1aMixBE32(h, remainingFrames);
		Fnv1aMixBE32(h, liveMatchFrame);
		for (uint32_t i = 0; i < 4; ++i)
			Fnv1aMixBE32(h, prng[i]);

		uint32_t slotCount = 0;
		const uint32_t mgr = ReadBE32(kVaFighterManagerPtr);
		if (mgr >= 0x10000000u && memory_isAddressRangeAccessible(mgr, 0x48u))
			slotCount = std::min<uint32_t>(ReadBE32(mgr + 0x18u), 8u);
		Fnv1aMixBE32(h, slotCount);

		char buf[768];
		int pos = std::snprintf(buf, sizeof(buf),
			"liveF=%u tmr=%.2f prng=%08x:%08x:%08x:%08x slots=%u",
			liveMatchFrame, static_cast<float>(remainingFrames) / 60.0f, prng[0], prng[1], prng[2], prng[3], slotCount);
		if (pos < 0)
			pos = 0;

		for (uint32_t slot = 0; slot < slotCount; ++slot)
		{
			uint8_t valid = 0;
			uint8_t subIdx = 0;
			uint8_t stateByte = 0;
			uint32_t x = 0, y = 0, z = 0, lr = 0;
			const uint32_t entry = ReadBE32(mgr + 0x24u + slot * 4u);
			if (entry >= 0x10000000u && memory_isAddressRangeAccessible(entry + 0x14F0u, 1u) &&
			    memory_isAddressRangeAccessible(entry + 0xDC0u, 16u))
			{
				subIdx = ReadU8(entry + 0x14E9u);
				if (subIdx >= 4u)
					subIdx = 0u;
				stateByte = ReadU8(entry + 0x14EFu);
				const uint32_t fighter = ReadBE32(entry + 0xDC0u + subIdx * 4u);
				if (fighter >= 0x10000000u && memory_isAddressRangeAccessible(fighter + 0x0Cu, 4u))
				{
					const uint32_t modAcc = ReadBE32(fighter + 0x0Cu);
					if (modAcc >= 0x10000000u && memory_isAddressRangeAccessible(modAcc + 0x18u, 4u))
					{
						const uint32_t posture = ReadBE32(modAcc + 0x18u);
						if (posture >= 0x10000000u && memory_isAddressRangeAccessible(posture + 0x1Cu, 12u) &&
						    memory_isAddressRangeAccessible(posture + 0x60u, 4u))
						{
							valid = 1;
							x = ReadBE32(posture + 0x1Cu);
							y = ReadBE32(posture + 0x20u);
							z = ReadBE32(posture + 0x24u);
							lr = ReadBE32(posture + 0x60u);
						}
					}
				}
			}
			Fnv1aMixU8(h, valid);
			Fnv1aMixU8(h, subIdx);
			Fnv1aMixU8(h, stateByte);
			Fnv1aMixBE32(h, x);
			Fnv1aMixBE32(h, y);
			Fnv1aMixBE32(h, z);
			Fnv1aMixBE32(h, lr);
			if (pos < static_cast<int>(sizeof(buf)) - 72)
			{
				int n = 0;
				if (valid)
				{
					n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
						" [%u:st=%u x=%.2f y=%.2f z=%.2f lr=%.1f]",
						slot, static_cast<unsigned>(stateByte),
						BitsToFloat(x), BitsToFloat(y), BitsToFloat(z), BitsToFloat(lr));
				}
				else
				{
					n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
						" [%u:inv]", slot);
				}
				if (n > 0)
					pos += n;
			}
		}
		descOut.assign(buf, static_cast<size_t>(std::min<int>(pos, static_cast<int>(sizeof(buf)) - 1)));
		return h;
	}

	uint64_t Fnv1a64(const std::string& s) noexcept
	{
		uint64_t h = 14695981039346656037ULL;
		for (unsigned char c : s)
		{
			h ^= c;
			h *= 1099511628211ULL;
		}
		return h ? h : 0x534D345355533330ULL;
	}


	MatchSetup BuildSetupFromHandover(const BrawlOnlineCore::MatchHandover& ho)
	{
		RoomRulesConfig rules{};
		bool inRoom = false;
		BrawlOnlineCore::RoomSnapshot rm{};
		{
			std::lock_guard lk(g_mtx);
			rules = g_roomRules;
			inRoom = g_inRoomSessionMode;
		}
		if (inRoom)
		{
			rm = GetEffectiveRoomSnapshot();
			if (rm.rules.valid)
			{
				rules.stocks = rm.rules.stocks;
				rules.timeMinutes = rm.rules.timeMinutes;
				rules.teamAttack = rm.rules.teamAttack;
			}
		}

		// Refresh live NameTag KeyConfig unless explicitly test-overridden.
		std::array<uint8_t, 60> liveKc{};
		std::string liveTag;
		bool hasLiveKc = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_testKeyConfigOverride)
			{
				hasLiveKc = true;
				liveKc = g_testKeyConfig;
			}
		}
		if (!hasLiveKc)
		{
			hasLiveKc = ReadLocalCssKeyConfig(liveKc, liveTag);
			std::lock_guard lk(g_mtx);
			g_hasRememberedKeyConfig = hasLiveKc;
			if (hasLiveKc)
				g_rememberedKeyConfig = liveKc;
			if (!liveTag.empty())
				g_rememberedNameTag = liveTag;
		}

		MatchSetup s{};
		s.stageId = (!ho.starters.empty() && ho.starters[0] < 0xFF) ? static_cast<uint8_t>(ho.starters[0]) : 1u;
		s.stageForm = 0;
		s.bgmId = 0xFF;
		s.stockCount = inRoom ? rules.stocks : 2u;
		s.timeMinutes = inRoom ? rules.timeMinutes : 6u;
		s.teamBattle = inRoom && (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa);
		s.teamAttack = inRoom ? rules.teamAttack : true;
		s.pauseEnabled = inRoom ? rules.pauseNormal : false;
		s.autoSkipResults = true;
		s.saltyRunback = inRoom ? (rules.bestOf <= 1u)
			: (ho.mode == BrawlOnlineCore::SearchMode::Unranked || ho.mode == BrawlOnlineCore::SearchMode::Direct);
		s.rankedMode = (!inRoom && ho.mode == BrawlOnlineCore::SearchMode::Ranked);
		s.startNetSession = true;
		s.matchSeed = Fnv1a64(ho.matchId);

		const bool localIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
		uint8_t humanMask = 0u;
		for (const auto& p : ho.players)
		{
			if (p.slot < 0 || p.slot >= 8)
				continue;
			auto& dst = s.players[p.slot];
			dst.active = true;
			dst.isCpu = p.isBot;
			if (!p.isBot && p.slot < 4)
				humanMask |= static_cast<uint8_t>(1u << p.slot);
			if (inRoom && p.slot < static_cast<int>(rm.slots.size()))
				dst.teamId = rm.slots[p.slot].team;
			dst.fighterId = p.isLocal ? g_rememberedFighterId : kDefaultRosterFighterIds[p.slot % 4];
			dst.costumeId = p.isLocal ? g_rememberedCostumeId : 0u;
			if (p.isLocal && hasLiveKc)
			{
				dst.hasKeyConfig = true;
				dst.keyConfig = liveKc;
			}
			if (p.isBot)
				dst.padSlot = -1;
			else if (p.isLocal && localIsGc)
				dst.padSlot = static_cast<int8_t>(9 + p.slot);
			else
				dst.padSlot = (p.slot == 0) ? 0 : static_cast<int8_t>(p.slot + 1); // 0=VPAD0, 2..4=KPAD0..2
			dst.nametag = !p.displayName.empty() ? p.displayName : (!liveTag.empty() && p.isLocal ? liveTag : p.connectCode);
		}
		g_activeHumanSlotMask.store(humanMask, std::memory_order_release);
		return s;
	}


	void RecordMatchResultFromGuestLocked() noexcept
	{
		const uint32_t gameNum = (g_activeGameNumber == 0u) ? 1u : g_activeGameNumber;
		if (g_abortingToCss.load(std::memory_order_relaxed) || g_desyncDetectedInGame)
			return;
		if (g_recordedResultForGame == gameNum)
			return;
		if (!memory_isAddressRangeAccessible(kVaMatchResult, 0x28u))
			return;

		MatchResultSummary mr{};
		mr.valid = true;
		mr.gameNumber = gameNum;
		mr.isTeamBattle = (ReadU8(kVaMatchResult + 0x02u) != 0u);
		mr.numWinners = ReadU8(kVaMatchResult + 0x12u);
		mr.winnerSlot = ReadU8(kVaMatchResult + 0x22u);
		mr.winnerTeam = ReadU8(kVaMatchResult + 0x23u);
		mr.displayWinnerSlot = ReadU8(kVaMatchResult + 0x24u);
		mr.lastPlaceSlot = ReadU8(kVaMatchResult + 0x25u);

		for (uint32_t s = 0; s < 8u; ++s)
		{
			const uint32_t base = kVaMatchResultPlayers + s * kMatchResultPlayerStride;
			if (!memory_isAddressRangeAccessible(base, 0x2474u))
				break;
			auto& pr = mr.players[s];
			pr.kind = static_cast<int8_t>(ReadU8(base + 0x03u));
			pr.elimFrame = ReadBE32(base + 0x2470u);
			pr.stocks = (pr.elimFrame == 0u) ? ReadBE16(base + 0x0Eu) : 0u;
			pr.rank = ReadU8(base + 0x15u);
			pr.kos = ReadBE32(base + 0x18u);
			pr.falls = ReadBE32(base + 0x1Cu);
			pr.sds = ReadBE16(base + 0x20u);
		}

		g_recordedResultForGame = gameNum;
		g_lastMatchResult = mr;

		const bool validWinner = (mr.winnerSlot < 8u);
		if (validWinner)
			g_setWins[mr.winnerSlot]++;

		if (g_activeSetup.rankedMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::ReportedGameResult rep{};
			rep.end = 0u;
			rep.game = gameNum;
			rep.winner = mr.winnerSlot;
			rep.numPlayers = 2;
			rep.stageId = g_activeSetup.stageId;
			rep.frames = static_cast<uint32_t>(Rollback::GetSimFrame());
			for (int s = 0; s < 4; ++s)
			{
				if (g_activeSetup.players[s].active)
				{
					rep.presentMask |= static_cast<uint8_t>(1u << s);
					rep.stocks[s] = mr.players[s].stocks;
					rep.fighterId[s] = g_activeSetup.players[s].fighterId;
					rep.team[s] = g_activeSetup.players[s].teamId;
					rep.place[s] = mr.players[s].rank;
				}
			}
			BrawlOnlineCore::RankedOnGameResult(rep);
			BrawlOnlineCore::StageSetupOnGameResult(mr.winnerSlot, g_activeSetup.stageId);
			if (!BrawlOnlineCore::StageSetupSetDone())
			{
				g_pendingBo3NextGame = true;
				g_pendingClearHandoverOnReturn = false;
			}
			else
			{
				g_pendingBo3NextGame = false;
				g_pendingClearHandoverOnReturn = true;
			}
		}
		else if (g_inRoomSessionMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto rm = g_mockRoomActive ? g_mockRoomSnapshot : BrawlOnlineCore::GetRoomSnapshot();
			if (rm.set.active)
			{
				const uint8_t winSide = (mr.winnerSlot == rm.set.sideSlots[1]) ? 1u : 0u;
				BrawlOnlineCore::RoomReportSetGame(rm.set.game, winSide, g_activeSetup.stageId);
			}
		}

		cemuLog_log(LogType::Force,
			"[Smash4Online] MatchResult game={} winnerSlot={} teams={} numWinners={} setWins=[{},{}] ranked={} bo3Next={} stage={}",
			gameNum, mr.winnerSlot, mr.isTeamBattle ? 1 : 0, mr.numWinners,
			g_setWins[0], g_setWins[1], g_activeSetup.rankedMode ? 1 : 0,
			g_pendingBo3NextGame ? 1 : 0, g_activeSetup.stageId);
	}

	void ApplyMeleeAbortFlags(uint32_t meleePausePtr) noexcept
	{
		if (meleePausePtr < 0x10000000u || !memory_isAddressRangeAccessible(meleePausePtr + 0x18Cu, 1))
			return;
		WriteU8(meleePausePtr + 0x18Cu, 0u);
		WriteU8(meleePausePtr + 0x18Au, 1u);
		WriteU8(meleePausePtr + 0x18Bu, 1u);
		if (g_hasStateLrasDone && memory_isAddressRangeAccessible(meleePausePtr + 0x1F4u, 8))
		{
			const uint32_t curStateFn = ReadBE32(meleePausePtr + 0x1F8u);
			if (curStateFn != 0x02FC6300u && curStateFn != 0x02FC6374u && curStateFn != 0x02FC647Cu && curStateFn != 0x02FC6570u)
			{
				WriteBE16(meleePausePtr + 0x1F4u, 0u);
				WriteBE16(meleePausePtr + 0x1F6u, 0xFFFFu);
				WriteBE32(meleePausePtr + 0x1F8u, 0x02FC6300u);
			}
		}
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept
	{
		const State st = g_state.load(std::memory_order_acquire);
		if (st != State::LaunchingMatch && st != State::InMatchRollback)
			return false;
		const uint64_t seed = g_activeMatchSeedAtomic.load(std::memory_order_acquire);
		const uint64_t simSecs = Rollback::GetSimFrame() / 60ULL;
		ticksOut = (834840000ULL + (seed % 86400ULL) + simSecs) * 62156250ULL;
		return true;
	}


	void ReseedMatchPrngNow()
	{
		uint64_t matchSeed = 0;
		{
			std::lock_guard lk(g_mtx);
			matchSeed = g_activeSetup.matchSeed;
		}
		const uint32_t sHi = static_cast<uint32_t>((matchSeed >> 32) & 0xFFFFFFFFu);
		const uint32_t sLo = static_cast<uint32_t>(matchSeed & 0xFFFFFFFFu);
		WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
		WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
		WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
		WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);
		{
			std::lock_guard lk(g_gpTraceMtx);
			g_lastLoggedChkFrame = -1;
			for (auto& e : g_gpTraceRing)
				e.frame = -1;
		}
	}

	uint32_t ComputeGameplayChecksum(int32_t simFrame)
	{
		std::string desc;
		const uint32_t chk = SnapshotGameplayState(desc);
		bool shouldLog = false;
		{
			std::lock_guard lk(g_gpTraceMtx);
			auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
			slot.frame = simFrame;
			slot.checksum = chk;
			slot.desc = desc;
			if ((simFrame == 0 || simFrame == 60 || simFrame == 180 || simFrame == 240 || simFrame == 300) &&
			    simFrame > g_lastLoggedChkFrame)
			{
				g_lastLoggedChkFrame = simFrame;
				shouldLog = true;
			}
		}
		if (shouldLog)
			cemuLog_log(LogType::Force, "[Smash4GameplayChk] simFrame={} chk=0x{:08x} {}", simFrame, chk, desc);
		return chk;
	}

	std::string DescribeGameplayState()
	{
		std::string desc;
		(void)SnapshotGameplayState(desc);
		return desc;
	}

	std::string LookupGameplayChecksumTrace(int32_t simFrame)
	{
		std::lock_guard lk(g_gpTraceMtx);
		const auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
		if (slot.frame != simFrame)
			return "<missing>";
		char hdr[32];
		std::snprintf(hdr, sizeof(hdr), "chk=0x%08x ", slot.checksum);
		return std::string(hdr) + slot.desc;
	}


} // namespace Smash4Online
