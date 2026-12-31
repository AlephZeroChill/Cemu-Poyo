#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace VKRDeferredImguiDelete
{
	struct Entry
	{
		void* id{ nullptr };
		uint64_t retireCmdBufferId{ 0 };
	};

	inline void Enqueue(std::vector<Entry>& queue, void* id, uint64_t retireCmdBufferId)
	{
		if (!id)
			return;
		for (auto& existing : queue)
		{
			if (existing.id == id)
			{
				if (retireCmdBufferId > existing.retireCmdBufferId)
					existing.retireCmdBufferId = retireCmdBufferId;
				return;
			}
		}
		queue.push_back(Entry{ id, retireCmdBufferId });
	}

	template<typename THasFinishedFn>
	inline std::vector<void*> ExtractRetired(std::vector<Entry>& queue, THasFinishedFn&& hasFinished)
	{
		std::vector<void*> retired;
		if (queue.empty())
			return retired;
		size_t writeIdx = 0;
		for (size_t i = 0; i < queue.size(); ++i)
		{
			if (hasFinished(queue[i].retireCmdBufferId))
			{
				retired.push_back(queue[i].id);
			}
			else
			{
				if (writeIdx != i)
					queue[writeIdx] = queue[i];
				++writeIdx;
			}
		}
		queue.resize(writeIdx);
		return retired;
	}

	inline std::vector<void*> ExtractAll(std::vector<Entry>& queue)
	{
		std::vector<void*> all;
		all.reserve(queue.size());
		for (const auto& entry : queue)
		{
			if (entry.id)
				all.push_back(entry.id);
		}
		queue.clear();
		return all;
	}
} // namespace VKRDeferredImguiDelete
