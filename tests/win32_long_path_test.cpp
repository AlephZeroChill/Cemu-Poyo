// Unit tests for Win32LongPath::Normalize() covering short paths, >=248-character
// drive and UNC paths, forward slashes, relative paths, "." / ".." / duplicate
// separator canonicalization, already-prefixed paths, and real CreateFileW I/O.

#include "Common/windows/Win32LongPath.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] win32_long_path_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define WLP_CHECK(expr) Check((expr), #expr, __LINE__)

	std::wstring RepeatSegment(std::wstring_view seg, size_t count)
	{
		std::wstring out;
		for (size_t i = 0; i < count; ++i)
		{
			out.append(seg);
			out.push_back(L'\\');
		}
		return out;
	}

	void TestEmptyAndShortPaths()
	{
		WLP_CHECK(Win32LongPath::Normalize(L"").empty());
		WLP_CHECK(Win32LongPath::Normalize(L"C:/short/dir/file.bin") == L"C:\\short\\dir\\file.bin");
		WLP_CHECK(Win32LongPath::Normalize(L"//server/share/dir/file.bin") == L"\\\\server\\share\\dir\\file.bin");
		WLP_CHECK(Win32LongPath::Normalize(L"relative/short/file.bin") == L"relative\\short\\file.bin");
	}

	void TestAlreadyPrefixedUntouched()
	{
		const std::wstring extDrive = L"\\\\?\\C:\\" + RepeatSegment(L"segment_1234567890", 16) + L"file.bin";
		WLP_CHECK(Win32LongPath::Normalize(extDrive) == extDrive);

		const std::wstring extUnc = L"\\\\?\\UNC\\server\\share\\" + RepeatSegment(L"segment_1234567890", 16) + L"file.bin";
		WLP_CHECK(Win32LongPath::Normalize(extUnc) == extUnc);

		const std::wstring devPath = L"\\\\.\\PhysicalDrive0";
		WLP_CHECK(Win32LongPath::Normalize(devPath) == devPath);
	}

	void TestLongDrivePathAndCanonicalization()
	{
		const std::wstring raw = L"C:/base/" + RepeatSegment(L"deep_folder_12345678", 14) + L"skip_me/.././sub//data.bin";
		WLP_CHECK(raw.size() >= Win32LongPath::kExtendedPathThreshold);

		const std::wstring norm = Win32LongPath::Normalize(raw);
		WLP_CHECK(norm.starts_with(L"\\\\?\\C:\\base\\"));
		WLP_CHECK(norm.ends_with(L"\\sub\\data.bin"));
		WLP_CHECK(norm.find(L'/') == std::wstring::npos);
		WLP_CHECK(norm.find(L"\\..\\") == std::wstring::npos);
		WLP_CHECK(norm.find(L"\\.\\") == std::wstring::npos);
		WLP_CHECK(norm.find(L"\\\\", 4) == std::wstring::npos);
	}

	void TestLongUncPath()
	{
		const std::wstring raw = L"//fileserver/share/" + RepeatSegment(L"nested_dir_123456789", 14) + L"drop/../target.dat";
		WLP_CHECK(raw.size() >= Win32LongPath::kExtendedPathThreshold);

		const std::wstring norm = Win32LongPath::Normalize(raw);
		WLP_CHECK(norm.starts_with(L"\\\\?\\UNC\\fileserver\\share\\"));
		WLP_CHECK(norm.ends_with(L"\\target.dat"));
		WLP_CHECK(norm.find(L"\\..\\") == std::wstring::npos);
		WLP_CHECK(norm.find(L'/') == std::wstring::npos);
	}

	void TestLongRelativePath()
	{
		const std::wstring rel = RepeatSegment(L"rel_component_123456", 14) + L"leaf/../payload.bin";
		const std::wstring norm = Win32LongPath::Normalize(rel);
		WLP_CHECK(norm.starts_with(L"\\\\?\\"));
		WLP_CHECK(norm.ends_with(L"\\payload.bin"));
		WLP_CHECK(norm.find(L"\\..\\") == std::wstring::npos);
	}

	void TestRealCreateFileRoundTrip()
	{
		std::error_code ec;
		const auto tempBase = std::filesystem::temp_directory_path(ec) /
			(L"cemu_wlp_test_" + std::to_wstring(GetCurrentProcessId()));
		WLP_CHECK(!ec);
		if (ec)
			return;

		// Build nested directory chain exceeding MAX_PATH (260 chars).
		std::filesystem::path deepDir = tempBase;
		for (int i = 0; i < 12; ++i)
			deepDir /= L"long_directory_segment_0123456789";

		const std::wstring extDeepDir = Win32LongPath::Normalize(deepDir.wstring());
		WLP_CHECK(extDeepDir.size() > 280);
		WLP_CHECK(extDeepDir.starts_with(L"\\\\?\\"));

		std::filesystem::create_directories(std::filesystem::path(extDeepDir), ec);
		WLP_CHECK(!ec);
		if (ec)
			return;

		// Include forward slashes and a ".." segment that would fail CreateFileW if \\?\ were prepended without canonicalization.
		const std::wstring unnormalizedFile = deepDir.wstring() + L"/unused_child/../roundtrip.bin";
		const std::wstring normFile = Win32LongPath::Normalize(unnormalizedFile);
		WLP_CHECK(normFile.starts_with(L"\\\\?\\"));
		WLP_CHECK(normFile.find(L"..") == std::wstring::npos);

		static constexpr char kPayload[] = "win32-long-path-ok";
		HANDLE hWrite = CreateFileW(normFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		WLP_CHECK(hWrite != INVALID_HANDLE_VALUE);
		if (hWrite != INVALID_HANDLE_VALUE)
		{
			DWORD written = 0;
			WLP_CHECK(WriteFile(hWrite, kPayload, static_cast<DWORD>(sizeof(kPayload)), &written, nullptr) != 0);
			WLP_CHECK(written == sizeof(kPayload));
			CloseHandle(hWrite);
		}

		HANDLE hRead = CreateFileW(normFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		WLP_CHECK(hRead != INVALID_HANDLE_VALUE);
		if (hRead != INVALID_HANDLE_VALUE)
		{
			char buf[sizeof(kPayload)]{};
			DWORD read = 0;
			WLP_CHECK(ReadFile(hRead, buf, static_cast<DWORD>(sizeof(buf)), &read, nullptr) != 0);
			WLP_CHECK(read == sizeof(kPayload));
			WLP_CHECK(std::memcmp(buf, kPayload, sizeof(kPayload)) == 0);
			CloseHandle(hRead);
		}

		std::filesystem::remove_all(std::filesystem::path(Win32LongPath::Normalize(tempBase.wstring())), ec);
	}
}

int main()
{
	TestEmptyAndShortPaths();
	TestAlreadyPrefixedUntouched();
	TestLongDrivePathAndCanonicalization();
	TestLongUncPath();
	TestLongRelativePath();
	TestRealCreateFileRoundTrip();

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuWin32LongPathTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuWin32LongPathTest PASSED\n");
	return 0;
}
