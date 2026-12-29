#pragma once

#include <algorithm>
#include <cstdint>

namespace VKRUploadBufferFallback
{
	inline constexpr uint32_t kDefaultMinStepDownBytes = 256u * 1024u;
	inline constexpr uint32_t kPageAlignmentBytes = 4096u;

	inline uint32_t AlignUpU32(uint32_t value, uint32_t alignment) noexcept
	{
		if (alignment <= 1u)
			return value;
		const uint64_t rem = static_cast<uint64_t>(value) % static_cast<uint64_t>(alignment);
		if (rem == 0u)
			return value;
		const uint64_t aligned = static_cast<uint64_t>(value) + (static_cast<uint64_t>(alignment) - rem);
		if (aligned > 0xFFFFFFFFull)
			return value;
		return static_cast<uint32_t>(aligned);
	}

	inline uint32_t ComputeInitialAllocSize(uint32_t sizeRequiredForAlloc, uint32_t defaultChunkSize) noexcept
	{
		const uint32_t chunk = (defaultChunkSize > 0u) ? defaultChunkSize : kPageAlignmentBytes;
		if (sizeRequiredForAlloc <= chunk)
			return chunk;
		const uint64_t chunksNeeded = (static_cast<uint64_t>(sizeRequiredForAlloc) + static_cast<uint64_t>(chunk) - 1u) / static_cast<uint64_t>(chunk);
		const uint64_t total = chunksNeeded * static_cast<uint64_t>(chunk);
		if (total > 0xFFFFFFFFull)
			return sizeRequiredForAlloc;
		return static_cast<uint32_t>(total);
	}

	inline uint32_t ComputeMinAllocSize(uint32_t sizeRequiredForAlloc, uint32_t defaultChunkSize, uint32_t minStepDownFloor = kDefaultMinStepDownBytes) noexcept
	{
		const uint32_t initialSize = ComputeInitialAllocSize(sizeRequiredForAlloc, defaultChunkSize);
		const uint32_t alignedRequired = AlignUpU32(std::max<uint32_t>(sizeRequiredForAlloc, 128u), kPageAlignmentBytes);
		const uint32_t effectiveFloor = std::min<uint32_t>(initialSize, std::max<uint32_t>(minStepDownFloor, kPageAlignmentBytes));
		const uint32_t minSize = std::max<uint32_t>(alignedRequired, effectiveFloor);
		return std::min<uint32_t>(minSize, initialSize);
	}

	inline uint32_t ComputeNextStepDownSize(uint32_t currentSize, uint32_t minAllocSize) noexcept
	{
		if (currentSize <= minAllocSize)
			return 0u;
		const uint32_t nextSize = std::max<uint32_t>(minAllocSize, currentSize / 2u);
		if (nextSize >= currentSize)
			return 0u;
		return nextSize;
	}

	struct UploadAllocAttemptResult
	{
		bool succeeded{ false };
		uint32_t allocatedSize{ 0 };
		uint32_t attempts{ 0 };
		bool reclaimedBeforeStepDown{ false };
		bool steppedDown{ false };
		uint32_t initialSize{ 0 };
		uint32_t minAllocSize{ 0 };
	};

	template <typename TryAllocateFn, typename ReclaimFn, typename OnFailureFn>
	UploadAllocAttemptResult AllocateWithReclaimAndStepDown(
		uint32_t sizeRequiredForAlloc,
		uint32_t defaultChunkSize,
		TryAllocateFn&& tryAllocateFn,
		ReclaimFn&& reclaimFn,
		OnFailureFn&& onFailureFn,
		uint32_t minStepDownFloor = kDefaultMinStepDownBytes)
	{
		UploadAllocAttemptResult result{};
		result.initialSize = ComputeInitialAllocSize(sizeRequiredForAlloc, defaultChunkSize);
		result.minAllocSize = ComputeMinAllocSize(sizeRequiredForAlloc, defaultChunkSize, minStepDownFloor);

		uint32_t attemptSize = result.initialSize;
		bool triedReclaim = false;

		while (attemptSize > 0u)
		{
			++result.attempts;
			if (tryAllocateFn(attemptSize))
			{
				result.succeeded = true;
				result.allocatedSize = attemptSize;
				result.steppedDown = (attemptSize < result.initialSize);
				return result;
			}

			if (!triedReclaim)
			{
				triedReclaim = true;
				if (reclaimFn())
				{
					result.reclaimedBeforeStepDown = true;
					++result.attempts;
					if (tryAllocateFn(attemptSize))
					{
						result.succeeded = true;
						result.allocatedSize = attemptSize;
						result.steppedDown = false;
						return result;
					}
				}
			}

			const uint32_t nextSize = ComputeNextStepDownSize(attemptSize, result.minAllocSize);
			onFailureFn(attemptSize, nextSize);
			attemptSize = nextSize;
		}

		return result;
	}
}
