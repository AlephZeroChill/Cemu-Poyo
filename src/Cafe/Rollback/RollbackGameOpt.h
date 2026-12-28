#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace RollbackGameOpt
{
	struct ResimSkipHookDesc
	{
		uint32_t pc;
		bool zeroR3;
		const char* label;
		std::array<uint32_t, 4> sig4{ 0u, 0u, 0u, 0u };
	};

	// Resolve active game-specific resim optimization profile for the loaded title + RPX hash.
	// Controlled by CEMU_ROLLBACK_GAME_OPT (or CEMU_SMASH4_RESIM_OPT):
	//   0 = disabled (general rollback only)
	//   1 = exact visuals (default ON for verified profiles; 0-byte 1080p pixel diff, autoSkipDsp=0)
	//   2 = aggressive BrawlOnline ResimHide-style (also skips decorative VFX/cloth/UV-scroll prep during resim)
	void OnRollbackArmed();

	// Whether the active profile recommends skipping Core 2 AX/DSP work during resimulation.
	bool ShouldSkipDspOnResim();

	// Whether the active profile can safely auto-enable parallel Core 2 execution alongside
	// Cores 0+1 (e.g. Smash 4 with CEMU_ROLLBACK_GAME_OPT >= 1 and no full-RAM checksum mode).
	bool ShouldAutoEnableParallelCore2();

	// Whether a Core-2-exclusive guest thread is a verified audio-only worker eligible to run
	// on the parallel Core 2 host thread (keeps ResourceSystem, MultitaskEngine, render_parallel,
	// etc. deterministic on the main scheduler thread).
	bool IsParallelCore2AudioThread(uint32_t entryPc, const char* threadName);

	// Guest PCs to skip with a zero-overhead Poyo leaf hook while Rollback::IsResimulating() is true.
	std::span<const ResimSkipHookDesc> GetActiveResimSkipHooks();

	// Active optimization level (0 = off, 1 = exact visuals, 2 = aggressive ResimHide).
	int GetActiveOptLevel();

	// Apply optional Gecko-style RPX boot patches (e.g. --boot-to-css / --competitive-rules for Smash 4 v1.1.7).
	// Must be called after RPLLoader_Link() and before Poyo/recompiler compile guest code.
	void ApplyBootPatches();
	bool IsBootToCssApplied();
	bool IsCompetitiveRulesApplied();
}
