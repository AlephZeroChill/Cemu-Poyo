#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/LaunchSettings.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cafe/OS/libs/coreinit/coreinit_MEM.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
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

		// Default auto-SKIP_DSP policy on resimulation. Kept false by default so AX/DSP voice
		// cursors advance monotonically across rollback resimulation instead of pinning BGM/SFX
		// at the restored frame (replay loop); CEMU_ROLLBACK_SKIP_DSP=1 remains opt-in.
		constexpr bool kDefaultAutoSkipDspOnResim = false;

		// ---- USA Base v16 (cross_f.rpx hash 0xdf40dcd0) ----
		// NOTE: 0x030792FC (SceneManager::prepareRender2) is intentionally EXCLUDED to prevent
		// deferred scene-object queue use-after-free across multi-frame rollback bursts.
		// NOTE: USA base v16 entries currently leave sig4 all-zero (passthrough).
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel1[] = {
			{ 0x030a9f90u, false, "core0_scene_render" },
			{ 0x030a95c8u, false, "RenderManager::renderMainCore1" },
			{ 0x03079290u, false, "SceneManager::prepareRender1" },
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
		};
		constexpr ResimSkipHookDesc kSmash4UsaBaseLevel2Extra[] = {
			{ 0x02b0fc18u, false, "EffectPreRenderPass1" },
			{ 0x02d667e0u, false, "BattleApp::updateGraphicsAndEffects" },
		};

		// ---- USA Update v304 / v1.1.7 (cross_f.rpx hash 0xc80dd694) ----
		// NOTE: 0x028FA184 (BattleUiManager::update) is intentionally EXCLUDED because it updates
		// Banner::syncLayoutActiveFlag (bannerLayout+0x2B), which MeleeRule::SuddenDeathCheck polls
		// via BattleUiManager::getActiveBannerId() across TIME! -> Sudden Death transitions.
		// NOTE: 0x033027B4 (SceneManager::prepareRender2) is intentionally EXCLUDED because it calls
		// 0x03338554 -> 0x03340B7C to drain and free (0x03341674) the per-frame 20-byte std::list of
		// deferred scene-object registration/update/removal ops. Skipping it across multi-frame rollback
		// resimulation bursts leaves freed objects queued, causing a use-after-free 0xC0000005 crash
		// dereferencing vtable+0x9c in 0x0372FAAC on the next rendered frame.
		constexpr ResimSkipHookDesc kSmash4UsaV304Level1[] = {
			{ 0x03333a48u, false, "core0_scene_render",                 { 0x9421ffb0u, 0xbee1000cu, 0xdbc10030u, 0x13def4a0u } },
			{ 0x03333060u, false, "RenderManager::renderMainCore1",     { 0x7c2b0b78u, 0x9421fef0u, 0xbeabffd4u, 0x7c0802a6u } },
			{ 0x03302748u, false, "SceneManager::prepareRender1",       { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
			{ 0x0333100cu, false, "endRenderWait_gx2Flush",             { 0x7c0802a6u, 0x9421ffe0u, 0x93c10018u, 0x93e1001cu } },
			{ 0x037173ecu, false, "NU::CommandDrawModel::execute",      { 0x9421ffe0u, 0xbf410008u, 0x7c0802a6u, 0x7c7c1b78u } },
			{ 0x03717748u, false, "NU::CommandDrawCustomDraw::execute", { 0x9421ffe0u, 0x7c0802a6u, 0xbf61000cu, 0x7c7e1b78u } },
			{ 0x036decc4u, false, "NU3G::drawSubmitA",                  { 0x9421ffd0u, 0xbf410018u, 0x7c0802a6u, 0x7c7c1b78u } },
			{ 0x036df03cu, false, "NU3G::drawSubmitB",                  { 0x9421ffd0u, 0xbf41001cu, 0x7c0802a6u, 0x7c9f2378u } },
			{ 0x023a7fe0u, false, "MeleeScene::preUpdate1",             { 0x9421ffe0u, 0xbf61000cu, 0x7c0802a6u, 0x90010024u } },
			{ 0x02919e48u, false, "MeleeScene::preUpdate2_submitA",     { 0x7c0802a6u, 0x9421ffe8u, 0x93810008u, 0x93a1000cu } },
			{ 0x03023dc8u, false, "MeleeScene::preUpdate2_submitB",     { 0x7c0802a6u, 0x9421ffd0u, 0xdbe10020u, 0x13fffca0u } },
			{ 0x0287e96cu, false, "MeleeScene::preUpdate2_submitC",     { 0x9421ff80u, 0x93e1002cu, 0x7c0802a6u, 0xdb810040u } },
			{ 0x0309bef4u, false, "MeleeScene::preUpdate2_uiA",         { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x90010014u } },
			{ 0x0309bf60u, false, "MeleeScene::preUpdate2_uiB",         { 0x7c0802a6u, 0x90010004u, 0x9421fff8u, 0x81830000u } },
			{ 0x02fbd46cu, false, "BattleApp::preRenderUi",             { 0x7c0802a6u, 0x9421ffd8u, 0x93c10020u, 0x93a1001cu } },
			{ 0x02bf3c68u, false, "BattleObjectManager::updateVisuals", { 0x7c0802a6u, 0x9421fff0u, 0x93c10008u, 0x93e1000cu } },
			{ 0x02fca150u, false, "BattleApp::updateVisualList",        { 0x9421ffd0u, 0xbf210014u, 0x7c0802a6u, 0x90010034u } },
			{ 0x033fbe6cu, false, "BattleApp::runRenderCallbacks",      { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
		};
		constexpr ResimSkipHookDesc kSmash4UsaV304Level2Extra[] = {
			{ 0x02d88b28u, false, "EffectPreRenderPass1",                { 0x3d801035u, 0x8c0c256au, 0x2c000000u, 0x4c820020u } },
			{ 0x02ff53fcu, false, "BattleApp::updateGraphicsAndEffects", { 0x7c0802a6u, 0x9421ffe8u, 0x93e10014u, 0x93a1000cu } },
		};

		bool VerifyGuestSig4(uint32_t pc, const std::array<uint32_t, 4>& sig4) noexcept
		{
			if (sig4[0] == 0u && sig4[1] == 0u && sig4[2] == 0u && sig4[3] == 0u)
				return true;
			if (!memory_isAddressRangeAccessible(pc, 16u))
				return false;
			for (uint32_t i = 0u; i < 4u; ++i)
			{
				if (memory_readU32(pc + i * 4u) != sig4[i])
					return false;
			}
			return true;
		}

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
			size_t skippedModHooks = 0u;
			for (const auto& h : matched->level1)
			{
				if (VerifyGuestSig4(h.pc, h.sig4))
					g_activeHooks.push_back(h);
				else
				{
					++skippedModHooks;
					cemuLog_log(LogType::Force, "[RollbackGameOpt] Skipping mod-patched Level 1 VA 0x{:08x} ({})", h.pc, h.label);
				}
			}
			if (reqLevel >= 2)
			{
				for (const auto& h : matched->level2Extra)
				{
					if (VerifyGuestSig4(h.pc, h.sig4))
						g_activeHooks.push_back(h);
					else
					{
						++skippedModHooks;
						cemuLog_log(LogType::Force, "[RollbackGameOpt] Skipping mod-patched Level 2 VA 0x{:08x} ({})", h.pc, h.label);
					}
				}
			}
			g_skipDsp.store(kDefaultAutoSkipDspOnResim, std::memory_order_release);
			g_optLevel.store(reqLevel, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Armed Smash 4 {} (rpxHash={:08x}) resim optimization level={} ({} leaf skip hooks, {} mod-skipped, autoSkipDsp={})",
				matched->versionLabel, rpxHash, reqLevel, g_activeHooks.size(), skippedModHooks, kDefaultAutoSkipDspOnResim ? 1 : 0);
		}
	}

	bool ShouldSkipDspOnResim()
	{
		return g_skipDsp.load(std::memory_order_relaxed);
	}

	bool ShouldAutoEnableParallelCore2()
	{
		if (ParseRequestedLevel() <= 0)
			return false;
		if (LaunchSettings::GetMachineSessionJson().has_value())
			return false;
		if (const char* v = std::getenv("CEMU_SMASH4_GP_ROLLBACK"); v && v[0] == '0')
			return false;
		if (const char* v = std::getenv("CEMU_SMASH4_GP_TEST"); v && v[0] && v[0] != '0')
			return false;
		if (const char* v = std::getenv("CEMU_ROLLBACK_SKIP_DSP"); v && v[0] == '0')
			return false;
		if (const char* v = std::getenv("CEMU_ROLLBACK_FORCE_FULL_CHECKSUM"); v && v[0] && v[0] != '0')
			return false;
		if (const char* v = std::getenv("CEMU_ROLLBACK_FUZZ_VERIFY"); v && v[0] && v[0] != '0')
			return false;
		if (std::thread::hardware_concurrency() < 4)
			return false;
		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();
		if (titleId != kSmash4UsaTitleId)
			return false;
		for (const auto& prof : kSmash4UsaProfiles)
		{
			if (prof.rpxHash == rpxHash)
				return true;
		}
		return false;
	}

	bool IsParallelCore2AudioThread(uint32_t entryPc, const char* threadName)
	{
		if (CafeSystem::GetForegroundTitleId() != kSmash4UsaTitleId)
			return false;
		if (CafeSystem::GetRPXHashUpdated() == kSmash4UsaV304RpxHash && entryPc == 0x03699bdcu)
			return true;
		if (threadName && std::strcmp(threadName, "nus::DeviceUpdateThread") == 0)
			return true;
		return false;
	}

	std::span<const ResimSkipHookDesc> GetActiveResimSkipHooks()
	{
		return g_activeHooks;
	}

	int GetActiveOptLevel()
	{
		return g_optLevel.load(std::memory_order_relaxed);
	}

	// Smash 4 low-latency main loop. Stock main loop iteration:
	//   wait(render done) + endRender(swap req) -> prepare(S[j-1]) -> signal render -> update j (pad read + sim)
	// so a simulated state is drawn one iteration later and swapped two iterations later.
	// Patched (gated to active matches via BattleApp::update):
	//   prepare(S[j-1]) -> signal render -> wait(render done) + endRender + submit -> GX2WaitForVsync -> update j
	// i.e. each state is drawn and swapped right after it is simulated, and the frame is paced right before the pad read.
	// Enabled by default when earlySwap is active; override via CEMU_SMASH_LOOPTOP=0 (off), 1 (loop-top), 2 (reorder only).
	static void ApplySmash4LoopTopPatch()
	{
		GX2::SetLoopTopPacing(MPTR_NULL);
		int mode = GX2::EarlySwapEnabled() ? 1 : 0;
		if (const char* env = std::getenv("CEMU_SMASH_LOOPTOP"); env && env[0])
		{
			if (env[0] == '0')
				mode = 0;
			else if (env[0] == '1')
				mode = 1;
			else if (env[0] == '2')
				mode = 2;
		}
		if (mode == 0)
			return;
		const bool pacedHere = (mode == 1); // 2 = reorder only, keep the game's own (early swap) vsync pacing
		if (CafeSystem::GetForegroundTitleId() != kSmash4UsaTitleId || CafeSystem::GetRPXHashUpdated() != kSmash4UsaV304RpxHash)
			return;
		constexpr uint32_t kSignalSite = 0x033fa7bcu;    // main loop: bl 0x03302e88 (signal render)
		constexpr uint32_t kWaitEndRender = 0x033026e0u; // wait(render done) + endRender; the only main-side consumer of the render-done event
		constexpr uint32_t kSubmitFrame = 0x03302840u;   // hands the ended frame to NU::CommandManager; always called right after kWaitEndRender
		constexpr uint32_t kSignalRender = 0x03302e88u;
		constexpr uint32_t kSceneMgrInstance = 0x03302104u;
		// BattleApp::update (runs on every live match simulation frame, never during loading/menus, and never skipped
		// by Level-1/Level-2 resim hooks like 0x02ff53fc which bypass BattleUiManager::update).
		constexpr uint32_t kBattleAppUpdate = 0x02ff4df8u;
		auto blTo = [](uint32_t from, uint32_t to) { return 0x48000001u | ((to - from) & 0x03fffffcu); };
		auto bTo = [](uint32_t from, uint32_t to) { return 0x48000000u | ((to - from) & 0x03fffffcu); };
		if (memory_readU32(kSignalSite) != blTo(kSignalSite, kSignalRender) || memory_readU32(kWaitEndRender) != 0x7c0802a6u || memory_readU32(kWaitEndRender + 4) != 0x90010004u ||
			memory_readU32(kSubmitFrame) != 0x3c601042u || memory_readU32(kSubmitFrame + 4) != 0x80633dccu ||
			memory_readU32(kBattleAppUpdate) != 0x9421ffc8u || memory_readU32(kBattleAppUpdate + 4) != 0xbea1000cu)
		{
			cemuLog_log(LogType::Force, "[Smash4LoopTop] signature mismatch; not applied");
			return;
		}
		const uint32_t gx2Handle = RPLLoader_GetHandleByModuleName("gx2");
		const uint32_t gx2WaitForVsync = gx2Handle != RPL_INVALID_HANDLE ? RPLLoader_FindModuleOrHLEExport(gx2Handle, false, "GX2WaitForVsync") : 0;
		if (gx2Handle == RPL_INVALID_HANDLE || gx2WaitForVsync == 0)
		{
			cemuLog_log(LogType::Force, "[Smash4LoopTop] GX2WaitForVsync export not found; not applied");
			return;
		}
		MEMPTR<void> caveMem = RPLLoader_AllocateCodeCaveMem(64, 512);
		// the state words live in regular guest memory (the code cave is not part of rollback snapshots)
		const MPTR state = coreinit_allocFromSysArea(16, 16);
		if (!caveMem || state == MPTR_NULL)
			return;
		const uint32_t base = state;
		const uint32_t done = base;      // 1 = the render was already waited for + endRender'ed early by the main loop
		const uint32_t token = base + 4; // bumped right before the main loop requests a swap: lets that swap skip its vsync wait
		const uint32_t inMelee = base + 8; // set whenever a MeleeScene frame update ran; the reorder is only used in a match
		memory_writeU32(done, 0);
		memory_writeU32(token, 0);
		memory_writeU32(inMelee, 0);
		uint32_t pc = caveMem.GetMPTR();
		auto emit = [&pc](uint32_t insn) { memory_writeU32(pc, insn); pc += 4; };
		// the cave can be >32MB away from the game code, so use absolute calls through ctr
		auto emitLoadCtr = [&emit](uint32_t target) {
			emit(0x3d800000u | (target >> 16));     // lis   r12, target@h
			emit(0x618c0000u | (target & 0xffff));  // ori   r12, r12, target@l
			emit(0x7d8903a6u);                      // mtctr r12
		};
		auto emitCall = [&](uint32_t target) { emitLoadCtr(target); emit(0x4e800421u); }; // bctrl
		auto emitJump = [&](uint32_t target) { emitLoadCtr(target); emit(0x4e800420u); }; // bctr
		const uint16_t ha = (uint16_t)((done + 0x8000) >> 16);
		const uint16_t doneLo = (uint16_t)(done & 0xffff);
		const uint16_t tokenLo = (uint16_t)(token & 0xffff);
		const uint16_t meleeLo = (uint16_t)(inMelee & 0xffff);
		// caveMelee: new entry of BattleApp::update. Marks inMelee = 1 when the match is actively running
		// (BattleApp+4 != 0 && BattleApp+5 == 0, matching BattleUiManager::update's active-match gate).
		const uint32_t caveMelee = pc;
		emit(0x89630004u);                   // lbz   r11, 4(r3)
		emit(0x2c0b0000u);                   // cmpwi r11, 0
		emit(0x4182001cu);                   // beq   displaced (+7 instructions)
		emit(0x89630005u);                   // lbz   r11, 5(r3)
		emit(0x2c0b0000u);                   // cmpwi r11, 0
		emit(0x40820010u);                   // bne   displaced (+4 instructions)
		emit(0x3d600000u | ha);              // lis   r11, inMelee@ha
		emit(0x39800001u);                   // li    r12, 1
		emit(0x918b0000u | meleeLo);         // stw   r12, inMelee@l(r11)
		emit(0x9421ffc8u);                   // displaced: stwu r1, -56(r1)
		emitJump(kBattleAppUpdate + 4);
		// caveEntry: new entry of waitEndRender. If the main loop already did it (and the submit) for the outstanding render, skip it
		const uint32_t caveEntry = pc;
		emit(0x3d600000u | ha);              // lis   r11, done@ha
		emit(0x818b0000u | doneLo);          // lwz   r12, done@l(r11)
		emit(0x2c0c0000u);                   // cmpwi r12, 0
		emit(0x4c820020u);                   // bnelr
		const uint32_t caveReal = pc;        // real: original waitEndRender
		emit(0x7c0802a6u);                   // mflr  r0 (displaced instruction)
		emitJump(kWaitEndRender + 4);
		// caveSubmitEntry: new entry of submitFrame (follows every waitEndRender call). Skip + clear done the same way
		const uint32_t caveSubmitEntry = pc;
		emit(0x3d600000u | ha);              // lis   r11, done@ha
		emit(0x818b0000u | doneLo);          // lwz   r12, done@l(r11)
		emit(0x2c0c0000u);                   // cmpwi r12, 0
		emit(0x41820010u);                   // beq   real (+4 instructions)
		emit(0x39800000u);                   // li    r12, 0
		emit(0x918b0000u | doneLo);          // stw   r12, done@l(r11)
		emit(0x4e800020u);                   // blr
		const uint32_t caveSubmitReal = pc;
		emit(0x3c601042u);                   // lis   r3, 0x1042 (displaced instruction)
		emitJump(kSubmitFrame + 4);
		// caveSignal: replaces the main loop's signal-render call
		const uint32_t caveSignal = pc;
		// not in a match (no MeleeScene update since the last frame): behave like the original code
		emit(0x3d600000u | ha);              // lis   r11, inMelee@ha
		emit(0x818b0000u | meleeLo);         // lwz   r12, inMelee@l(r11)
		emit(0x2c0c0000u);                   // cmpwi r12, 0
		emit(0x40820014u);                   // bne   reorder (+5 instructions)
		emitJump(kSignalRender);
		emit(0x39800000u);                   // reorder: li r12, 0
		emit(0x918b0000u | meleeLo);         // stw   r12, inMelee@l(r11)
		emit(0x7c0802a6u);                   // mflr  r0
		emit(0x90010004u);                   // stw   r0, 4(r1)
		emit(0x9421fff0u);                   // stwu  r1, -16(r1)
		emitCall(kSignalRender);             // signal render thread (r3 = SceneManager)
		if (pacedHere)
		{
			emit(0x3d600000u | ha);          // lis   r11, token@ha
			emit(0x818b0000u | tokenLo);     // lwz   r12, token@l(r11)
			emit(0x398c0001u);               // addi  r12, r12, 1
			emit(0x918b0000u | tokenLo);     // stw   r12, token@l(r11)
		}
		emitCall(kSceneMgrInstance);         // r3 = SceneManager
		emitCall(caveReal);                  // wait for the draw, endRender
		emit(0x38800000u);                   // li    r4, 0
		emit(0x38a00000u);                   // li    r5, 0
		emitCall(caveSubmitReal);            // hand it to CommandManager (-> swap)
		emit(0x3d600000u | ha);              // lis   r11, done@ha
		emit(0x39800001u);                   // li    r12, 1
		emit(0x918b0000u | doneLo);          // stw   r12, done@l(r11)
		if (pacedHere)
			emitCall(gx2WaitForVsync);  // pace here, right before the pad read
		emit(0x80010014u);                   // lwz   r0, 20(r1)
		emit(0x7c0803a6u);                   // mtlr  r0
		emit(0x38210010u);                   // addi  r1, r1, 16
		emit(0x4e800020u);                   // blr
		auto inBranchRange = [](uint32_t from, uint32_t to) {
			const int64_t diff = (int64_t)to - (int64_t)from;
			return diff >= -0x2000000 && diff < 0x2000000;
		};
		if (!inBranchRange(kSignalSite, caveSignal) || !inBranchRange(kWaitEndRender, caveEntry) ||
			!inBranchRange(kSubmitFrame, caveSubmitEntry) || !inBranchRange(kBattleAppUpdate, caveMelee))
		{
			cemuLog_log(LogType::Force, "[Smash4LoopTop] code cave out of branch range; not applied");
			return;
		}
		memory_writeU32(kWaitEndRender, bTo(kWaitEndRender, caveEntry));
		memory_writeU32(kSubmitFrame, bTo(kSubmitFrame, caveSubmitEntry));
		memory_writeU32(kSignalSite, blTo(kSignalSite, caveSignal));
		memory_writeU32(kBattleAppUpdate, bTo(kBattleAppUpdate, caveMelee));
		if (pacedHere)
			GX2::SetLoopTopPacing(token);
		cemuLog_log(LogType::Force, "[Smash4LoopTop] applied (cave=0x{:08x}, state=0x{:08x}, mode={})", caveMem.GetMPTR(), base, pacedHere ? "loop-top pacing" : "reorder only");
	}

	namespace
	{
		// Verified NU::Graphics::flushQueues -> NU::GPUStreamOutSkinningManager::DrainBeginStreamOut
		// patch descriptors. Level-1 resim skip omits core0_scene_render (0x03333A48 / 0x030A9F90),
		// which was the sole caller of DrainBeginStreamOut, while submitFrame still calls flushQueues
		// and flips CommandManager+0x24's double-buffered bump arena. Draining GPUStreamOutSkinningManager
		// inside flushQueues before CommandManager::+0x7C eliminates dangling head_cmd arena UAF
		// (LR=0x0373141C in NU::CommandBeginGPUSkinningStreamOut::execute) with 0-byte visual diff.
		struct Smash4GpuStreamOutDrainProfile
		{
			uint32_t rpxHash;
			const char* versionLabel;
			uint32_t sig4Addr;
			uint32_t patchSite;
			uint32_t origCallee;
			uint32_t drainFn;
			std::array<uint32_t, 4> patchSig4;
			std::array<uint32_t, 4> drainSig4;
		};

		constexpr std::array<Smash4GpuStreamOutDrainProfile, 2> kSmash4GpuStreamOutDrainProfiles = {{
			{
				kSmash4UsaV304RpxHash,
				"USA v304/1.1.7",
				0x0371F14Cu,
				0x0371F150u,
				0x036E7BE4u,
				0x036E981Cu,
				{ 0x807f00b4u, 0x4bfc8a95u, 0x80ff00b4u, 0x80670010u },
				{ 0x7c0802a6u, 0x9421ffe8u, 0x93c10010u, 0x7c7e1b78u },
			},
			{
				kSmash4UsaBaseRpxHash,
				"USA base v16",
				0x03487954u,
				0x03487958u,
				0x03450AACu,
				0x034526E4u,
				{ 0x807f00b4u, 0x4bfc9155u, 0x80ff00b4u, 0x80670010u },
				{ 0x7c0802a6u, 0x9421ffe8u, 0x93c10010u, 0x7c7e1b78u },
			},
		}};

		constexpr const Smash4GpuStreamOutDrainProfile* ResolveSmash4GpuStreamOutDrainProfile(
			uint64_t titleId, uint32_t rpxHash) noexcept
		{
			if (titleId != kSmash4UsaTitleId)
				return nullptr;
			for (const auto& prof : kSmash4GpuStreamOutDrainProfiles)
			{
				if (prof.rpxHash == rpxHash)
					return &prof;
			}
			return nullptr;
		}

		constexpr bool IsPpcBranchInRange(uint32_t from, uint32_t to) noexcept
		{
			const int64_t diff = static_cast<int64_t>(to) - static_cast<int64_t>(from);
			return ((diff & 3LL) == 0LL) && diff >= -0x2000000LL && diff < 0x2000000LL;
		}

		constexpr uint32_t EncodePpcBl(uint32_t from, uint32_t to) noexcept
		{
			return 0x48000001u | (static_cast<uint32_t>(to - from) & 0x03fffffcu);
		}

		// Builds the 25-instruction PowerPC Wii U EABI code cave for NU::Graphics::flushQueues:
		//   1. Allocates 16-byte stack frame (no red-zone writes below r1) and saves LR at 0x14(r1).
		//   2. Calls original ShaderParameterBuffer flush (r3 = *(r31 + 0xB4), return value unused).
		//   3. Loads r3 = *(r31 + 0x158) (SkinningManagerContainer*), invokes vtable[+0x24](r3, 2)
		//      (GetSkinningManager(2)), and if non-null invokes DrainBeginStreamOut(r3).
		//   4. Restores LR and stack pointer and returns via blr.
		constexpr std::array<uint32_t, 25> BuildSmash4GpuStreamOutDrainCave(
			uint32_t origCallee, uint32_t drainFn) noexcept
		{
			return {
				0x7c0802a6u,                                             // [0]  mflr  r0
				0x9421fff0u,                                             // [1]  stwu  r1, -0x10(r1)
				0x90010014u,                                             // [2]  stw   r0, 0x14(r1)
				0x3d800000u | ((origCallee >> 16u) & 0xffffu),           // [3]  lis   r12, origCallee@h
				0x618c0000u | (origCallee & 0xffffu),                    // [4]  ori   r12, r12, origCallee@l
				0x7d8903a6u,                                             // [5]  mtctr r12
				0x4e800421u,                                             // [6]  bctrl
				0x807f0158u,                                             // [7]  lwz   r3, 0x158(r31)
				0x2c030000u,                                             // [8]  cmpwi r3, 0
				0x41820030u,                                             // [9]  beq   epilogue (+12 insns -> [21])
				0x81830000u,                                             // [10] lwz   r12, 0x0(r3)
				0x818c0024u,                                             // [11] lwz   r12, 0x24(r12)
				0x7d8903a6u,                                             // [12] mtctr r12
				0x38800002u,                                             // [13] li    r4, 2
				0x4e800421u,                                             // [14] bctrl
				0x2c030000u,                                             // [15] cmpwi r3, 0
				0x41820014u,                                             // [16] beq   epilogue (+5 insns -> [21])
				0x3d800000u | ((drainFn >> 16u) & 0xffffu),              // [17] lis   r12, drainFn@h
				0x618c0000u | (drainFn & 0xffffu),                       // [18] ori   r12, r12, drainFn@l
				0x7d8903a6u,                                             // [19] mtctr r12
				0x4e800421u,                                             // [20] bctrl
				0x80010014u,                                             // [21] lwz   r0, 0x14(r1)  ; epilogue
				0x7c0803a6u,                                             // [22] mtlr  r0
				0x38210010u,                                             // [23] addi  r1, r1, 0x10
				0x4e800020u,                                             // [24] blr
			};
		}

		bool VerifyDrainSig4(uint32_t addr, const std::array<uint32_t, 4>& sig4) noexcept
		{
			if (!memory_isAddressRangeAccessible(addr, 16u))
				return false;
			for (uint32_t i = 0u; i < 4u; ++i)
			{
				if (memory_readU32(addr + i * 4u) != sig4[i])
					return false;
			}
			return true;
		}

		void ApplySmash4GpuStreamOutDrainPatch()
		{
			const uint64_t titleId = CafeSystem::GetForegroundTitleId();
			const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();
			const Smash4GpuStreamOutDrainProfile* prof = ResolveSmash4GpuStreamOutDrainProfile(titleId, rpxHash);
			if (!prof)
				return;

			if (!VerifyDrainSig4(prof->sig4Addr, prof->patchSig4) || !VerifyDrainSig4(prof->drainFn, prof->drainSig4))
			{
				cemuLog_log(LogType::Force, "[RollbackGameOpt] Smash 4 {} GPUStreamOut drain sig4 mismatch; not applied", prof->versionLabel);
				return;
			}

			MEMPTR<void> caveMem = RPLLoader_AllocateCodeCaveMem(64, 128);
			if (!caveMem)
			{
				cemuLog_log(LogType::Force, "[RollbackGameOpt] Smash 4 {} GPUStreamOut drain code cave alloc failed", prof->versionLabel);
				return;
			}
			const uint32_t caveAddr = caveMem.GetMPTR();
			const auto cave = BuildSmash4GpuStreamOutDrainCave(prof->origCallee, prof->drainFn);
			if (caveAddr == 0u || !IsPpcBranchInRange(prof->patchSite, caveAddr) ||
			    !memory_isAddressRangeAccessible(caveAddr, static_cast<uint32_t>(cave.size() * 4u)) ||
			    !memory_isAddressRangeAccessible(prof->patchSite, 4u))
			{
				RPLLoader_ReleaseCodeCaveMem(caveMem);
				cemuLog_log(LogType::Force,
					"[RollbackGameOpt] Smash 4 {} GPUStreamOut drain install failed (cave=0x{:08x}, site=0x{:08x})",
					prof->versionLabel, caveAddr, prof->patchSite);
				return;
			}
			for (uint32_t i = 0u; i < static_cast<uint32_t>(cave.size()); ++i)
				memory_writeU32(caveAddr + i * 4u, cave[i]);
			memory_writeU32(prof->patchSite, EncodePpcBl(prof->patchSite, caveAddr));
			cemuLog_log(LogType::Force,
				"[RollbackGameOpt] Applied Smash 4 {} GPUStreamOut drain cave (cave=0x{:08x}, site=0x{:08x}, drain=0x{:08x})",
				prof->versionLabel, caveAddr, prof->patchSite, prof->drainFn);
		}
	}

	void ApplyBootPatches()
	{
		ApplySmash4LoopTopPatch();
		ApplySmash4GpuStreamOutDrainPatch();
		OnlinePlugin::OnTitleLoaded();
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
