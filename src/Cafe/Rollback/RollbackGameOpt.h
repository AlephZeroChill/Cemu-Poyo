#pragma once

#include <cstdint>
#include <span>

namespace RollbackGameOpt
{
	struct ResimSkipHookDesc
	{
		uint32_t pc;
		bool zeroR3;
		const char* label;
	};

	// Resolve active game-specific resim optimization profile for the loaded title + RPX hash.
	// Controlled by CEMU_ROLLBACK_GAME_OPT (or CEMU_SMASH4_RESIM_OPT):
	//   0 = disabled (general rollback only)
	//   1 = exact visuals (default ON for verified profiles; 0-byte 1080p pixel diff + auto SKIP_DSP)
	//   2 = aggressive BrawlOnline ResimHide-style (also skips decorative VFX/cloth/UV-scroll prep during resim)
	void OnRollbackArmed();

	// Whether the active profile recommends skipping Core 2 AX/DSP work during resimulation.
	bool ShouldSkipDspOnResim();

	// Guest PCs to skip with a zero-overhead Poyo leaf hook while Rollback::IsResimulating() is true.
	std::span<const ResimSkipHookDesc> GetActiveResimSkipHooks();

	// Active optimization level (0 = off, 1 = exact visuals, 2 = aggressive ResimHide).
	int GetActiveOptLevel();
}
