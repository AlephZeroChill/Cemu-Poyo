#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace Win32LongPath
{
	inline constexpr size_t kExtendedPathThreshold = 248;

	inline bool HasExtendedOrDevicePrefix(std::wstring_view path) noexcept
	{
		return path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\");
	}

	inline bool IsDriveLetter(wchar_t ch) noexcept
	{
		return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
	}

	inline bool IsDriveAbsolute(std::wstring_view path) noexcept
	{
		return path.size() >= 3 && IsDriveLetter(path[0]) && path[1] == L':' && path[2] == L'\\';
	}

	inline bool IsUncAbsolute(std::wstring_view path) noexcept
	{
		return path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\' && !HasExtendedOrDevicePrefix(path);
	}

	inline std::wstring ResolveFullPath(const std::wstring& path)
	{
		DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
		if (required == 0)
			return {};

		std::wstring full(required, L'\0');
		DWORD written = GetFullPathNameW(path.c_str(), required, full.data(), nullptr);
		if (written == 0)
			return {};
		if (written >= required)
		{
			full.resize(written + 1);
			written = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
			if (written == 0 || written >= full.size())
				return {};
		}
		full.resize(written);
		return full;
	}

	inline std::wstring ApplyExtendedPrefix(std::wstring path)
	{
		if (path.size() < kExtendedPathThreshold || HasExtendedOrDevicePrefix(path))
			return path;
		if (IsUncAbsolute(path))
			return L"\\\\?\\UNC\\" + path.substr(2);
		if (IsDriveAbsolute(path))
			return L"\\\\?\\" + path;
		return path;
	}

	// Normalizes path separators and applies the Win32 extended-length prefix (\\?\ or \\?\UNC\)
	// when the resolved path is >= 248 characters. Canonicalizes via GetFullPathNameW before
	// adding \\?\ so relative paths, ".", "..", and duplicate separators remain valid for CreateFileW.
	inline std::wstring Normalize(std::wstring_view rawPath)
	{
		if (rawPath.empty())
			return {};
		if (HasExtendedOrDevicePrefix(rawPath))
			return std::wstring(rawPath);

		std::wstring w(rawPath);
		std::replace(w.begin(), w.end(), L'/', L'\\');

		// Fast path: already-rooted short paths cannot grow when canonicalized.
		if (w.size() < kExtendedPathThreshold && (IsDriveAbsolute(w) || IsUncAbsolute(w)))
			return w;

		std::wstring full = ResolveFullPath(w);
		if (!full.empty())
		{
			if (full.size() >= kExtendedPathThreshold)
				return ApplyExtendedPrefix(std::move(full));
			// Preserve short relative/device paths as-is; for long inputs that collapsed below
			// the threshold via ".." segments, return the canonicalized short path.
			return (w.size() >= kExtendedPathThreshold) ? full : w;
		}

		return ApplyExtendedPrefix(std::move(w));
	}
}
