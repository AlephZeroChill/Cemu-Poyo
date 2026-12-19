#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "mem/guest_memory.h"

#include <cstdio>
#include <string>

namespace
{
	DWORD PageState(const void* address)
	{
		MEMORY_BASIC_INFORMATION info{};
		return VirtualQuery(address, &info, sizeof(info)) ? info.State : 0;
	}

	struct GuestRange
	{
		uint32_t address;
		uint32_t size;
		const char* name;
	};

	// Cemu's MMU commits these ranges at host page granularity.
	constexpr GuestRange kRanges[] = {
		{0x0E000000, 0x01C00000, "CEMU_AREA"},
		{0xFFC00000, 0x00005000, "CORE0_LC"},
		{0xFFFFF000, 0x00001000, "PER-CORE"},
	};

	const char* CheckRange(poyo::GuestMemory& memory, const GuestRange& range)
	{
		auto* first = memory.base() + range.address;
		auto* last = first + range.size - 1;
		const auto firstPage = range.address >> poyo::layout::kPolicyShift;
		if (PageState(first) != MEM_RESERVE || memory.IsPageMapped(firstPage))
			return "guest memory was mapped before Cemu committed it";
		if (VirtualAlloc(first, range.size, MEM_COMMIT, PAGE_READWRITE) != first)
			return "read/write commit failed";
		memory.NotifyRegionMapped(range.address, range.size, true);
		if (!memory.IsPageMapped(firstPage) || memory.Policy(range.address) != 0)
			return "Poyo did not record a writable mapping";
		*last = 0xA5;

		memory.NotifyRegionUnmapped(range.address, range.size);
		if (!VirtualFree(first, range.size, MEM_DECOMMIT) || PageState(first) != MEM_RESERVE ||
			memory.IsPageMapped(firstPage) || memory.Policy(range.address) != poyo::layout::kPolicySlow)
			return "decommit did not restore the unmapped state";

		if (VirtualAlloc(first, range.size, MEM_COMMIT, PAGE_READONLY) != first)
			return "read-only recommit failed";
		memory.NotifyRegionMapped(range.address, range.size, false);
		if (!memory.IsPageMapped(firstPage) || memory.Policy(range.address) != poyo::layout::kPolicySlow)
			return "Poyo did not record a read-only mapping";
		if (*last != 0 || PageState(last + 1) != MEM_RESERVE)
			return "recommit failed to zero the range or changed the next page";
		return nullptr;
	}
}

int main()
{
	poyo::GuestMemory::Options options;
	options.reserveGuestWindowForEmbedder = true;
	std::string error;
	auto memory = poyo::GuestMemory::Create(options, &error);
	if (!memory)
	{
		std::fprintf(stderr, "Could not reserve the guest window: %s\n", error.c_str());
		return 1;
	}
	for (const auto& range : kRanges)
	{
		if (const char* failure = CheckRange(*memory, range))
		{
			std::fprintf(stderr, "%s: %s\n", range.name, failure);
			return 1;
		}
	}

	const auto* base = memory->base();
	const auto* guard = base + poyo::layout::kWindowSize;
	memory.reset();
	if (PageState(base) != MEM_FREE || PageState(guard) != MEM_FREE)
	{
		std::fputs("Guest window or trailing guard was not released\n", stderr);
		return 1;
	}
}
