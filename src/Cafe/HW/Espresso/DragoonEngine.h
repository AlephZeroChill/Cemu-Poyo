#pragma once

#include "poyo/engine.h"

#include <cstdint>
#include <memory>

// Runs guest code with Dragoon (https://github.com/AlephZeroChill/dragoon) behind Poyo's engine interface, so that the
// bridge, the HLE hooks, the fibers and rollback work the same with either.
namespace DragoonEngine
{
	// What Dragoon leaves to the emulator.
	struct Callbacks
	{
		// Reads the instruction at pc. False if nothing is mapped there. Called on any thread.
		bool (*fetch)(uint32_t pc, uint32_t& word) noexcept;
		// Runs the instruction at state.pc and moves on.
		void (*interpret)(poyo::State& state) noexcept;
		// What the quantization registers of the running guest thread are, for code that is compiled ahead of time.
		void (*quantization)(uint32_t gqr[8]) noexcept;
	};

	std::unique_ptr<poyo::Engine> Create(poyo::GuestMemory& memory, uint64_t codeBytes, uint32_t threads, const Callbacks& callbacks);

	// Logs what an engine from Create has done so far.
	void LogStats(const poyo::Engine& engine);

	// Optional hook invoked when gameplay starts (used for fight-only seen-mark recording).
	void OnFightStart(poyo::Engine& engine);
}
