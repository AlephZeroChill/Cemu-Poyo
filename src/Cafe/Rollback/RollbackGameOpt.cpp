#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/LaunchSettings.h"

#include <atomic>
#include <cstdlib>
#include <vector>

namespace RollbackGameOpt
{
	namespace
	{
		// Super Smash Bros. for Wii U (USA)
		constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144f00ULL;
		constexpr uint32_t kSmash4UsaBaseRpxHash = 0xdf40dcd0u; // v16 (base disc / Rev 10)
		constexpr uint32_t kSmash4UsaV304RpxHash = 0xc80dd694u; // v304 (v1.1.7 final update + DLC)

		struct Smash4Profile
		{
			uint32_t rpxHash;
			const char* versionLabel;
			std::span<const ResimSkipHookDesc> level1;
			std::span<const ResimSkipHookDesc> level2Extra;
		};

		// ---- USA Base v16 (cross_f.rpx hash 0xdf40dcd0) ----
		// Level 1: 100% 0-byte 1080p pixel-exact pure-render skips (verified over 1,200f / 113 rollbacks).
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel1[] = {
			{ 0x030a9f90u, false, "core0_scene_render" },
			{ 0x030a95c8u, false, "RenderManager::renderMainCore1" },
			{ 0x03079290u, false, "SceneManager::prepareRender1" },
			{ 0x030792fcu, false, "SceneManager::prepareRender2" },
			{ 0x030a7588u, false, "endRenderWait_gx2Flush" },
			{ 0x0347fbf4u, false, "NU::CommandDrawModel::execute" },
			{ 0x0347ff50u, false, "NU::CommandDrawCustomDraw::execute" },
			{ 0x03447b8cu, false, "NU3G::drawSubmitA" },
			{ 0x03447f04u, false, "NU3G::drawSubmitB" },
			{ 0x022d3e60u, false, "MeleeScene::preUpdate1" },
			{ 0x02736c6cu, false, "MeleeScene::preUpdate2_submitA" },
			{ 0x02d8f460u, false, "MeleeScene::preUpdate2_submitB" },
			{ 0x0269be24u, false, "MeleeScene::preUpdate2_submitC" },
			{ 0x02e08070u, false, "MeleeScene::preUpdate2_uiA" },
			{ 0x02e080dcu, false, "MeleeScene::preUpdate2_uiB" },
			{ 0x02d3092cu, false, "BattleApp::preRenderUi" },
			{ 0x02b0fc18u, false, "EffectPreRenderPass1" },
		};
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel2Extra[] = {
			{ 0x02d667e0u, false, "BattleApp::updateGraphicsAndEffects" },
		};

		// ---- USA Update v304 / v1.1.7 (cross_f.rpx hash 0xc80dd694) ----
		// Level 1: 100% 0-byte 1080p pixel-exact pure-render skips (including the 4 verified
		// pixel-exact sub-calls split out of BattleApp::updateGraphicsAndEffects).
		constexpr ResimSkipHookDesc kSmash4UsaV304Level1[] = {
			{ 0x03333a48u, false, "core0_scene_render" },
			{ 0x03333060u, false, "RenderManager::renderMainCore1" },
			{ 0x03302748u, false, "SceneManager::prepareRender1" },
			{ 0x033027b4u, false, "SceneManager::prepareRender2" },
			{ 0x0333100cu, false, "endRenderWait_gx2Flush" },
			{ 0x037173ecu, false, "NU::CommandDrawModel::execute" },
			{ 0x03717748u, false, "NU::CommandDrawCustomDraw::execute" },
			{ 0x036decc4u, false, "NU3G::drawSubmitA" },
			{ 0x036df03cu, false, "NU3G::drawSubmitB" },
			{ 0x023a7fe0u, false, "MeleeScene::preUpdate1" },
			{ 0x02919e48u, false, "MeleeScene::preUpdate2_submitA" },
			{ 0x03023dc8u, false, "MeleeScene::preUpdate2_submitB" },
			{ 0x0287e96cu, false, "MeleeScene::preUpdate2_submitC" },
			{ 0x0309bef4u, false, "MeleeScene::preUpdate2_uiA" },
			{ 0x0309bf60u, false, "MeleeScene::preUpdate2_uiB" },
			{ 0x02fbd46cu, false, "BattleApp::preRenderUi" },
			{ 0x02d88b28u, false, "EffectPreRenderPass1" },
			{ 0x02bf3c68u, false, "BattleObjectManager::updateVisuals" },
			{ 0x028fa184u, false, "BattleUiManager::update" },
			{ 0x02fca150u, false, "BattleApp::updateVisualList" },
			{ 0x033fbe6cu, false, "BattleApp::runRenderCallbacks" },
		};
		constexpr ResimSkipHookDesc kSmash4UsaV304Level2Extra[] = {
			{ 0x02ff53fcu, false, "BattleApp::updateGraphicsAndEffects" },
		};

		constexpr Smash4Profile kSmash4UsaProfiles[] = {
			{ kSmash4UsaBaseRpxHash, "USA base v16",  kSmash4UsaBaseLevel1, kSmash4UsaBaseLevel2Extra },
			{ kSmash4UsaV304RpxHash, "USA v304/1.1.7", kSmash4UsaV304Level1, kSmash4UsaV304Level2Extra },
		};

		std::vector<ResimSkipHookDesc> g_activeHooks;
		std::atomic<bool> g_skipDsp{ false };
		std::atomic<int> g_optLevel{ 0 };
		std::atomic<bool> g_bootToCssApplied{ false };
		std::atomic<bool> g_competitiveRulesApplied{ false };
		bool g_armed = false;

		int ParseRequestedLevel()
		{
			if (const auto cliLevel = LaunchSettings::GetResimOptLevel(); cliLevel.has_value())
			{
				if (*cliLevel <= 0)
					return 0;
				return (*cliLevel >= 2) ? 2 : 1;
			}
			const char* env = std::getenv("CEMU_SMASH4_RESIM_OPT");
			if (!env || !env[0])
				env = std::getenv("CEMU_ROLLBACK_GAME_OPT");
			if (!env || !env[0])
				return 1; // Default ON at Level 1 (0-byte pixel-exact) for verified titles
			const int v = std::atoi(env);
			if (v <= 0)
				return 0;
			return (v >= 2) ? 2 : 1;
		}
	}

	void OnRollbackArmed()
	{
		if (g_armed)
			return;
		g_armed = true;
		g_activeHooks.clear();
		g_skipDsp.store(false, std::memory_order_relaxed);
		g_optLevel.store(0, std::memory_order_relaxed);

		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();
		const int reqLevel = ParseRequestedLevel();
		if (reqLevel <= 0)
		{
			cemuLog_log(LogType::Force, "[RollbackGameOpt] Disabled by environment (titleId={:016x}, rpxHash={:08x})", titleId, rpxHash);
			return;
		}

		if (titleId == kSmash4UsaTitleId)
		{
			const Smash4Profile* matched = nullptr;
			for (const auto& prof : kSmash4UsaProfiles)
			{
				if (prof.rpxHash == rpxHash)
				{
					matched = &prof;
					break;
				}
			}
			if (!matched)
			{
				cemuLog_log(LogType::Force,
					"[RollbackGameOpt] Smash 4 detected (titleId={:016x}) with unmapped RPX hash {:08x}; skipping game-specific hooks",
					titleId, rpxHash);
				return;
			}
			for (const auto& h : matched->level1)
				g_activeHooks.push_back(h);
			if (reqLevel >= 2)
			{
				for (const auto& h : matched->level2Extra)
					g_activeHooks.push_back(h);
			}
			g_skipDsp.store(true, std::memory_order_release);
			g_optLevel.store(reqLevel, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Armed Smash 4 {} (rpxHash={:08x}) resim optimization level={} ({} leaf skip hooks, autoSkipDsp=1)",
				matched->versionLabel, rpxHash, reqLevel, g_activeHooks.size());
		}
	}

	bool ShouldSkipDspOnResim()
	{
		return g_skipDsp.load(std::memory_order_relaxed);
	}

	std::span<const ResimSkipHookDesc> GetActiveResimSkipHooks()
	{
		return g_activeHooks;
	}

	int GetActiveOptLevel()
	{
		return g_optLevel.load(std::memory_order_relaxed);
	}

	void ApplyBootPatches()
	{
		g_bootToCssApplied.store(false, std::memory_order_relaxed);
		g_competitiveRulesApplied.store(false, std::memory_order_relaxed);

		const bool wantCss = LaunchSettings::BootToCssEnabled();
		const bool wantCompRules = LaunchSettings::CompetitiveRulesEnabled();
		if (!wantCss && !wantCompRules)
			return;

		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();

		if (titleId == kSmash4UsaTitleId && rpxHash == kSmash4UsaV304RpxHash)
		{
			// Verify expected original PPC instructions in BootSequenceScene before patching:
			//   0x02028cb0: bl 0x02ffb58c (0x48fd28dd)
			//   0x02028cb4: bl 0x02ffd2fc (0x48fd4649)
			//   0x02028ccc: lis r4, 0x1000 (0x3c801000)
			//   0x02028cd4: addi r4, r4, 0x46ac (0x388446ac) ; "TitleSequenceScene"
			if (memory_readU32(0x02028cb0u) != 0x48fd28ddu ||
			    memory_readU32(0x02028cb4u) != 0x48fd4649u ||
			    (wantCss && (memory_readU32(0x02028cccu) != 0x3c801000u ||
			                 memory_readU32(0x02028cd4u) != 0x388446acu)))
			{
				cemuLog_log(LogType::Force, "[RollbackGameOpt] Smash 4 v304 boot-patch signature mismatch; skipping patch");
				return;
			}

			MEMPTR<void> caveMem = RPLLoader_AllocateCodeCaveMem(512, 64);
			if (!caveMem)
			{
				cemuLog_log(LogType::Force, "[RollbackGameOpt] Boot patch: RPLLoader_AllocateCodeCaveMem failed");
				return;
			}
			const uint32_t caveAddr = caveMem.GetMPTR();
			uint32_t pc = caveAddr;
			auto emit = [&pc](uint32_t insn) {
				memory_writeU32(pc, insn);
				pc += 4u;
			};
			auto emitLiR4 = [&emit](int16_t imm) {
				emit(0x38800000u | (static_cast<uint32_t>(static_cast<uint16_t>(imm))));
			};
			auto emitStbR4 = [&emit](uint16_t off) {
				emit(0x98830000u | off);
			};
			auto emitStwR4 = [&emit](uint16_t off) {
				emit(0x90830000u | off);
			};

			// Leaf PPC helper called with r3 = appState (0x10488240, returned by 0x02028cac: bl 0x0300174c).
			// Preserve original BootSequenceScene effect: *(u8*)(appState + 0x358) = 1.
			emitLiR4(1);
			emitStbR4(0x358u);

			if (wantCss)
			{
				emitLiR4(0);
				emitStbR4(0x009u); // MenuSequenceScene -> Normal Smash slot (0=Normal, 3=8P, 4=Special)
				emitLiR4(1);
				emitStwR4(0x068u); // SetGlobalGameMode(1) = Normal 4-Player Smash (49=Special, 50=8P)
			}

			if (wantCompRules)
			{
				// Standard competitive Smash 4 Wii U ruleset written into BOTH live appState (+0x00..+0x10)
				// AND appState's backup block (+0x4c..+0x5c) that 0x02ffc038 restores on every Smash entry:
				//   +0x00 / +0x4c ruleMode = 1 (Stock; 0=Time, 1=Stock, 2=Coin)
				//   +0x01 / +0x4d timeLimit (Time mode) = 6 min
				//   +0x02 / +0x4e stockCount = 2
				//   +0x03 / +0x4f customFighters = 0 (Off)
				//   +0x04 / +0x50 launchRate = 10 (1.0x)
				//   +0x05 / +0x51 stageChoice = 0 (Choice)
				//   +0x06 / +0x52 handicap = 0 (Off)
				//   +0x0a / +0x56 stockTimeLimit (More Rules -> Time Limit) = 6 min
				//   +0x0b / +0x57 teamAttack = 1 (On)
				//   +0x0c / +0x58 pause = 0 (Off)
				//   +0x0d / +0x59 scoreDisplay = 0 (Off)
				//   +0x0f / +0x5b damageDisplay = 1 (On)
				//   +0x10 / +0x5c sdPenalty = -1 (-1)
				//   +0xe4 itemFrequency = 0 (None / Off)
				//   +0xe8..+0xf3 itemSwitch[0..2] = 0 (all items disabled)
				// Also updates SaveData in-RAM item settings at *(u32*)0x1048ec4c (+12 freq, +13..+21 71-bit mask)
				// which 0x02ffc038 loads into appState+0xe4..+0xf3 when entering MeleeLocalSequenceScene.
				emitLiR4(1);
				emitStbR4(0x000u); emitStbR4(0x04cu); // Stock
				emitStbR4(0x00bu); emitStbR4(0x057u); // Team Attack = On
				emitStbR4(0x00fu); emitStbR4(0x05bu); // Damage Display = On
				emitLiR4(2);
				emitStbR4(0x002u); emitStbR4(0x04eu); // 2 Stock
				emitLiR4(6);
				emitStbR4(0x001u); emitStbR4(0x04du); // Time Limit (Time mode) = 6 min
				emitStbR4(0x00au); emitStbR4(0x056u); // Stock Time Limit = 6 min
				emitLiR4(10);
				emitStbR4(0x004u); emitStbR4(0x050u); // Launch Rate = 1.0x
				emitLiR4(-1);
				emitStbR4(0x010u); emitStbR4(0x05cu); // SD Penalty = -1
				emitLiR4(0);
				emitStbR4(0x003u); emitStbR4(0x04fu); // Custom Fighters = Off
				emitStbR4(0x005u); emitStbR4(0x051u); // Stage Choice = Choice
				emitStbR4(0x006u); emitStbR4(0x052u); // Handicap = Off
				emitStbR4(0x00cu); emitStbR4(0x058u); // Pause = Off
				emitStbR4(0x00du); emitStbR4(0x059u); // Score Display = Off
				emitStbR4(0x0e4u);                    // Item Frequency = None (Off)
				emitStwR4(0x0e8u);                    // Item switches word 0 = 0
				emitStwR4(0x0ecu);                    // Item switches word 1 = 0
				emitStwR4(0x0f0u);                    // Item switches word 2 = 0

				// In-RAM SaveData item block: r5 = *(u32*)0x1048ec4c (0x10490000 - 0x13b4)
				emit(0x3ca01049u);                    // lis   r5, 0x1049
				emit(0x80a5ec4cu);                    // lwz   r5, -0x13b4(r5)
				emit(0x2c050000u);                    // cmpwi r5, 0
				emit(0x4182002cu);                    // beq   +0x2c (skip 10 stb + blr target)
				for (uint16_t off = 12u; off <= 21u; ++off)
					emit(0x98850000u | off);          // stb   r4, off(r5) (r4 == 0)
			}

			emit(0x4e800020u); // blr

			// Patch BootSequenceScene: call cave, nop old second call
			const uint32_t blCave = 0x48000001u | (static_cast<uint32_t>(caveAddr - 0x02028cb0u) & 0x03fffffcu);
			memory_writeU32(0x02028cb0u, blCave);
			memory_writeU32(0x02028cb4u, 0x60000000u); // nop

			if (wantCss)
			{
				// Redirect "TitleSequenceScene" (0x100046ac) -> "MeleeLocalSequenceScene" (0x1010db80)
				memory_writeU32(0x02028cccu, 0x3c801011u); // lis  r4, 0x1011
				memory_writeU32(0x02028cd4u, 0x3884db80u); // addi r4, r4, -9344 -> 0x1010db80
				g_bootToCssApplied.store(true, std::memory_order_release);
			}
			if (wantCompRules)
				g_competitiveRulesApplied.store(true, std::memory_order_release);

			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Applied Smash 4 USA v304/1.1.7 boot patches (cave=0x{:08x}, bytes={}, bootToCss={}, competitiveRules={})",
				caveAddr, pc - caveAddr, wantCss ? 1 : 0, wantCompRules ? 1 : 0);
		}
		else
		{
			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Boot patches requested (bootToCss={}, competitiveRules={}) but no profile for titleId={:016x} rpxHash={:08x}",
				wantCss ? 1 : 0, wantCompRules ? 1 : 0, titleId, rpxHash);
		}
	}

	bool IsBootToCssApplied()
	{
		return g_bootToCssApplied.load(std::memory_order_relaxed);
	}

	bool IsCompetitiveRulesApplied()
	{
		return g_competitiveRulesApplied.load(std::memory_order_relaxed);
	}
}
