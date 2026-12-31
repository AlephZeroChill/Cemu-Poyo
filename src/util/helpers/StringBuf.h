#pragma once

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>

class StringBuf
{
public:
	StringBuf(uint32 bufferSize)
	{
		const size_t allocSize = static_cast<size_t>(bufferSize) + 4u;
		this->str = (uint8*)malloc(allocSize);
		this->allocated = (this->str != nullptr);
		this->length = 0;
		this->limit = this->str ? bufferSize : 0u;
		if (this->str)
			this->str[0] = '\0';
	}

	~StringBuf()
	{
		if (this->allocated)
			free(this->str);
	}

	bool isValid() const
	{
		return this->str != nullptr;
	}

	template<typename TFmt, typename ... TArgs>
	void addFmt(const TFmt& format, TArgs&&... args)
	{
		if (!this->str)
			return;
		const auto sv = fmt::detail::to_string_view(format);
		auto fmtArgs = fmt::make_format_args(args...);
		const size_t avail = (this->limit > this->length) ? static_cast<size_t>(this->limit - this->length) : 0u;
		auto r = fmt::vformat_to_n((char*)(this->str + this->length), avail, sv, fmtArgs);
		if (r.size >= avail)
		{
			const size_t needed = static_cast<size_t>(this->length) + r.size + 1u;
			if (!ensureCapacity(needed))
			{
				const size_t written = (avail > 0u) ? std::min<size_t>(r.size, avail - 1u) : 0u;
				this->length += (uint32)written;
				this->str[this->length] = '\0';
				return;
			}
			const size_t newAvail = static_cast<size_t>(this->limit - this->length);
			r = fmt::vformat_to_n((char*)(this->str + this->length), newAvail, sv, fmtArgs);
		}
		this->length += (uint32)r.size;
		this->str[this->length] = '\0';
	}

	void add(const char* appendedStr)
	{
		if (!this->str || !appendedStr)
			return;
		const size_t copyLen = std::strlen(appendedStr);
		if (copyLen == 0u)
			return;
		add(std::string_view(appendedStr, copyLen));
	}

	void add(std::string_view appendedStr)
	{
		if (!this->str)
			return;
		const size_t copyLen = appendedStr.size();
		if (copyLen == 0u)
			return;
		const size_t needed = static_cast<size_t>(this->length) + copyLen + 1u;
		if (needed > this->limit)
		{
			if (!ensureCapacity(needed))
				return;
		}
		char* outputStart = (char*)(this->str + this->length);
		std::memcpy(outputStart, appendedStr.data(), copyLen);
		this->length += (uint32)copyLen;
		outputStart[copyLen] = '\0';
	}

	void reset()
	{
		length = 0;
		if (this->str)
			this->str[0] = '\0';
	}

	uint32 getLen() const
	{
		return length;
	}

	const char* c_str() const
	{
		if (!this->str)
			return "";
		str[length] = '\0';
		return (const char*)str;
	}

	void shrink_to_fit()
	{
		if (!this->allocated || !this->str)
			return;
		const uint32 newLimit = this->length;
		uint8* resized = (uint8*)realloc(this->str, static_cast<size_t>(newLimit) + 4u);
		if (!resized)
			return;
		this->str = resized;
		this->limit = newLimit;
		this->str[this->length] = '\0';
	}

private:
	bool ensureCapacity(size_t needed)
	{
		if (needed <= this->limit)
			return true;
		if (!this->allocated)
			return false;
		constexpr size_t kMaxLimit = static_cast<size_t>(std::numeric_limits<uint32>::max() - 8u);
		if (needed > kMaxLimit)
			return false;
		const size_t grown = std::max<size_t>(needed + 64u, static_cast<size_t>(this->limit) + static_cast<size_t>(this->limit) / 2u);
		const uint32 newLimit = static_cast<uint32>(std::min<size_t>(grown, kMaxLimit));
		return _reserve(newLimit);
	}

	bool _reserve(uint32 newLimit)
	{
		cemu_assert_debug(newLimit > length);
		uint8* resized = (uint8*)realloc(this->str, static_cast<size_t>(newLimit) + 4u);
		if (!resized)
			return false;
		this->str = resized;
		this->limit = newLimit;
		return true;
	}

	uint8*	str;
	uint32	length; /* in bytes */
	uint32	limit; /* in bytes */
	bool	allocated;
};