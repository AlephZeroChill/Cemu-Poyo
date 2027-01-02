#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>

namespace TitleListPolicy
{
	// Non-throwing unsigned integer parser for Wii U code/app.xml fields.
	// Replaces raw std::stoull() so empty, malformed, negative, trailing-garbage,
	// or overflowing XML tags fail closed (returning false) instead of throwing
	// uncaught exceptions during title scanning.
	inline bool TryParseAppXmlUnsigned(std::string_view raw, int base, uint64_t& out) noexcept
	{
		if (base != 10 && base != 16)
			return false;
		auto isSpace = [](char c) noexcept -> bool {
			return c == ' ' || c == '\t' || c == '\r' || c == '\n';
		};
		while (!raw.empty() && isSpace(raw.front()))
			raw.remove_prefix(1);
		while (!raw.empty() && isSpace(raw.back()))
			raw.remove_suffix(1);
		if (raw.empty())
			return false;
		if (base == 16 && raw.size() >= 2 && raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X'))
		{
			raw.remove_prefix(2);
			if (raw.empty())
				return false;
		}
		if (raw.front() == '+' || raw.front() == '-')
			return false;
		uint64_t val = 0;
		const char* const begin = raw.data();
		const char* const end = raw.data() + raw.size();
		const auto [ptr, ec] = std::from_chars(begin, end, val, base);
		if (ec != std::errc{} || ptr != end)
			return false;
		out = val;
		return true;
	}
} // namespace TitleListPolicy
