// Standalone unit tests for Rollback::CollectCodeCaveSpans().

#include "Cafe/Rollback/RollbackCow.h"

#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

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

constexpr uint64_t kCaveBase = 0x01800000ULL;
constexpr uint64_t kCaveSize = 0x00400000ULL;
constexpr uint64_t kCaveEnd = kCaveBase + kCaveSize;

void TestEmptyAndOutOfRange()
{
	std::vector<Rollback::WritableSpan> spans;
	std::vector<std::pair<uint32_t, uint32_t>> excl;
	uint64_t totalBytes = 999;

	CHECK(Rollback::CollectCodeCaveSpans(kCaveBase, kCaveEnd, {}, excl, spans, &totalBytes) == 0);
	CHECK(spans.empty());
	CHECK(totalBytes == 0);

	const std::vector<Rollback::CodeCaveRegion> outside = {
		{0x017FF000ULL, 0x1000ULL},
		{kCaveEnd, 0x1000ULL},
		{kCaveBase + 0x2000ULL, 0ULL},
	};
	CHECK(Rollback::CollectCodeCaveSpans(kCaveBase, kCaveEnd, outside, excl, spans, &totalBytes) == 0);
	CHECK(spans.empty());
	CHECK(totalBytes == 0);
}

void TestPageRoundingMergeAndClamp()
{
	const std::vector<Rollback::CodeCaveRegion> regions = {
		{kCaveBase + 0x0120ULL, 0x0080ULL},            // rounds to [0x01800000, 0x01801000)
		{kCaveBase + 0x0F00ULL, 0x0200ULL},            // rounds to [0x01800000, 0x01802000) -> merges
		{kCaveBase + 0x2000ULL, 0x0010ULL},            // adjacent [0x01802000, 0x01803000) -> merges
		{kCaveBase + 0x8000ULL, 0x1500ULL},            // disjoint [0x01808000, 0x0180A000)
		{kCaveEnd - 0x0800ULL, 0x4000ULL},             // clamped to [kCaveEnd - 0x1000, kCaveEnd)
	};
	std::vector<Rollback::WritableSpan> spans;
	std::vector<std::pair<uint32_t, uint32_t>> excl;
	uint64_t totalBytes = 0;

	const size_t merged = Rollback::CollectCodeCaveSpans(kCaveBase, kCaveEnd, regions, excl, spans, &totalBytes);
	CHECK(merged == 3u);
	CHECK(spans.size() == 3u);
	CHECK(spans[0].base == 0x01800000u && spans[0].size == 0x3000u);
	CHECK(spans[1].base == 0x01808000u && spans[1].size == 0x2000u);
	CHECK(spans[2].base == static_cast<uint32_t>(kCaveEnd - 0x1000ULL) && spans[2].size == 0x1000u);
	CHECK(totalBytes == 0x6000ULL);
}

void TestExclusionSubtraction()
{
	const std::vector<Rollback::CodeCaveRegion> regions = {
		{kCaveBase + 0x10000ULL, 0x5000ULL}, // [0x01810000, 0x01815000)
		{kCaveBase + 0x20000ULL, 0x2000ULL}, // [0x01820000, 0x01822000) -> eclipsed
	};
	// Exclusions: left clip [0x0180F000, 0x01811000), interior hole [0x01812000, 0x01813000),
	// right clip [0x01814000, 0x01816000), full cover [0x01820000, 0x01823000).
	const std::vector<std::pair<uint32_t, uint32_t>> excl = {
		{0x0180F000u, 0x01811000u},
		{0x01812000u, 0x01813000u},
		{0x01814000u, 0x01816000u},
		{0x01820000u, 0x01823000u},
	};
	std::vector<Rollback::WritableSpan> spans;
	uint64_t totalBytes = 0;

	const size_t merged = Rollback::CollectCodeCaveSpans(kCaveBase, kCaveEnd, regions, excl, spans, &totalBytes);
	CHECK(merged == 2u);
	CHECK(spans.size() == 2u);
	CHECK(spans[0].base == 0x01811000u && spans[0].size == 0x1000u);
	CHECK(spans[1].base == 0x01813000u && spans[1].size == 0x1000u);
	CHECK(totalBytes == 0x2000ULL);
}
} // namespace

int main()
{
	std::printf("=== CemuRollbackCodeCaveSpansTest ===\n");
	TestEmptyAndOutOfRange();
	TestPageRoundingMergeAndClamp();
	TestExclusionSubtraction();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL CODECAVE SPAN TESTS PASSED.\n");
	return 0;
}
