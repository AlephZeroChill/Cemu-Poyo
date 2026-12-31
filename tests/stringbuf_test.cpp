// Standalone unit tests for StringBuf dynamic growth, NULL-safety, and shrink_to_fit.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include <fmt/format.h>

using uint8 = uint8_t;
using uint32 = uint32_t;
#define cemu_assert_debug(x) ((void)(x))

#include "util/helpers/StringBuf.h"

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

void TestDynamicGrowthAndFormatting()
{
	// Start very small (16 bytes) and grow repeatedly via add(const char*), add(string_view), and addFmt.
	StringBuf buf(16);
	CHECK(buf.isValid());
	CHECK(buf.getLen() == 0);
	CHECK(std::strcmp(buf.c_str(), "") == 0);

	// Null pointer and empty appends must be safe no-ops.
	buf.add(static_cast<const char*>(nullptr));
	buf.add("");
	buf.add(std::string_view{});
	CHECK(buf.getLen() == 0);

	// Grow beyond initial 16-byte capacity via C-string add.
	buf.add("0123456789abcdefghij");
	CHECK(buf.getLen() == 20);
	CHECK(std::strcmp(buf.c_str(), "0123456789abcdefghij") == 0);

	// Grow further via addFmt that exceeds remaining capacity.
	std::string expected = "0123456789abcdefghij";
	for (int i = 0; i < 64; ++i)
	{
		buf.addFmt(" [item={}:hex={:04x}]", i, i * 17);
		expected += fmt::format(" [item={}:hex={:04x}]", i, i * 17);
	}
	CHECK(buf.getLen() == expected.size());
	CHECK(std::string_view(buf.c_str(), buf.getLen()) == expected);

	// Grow via large string_view append (exceeds 256 KiB shader decompiler initial size).
	std::string chunk(300 * 1024, 'x');
	buf.add(std::string_view(chunk));
	expected += chunk;
	CHECK(buf.getLen() == expected.size());
	CHECK(std::string_view(buf.c_str(), buf.getLen()) == expected);

	// shrink_to_fit preserves exact contents and null terminator.
	buf.shrink_to_fit();
	CHECK(buf.getLen() == expected.size());
	CHECK(std::string_view(buf.c_str(), buf.getLen()) == expected);
	CHECK(buf.c_str()[buf.getLen()] == '\0');

	// reset clears length and null-terminates at index 0; subsequent growth still works.
	buf.reset();
	CHECK(buf.getLen() == 0);
	CHECK(std::strcmp(buf.c_str(), "") == 0);
	buf.addFmt("reused {}", 12345);
	CHECK(std::strcmp(buf.c_str(), "reused 12345") == 0);
}
} // namespace

int main()
{
	TestDynamicGrowthAndFormatting();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuStringBufTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuStringBufTest: PASS\n");
	return 0;
}
