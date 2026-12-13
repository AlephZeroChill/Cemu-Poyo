#pragma once

#include "Cafe/Rollback/Rollback.h"
#include <cstdint>

namespace RollbackHarness
{
	// Start the BrawlOnline v1 JSON-over-TCP harness server if --harness-port / PPR_HARNESS_PORT is set.
	void Start();
	void Shutdown();
	bool IsRunning();

	// Called from Rollback::SampleLocalNetInput / TryGetRollbackInput / TryGetRollbackGCInput to apply
	// deterministic harness pad_set / pad_script overrides for port (0..3).
	bool TryGetInjectedPad(int32_t port, uint64_t frameIndex, Rollback::PadInput& out);
	bool TryGetInjectedGCPad(int32_t port, uint64_t frameIndex, GameCube::PadStatus& out);

	// Called from the presenter when a screenshot was requested via the harness `screenshot` command.
	void NotifyFramePresented();
}
