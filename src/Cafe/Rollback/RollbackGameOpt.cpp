#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/CafeSystem.h"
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
}
