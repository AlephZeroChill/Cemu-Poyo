// Standalone unit and exhaustive state-space test for Rollback::CanPruneGraveyardEntry().

#include "Cafe/Rollback/Rollback.h"

#include <cstdint>
#include <cstdio>
#include <limits>

namespace
{
int g_failures = 0;

void Check(bool cond, const char* expr, int line)
{
	if (!cond)
	{
		std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
		++g_failures;
	}
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

// Reference oracle for thread/alarm graveyard safety + liveness:
//   - An entry with lifetime [createEpoch, destroyEpoch] may be referenced by any snapshot
//     taken at epoch E where createEpoch < E <= destroyEpoch (snapshots increment epoch first,
//     so an object created at epoch C exists starting at snapshots taken at E > C, while an
//     object destroyed at epoch D existed in snapshots taken at E <= D).
//   - Live rollback history retains all snapshots with E >= oldestRetainedEpoch.
//   - An active BaseSnapshot (pinnedBaseEpoch != 0) retains a single snapshot at E = pinnedBaseEpoch.
bool ReferenceCanPrune(uint64_t createEpoch, uint64_t destroyEpoch, uint64_t oldestRetainedEpoch, uint64_t pinnedBaseEpoch)
{
	if (oldestRetainedEpoch == 0 || destroyEpoch >= oldestRetainedEpoch)
		return false;
	if (pinnedBaseEpoch != 0 && createEpoch < pinnedBaseEpoch && destroyEpoch >= pinnedBaseEpoch)
		return false;
	return true;
}

void TestTargetedCases()
{
	// Transient object created at/after BaseSnapshot (epoch 5) and destroyed before oldest history (10) -> PRUNE
	CHECK(Rollback::CanPruneGraveyardEntry(5, 6, 10, 5));
	// Object straddling BaseSnapshot (created at 4, destroyed at 6) -> RETAIN
	CHECK(!Rollback::CanPruneGraveyardEntry(4, 6, 10, 5));
	// Object destroyed on exact BaseSnapshot epoch (created at 4, destroyed at 5) -> RETAIN
	CHECK(!Rollback::CanPruneGraveyardEntry(4, 5, 10, 5));
	// Object already dead before BaseSnapshot (created at 3, destroyed at 4) -> PRUNE
	CHECK(Rollback::CanPruneGraveyardEntry(3, 4, 10, 5));
	// Object still reachable from live rollback history (destroy >= oldest) -> RETAIN
	CHECK(!Rollback::CanPruneGraveyardEntry(5, 10, 10, 5));
	CHECK(!Rollback::CanPruneGraveyardEntry(5, 11, 10, 5));
	// Disabled pruning when oldestRetainedEpoch == 0 -> RETAIN
	CHECK(!Rollback::CanPruneGraveyardEntry(1, 2, 0, 5));
	CHECK(!Rollback::CanPruneGraveyardEntry(1, 2, 0, 0));
	// Without active BaseSnapshot (pinnedBaseEpoch == 0) -> prune iff destroy < oldest
	CHECK(Rollback::CanPruneGraveyardEntry(4, 6, 10, 0));
	CHECK(!Rollback::CanPruneGraveyardEntry(4, 10, 10, 0));

	// High uint64_t values (verify zero arithmetic overflow)
	const uint64_t kMax = std::numeric_limits<uint64_t>::max();
	CHECK(Rollback::CanPruneGraveyardEntry(kMax - 2, kMax - 1, kMax, kMax - 2));
	CHECK(!Rollback::CanPruneGraveyardEntry(kMax - 3, kMax - 1, kMax, kMax - 2));
	CHECK(Rollback::CanPruneGraveyardEntry(kMax - 4, kMax - 3, kMax, kMax - 2));
}

void TestExhaustiveSmallDomain()
{
	uint64_t states = 0;
	uint64_t pruned = 0;
	uint64_t retained = 0;
	for (uint64_t create = 0; create <= 8; ++create)
	{
		for (uint64_t destroy = create; destroy <= 8; ++destroy)
		{
			for (uint64_t oldest = 0; oldest <= 8; ++oldest)
			{
				for (uint64_t pinned = 0; pinned <= 8; ++pinned)
				{
					const bool actual = Rollback::CanPruneGraveyardEntry(create, destroy, oldest, pinned);
					const bool expected = ReferenceCanPrune(create, destroy, oldest, pinned);
					CHECK(actual == expected);
					++states;
					if (actual)
						++pruned;
					else
						++retained;
				}
			}
		}
	}
	CHECK(states == 3645u);
	CHECK(pruned > 0 && retained > 0);
	std::printf("  [PASS] Exhaustive CanPruneGraveyardEntry check: %llu states (%llu pruned, %llu retained)\n",
		static_cast<unsigned long long>(states),
		static_cast<unsigned long long>(pruned),
		static_cast<unsigned long long>(retained));
}
} // namespace

int main()
{
	std::printf("=== CemuRollbackGraveyardPruneTest ===\n");
	TestTargetedCases();
	TestExhaustiveSmallDomain();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL GRAVEYARD PRUNE TESTS PASSED.\n");
	return 0;
}
