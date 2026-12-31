// Standalone unit tests for Windows EcoQoS clearing and non-throwing app.xml parsing.

#include "Cafe/TitleList/AppXmlParsePolicy.h"
#include "util/helpers/WindowsPowerThrottling.h"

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

void TestEcoQosParamsAndApply()
{
	constexpr auto params = WindowsPowerThrottling::BuildDisableEcoQosParams();
	static_assert(params.version == 1u);
	static_assert(params.controlMask == 1u);
	static_assert(params.stateMask == 0u);

	CHECK(params.version == 1u);
	CHECK(params.controlMask == 1u);
	CHECK(params.stateMask == 0u);

	bool called = false;
	WindowsPowerThrottling::EcoQosThrottlingParams observed{ 0u, 0u, 99u };
	const bool appliedOk = WindowsPowerThrottling::ApplyDisableWindowsEcoQos(
		[&](const WindowsPowerThrottling::EcoQosThrottlingParams& p) noexcept -> bool {
			called = true;
			observed = p;
			return true;
		});
	CHECK(called);
	CHECK(appliedOk);
	CHECK(observed.version == 1u);
	CHECK(observed.controlMask == 1u);
	CHECK(observed.stateMask == 0u);

	const bool appliedFail = WindowsPowerThrottling::ApplyDisableWindowsEcoQos(
		[](const WindowsPowerThrottling::EcoQosThrottlingParams&) noexcept -> bool {
			return false;
		});
	CHECK(!appliedFail);

	// On Windows 10/11 this clears PROCESS_POWER_THROTTLING_EXECUTION_SPEED cleanly;
	// on non-Windows platforms it is a safe no-op returning true.
	CHECK(WindowsPowerThrottling::DisableWindowsEcoQos());
}

void TestAppXmlUnsignedParsing()
{
	uint64_t val = 0xDEADBEEFull;

	// Valid hex values (with and without 0x prefix, surrounding whitespace, full 64-bit range)
	CHECK(TitleListPolicy::TryParseAppXmlUnsigned("0005000010144F00", 16, val));
	CHECK(val == 0x0005000010144F00ull);

	CHECK(TitleListPolicy::TryParseAppXmlUnsigned("  0x130\r\n", 16, val));
	CHECK(val == 0x130ull);

	CHECK(TitleListPolicy::TryParseAppXmlUnsigned("\t0X0000FFFF\t", 16, val));
	CHECK(val == 0xFFFFull);

	CHECK(TitleListPolicy::TryParseAppXmlUnsigned("FFFFFFFFFFFFFFFF", 16, val));
	CHECK(val == std::numeric_limits<uint64_t>::max());

	// Valid decimal values (sdk_version style)
	CHECK(TitleListPolicy::TryParseAppXmlUnsigned("21213", 10, val));
	CHECK(val == 21213ull);

	CHECK(TitleListPolicy::TryParseAppXmlUnsigned(" 0 ", 10, val));
	CHECK(val == 0ull);

	// Reject unsupported base
	val = 42u;
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("123", 8, val));
	CHECK(val == 42u);

	// Reject empty / whitespace / bare prefix
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("   \t\r\n", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("0x", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("0X", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("0x10", 10, val));

	// Reject signed prefixes (std::stoull would wrap negative values)
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("-1", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("-1", 10, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("+1", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("0x-1", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("0x+1", 16, val));

	// Reject trailing garbage / non-digits
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("1234g", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("1234xyz", 10, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("12 34", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("not_a_number", 16, val));

	// Reject 64-bit overflow
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("10000000000000000", 16, val));
	CHECK(!TitleListPolicy::TryParseAppXmlUnsigned("18446744073709551616", 10, val));
	CHECK(val == 42u);
}
} // namespace

int main()
{
	TestEcoQosParamsAndApply();
	TestAppXmlUnsignedParsing();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuWin32EcoQosAndAppXmlTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuWin32EcoQosAndAppXmlTest: PASS\n");
	return 0;
}
