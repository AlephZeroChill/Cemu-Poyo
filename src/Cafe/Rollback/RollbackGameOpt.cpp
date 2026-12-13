#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/CafeSystem.h"
#include "Cemu/Logging/CemuLogging.h"

#include <atomic>
#include <cstdlib>
#include <vector>

namespace RollbackGameOpt
{
	namespace
	{
		// Super Smash Bros. for Wii U (USA base v16 / Rev 10, cross_f.rpx hash 0xdf40dcd0)
		constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144f00ULL;
		constexpr uint32_t kSmash4UsaBaseRpxHash = 0xdf40dcd0u;

		// Level 1: 100% 0-byte 1080p pixel-exact pure-render skips (verified over 1,200f / 113 rollbacks).
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel1[] = {
			// Core 0 & Core 1 SceneManager / RenderManager passes
			{ 0x030a9f90u, false, "core0_scene_render" },
			{ 0x030a95c8u, false, "RenderManager::renderMainCore1" },
			{ 0x03079290u, false, "SceneManager::prepareRender1" },
			{ 0x030792fcu, false, "SceneManager::prepareRender2" },
			{ 0x030a7588u, false, "endRenderWait_gx2Flush" },
			// Async NU::CommandManager & NU3G draw execution
			{ 0x0347fbf4u, false, "NU::CommandDrawModel::execute" },
			{ 0x0347ff50u, false, "NU::CommandDrawCustomDraw::execute" },
			{ 0x03447b8cu, false, "NU3G::drawSubmitA" },
			{ 0x03447f04u, false, "NU3G::drawSubmitB" },
			// MeleeScene::preUpdate pure-render / HUD-draw prep
			{ 0x022d3e60u, false, "MeleeScene::preUpdate1" },
			{ 0x02736c6cu, false, "MeleeScene::preUpdate2_submitA" },
			{ 0x02d8f460u, false, "MeleeScene::preUpdate2_submitB" },
			{ 0x0269be24u, false, "MeleeScene::preUpdate2_submitC" },
			{ 0x02e08070u, false, "MeleeScene::preUpdate2_uiA" },
			{ 0x02e080dcu, false, "MeleeScene::preUpdate2_uiB" },
			{ 0x02d3092cu, false, "BattleApp::preRenderUi" },
			{ 0x02b0fc18u, false, "EffectPreRenderPass1" },
		};

		// Level 2 (BrawlOnline ResimHide-style): adds BattleApp::updateGraphicsAndEffects, skipping
		// fighter cloth/visual model prep, stage background UV-scroll, and nw::eft particle draw during
		// intermediate resimulation frames while preserving 100% gameplay determinism.
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel2Extra[] = {
			{ 0x02d667e0u, false, "BattleApp::updateGraphicsAndEffects" },
		};

		std::vector<ResimSkipHookDesc> g_activeHooks;
		std::atomic<bool> g_skipDsp{ false };
		std::atomic<int> g_optLevel{ 0 };
		bool g_armed = false;

		int ParseRequestedLevel()
		{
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
			if (rpxHash != kSmash4UsaBaseRpxHash)
			{
				cemuLog_log(LogType::Force,
					"[RollbackGameOpt] Smash 4 detected (titleId={:016x}) with unmapped RPX hash {:08x} (expected {:08x}); skipping game-specific hooks",
					titleId, rpxHash, kSmash4UsaBaseRpxHash);
				return;
			}
			for (const auto& h : kSmash4UsaBaseLevel1)
				g_activeHooks.push_back(h);
			if (reqLevel >= 2)
			{
				for (const auto& h : kSmash4UsaBaseLevel2Extra)
					g_activeHooks.push_back(h);
			}
			g_skipDsp.store(true, std::memory_order_release);
			g_optLevel.store(reqLevel, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Armed Smash 4 USA (rpxHash={:08x}) resim optimization level={} ({} leaf skip hooks, autoSkipDsp=1)",
				rpxHash, reqLevel, g_activeHooks.size());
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
