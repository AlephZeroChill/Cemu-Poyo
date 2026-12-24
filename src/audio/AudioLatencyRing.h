#pragma once

// Bounded low-latency circular audio ring buffer with surplus trimming,
// sustained drift recovery, and click-free 3 ms fade/crossfade ramps.
// Pure header-only utility shared by CubebAPI and headless audio unit tests.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

class AudioLatencyRing
{
public:
	static constexpr uint32_t kHardSurplusBlocks = 2;
	static constexpr uint32_t kFadeMs = 3;
	static constexpr uint32_t kMaxChannels = 8;
	static constexpr size_t kPullWindowSize = 16;

	struct Stats
	{
		uint64_t hardTrims = 0;
		uint64_t softTrims = 0;
		uint64_t droppedOldFrames = 0;
		uint64_t underrunEvents = 0;
		uint64_t underrunFrames = 0;
		size_t peakBufferedFrames = 0;
	};

	struct LatencyPolicy
	{
		size_t needThresholdFrames = 0;
		size_t effectiveTargetFrames = 0;
		size_t softSurplusFrames = 0;
		size_t hardMaxFrames = 0;
	};

	AudioLatencyRing(uint32_t sampleRate, uint32_t channels, uint32_t samplesPerBlock, uint32_t bitsPerSample, uint32_t capacityBlocks = 24)
		: m_sampleRate(std::max<uint32_t>(1u, sampleRate))
		, m_channels(std::clamp<uint32_t>(channels, 1u, kMaxChannels))
		, m_samplesPerBlock(std::max<uint32_t>(1u, samplesPerBlock))
		, m_bitsPerSample(bitsPerSample > 0 ? bitsPerSample : 16u)
		, m_bytesPerSample(std::max<uint32_t>(1u, m_bitsPerSample / 8u))
		, m_bytesPerFrame(m_channels * m_bytesPerSample)
		, m_capacityBlocks(std::max<uint32_t>(4u, capacityBlocks))
		, m_capacityFrames(static_cast<size_t>(m_capacityBlocks) * m_samplesPerBlock)
		, m_storage(m_capacityFrames * m_bytesPerFrame, 0u)
	{
	}

	uint32_t GetSampleRate() const noexcept { return m_sampleRate; }
	uint32_t GetChannels() const noexcept { return m_channels; }
	uint32_t GetSamplesPerBlock() const noexcept { return m_samplesPerBlock; }
	uint32_t GetBytesPerFrame() const noexcept { return m_bytesPerFrame; }
	size_t GetCapacityFrames() const noexcept { return m_capacityFrames; }

	// Lock-free buffered frame query (safe to call from AXOut_update without contending with WASAPI data_cb).
	size_t BufferedFramesAtomic() const noexcept
	{
		return m_bufferedFramesAtomic.load(std::memory_order_acquire);
	}

	bool NeedAdditionalBlocks(uint32_t delayBlocks) const noexcept
	{
		const uint32_t clampedDelay = std::min<uint32_t>(delayBlocks, m_capacityBlocks - 1u);
		const size_t threshold = static_cast<size_t>(clampedDelay) * m_samplesPerBlock;
		return BufferedFramesAtomic() < threshold;
	}

	// Must be called with external lock held (or single-threaded in unit tests).
	size_t BufferedFrames() const noexcept { return m_sizeFrames; }
	const Stats& GetStats() const noexcept { return m_stats; }

	LatencyPolicy ComputePolicy(uint32_t delayBlocks) const noexcept
	{
		LatencyPolicy p{};
		const uint32_t clampedDelay = std::min<uint32_t>(delayBlocks, m_capacityBlocks - 1u);
		p.needThresholdFrames = static_cast<size_t>(clampedDelay) * m_samplesPerBlock;

		const size_t baseTarget = std::max<size_t>(1u, clampedDelay) * m_samplesPerBlock;
		size_t recentMaxPull = 0;
		for (size_t v : m_recentPulls)
			recentMaxPull = std::max(recentMaxPull, v);

		const size_t pullFloor = (recentMaxPull > 0) ? (recentMaxPull + (m_samplesPerBlock / 2u)) : 0u;
		const size_t maxTarget = (m_capacityFrames > m_samplesPerBlock) ? (m_capacityFrames - m_samplesPerBlock) : m_samplesPerBlock;
		p.effectiveTargetFrames = std::min(maxTarget, std::max(baseTarget, pullFloor));
		p.softSurplusFrames = std::min(m_capacityFrames, p.effectiveTargetFrames + (m_samplesPerBlock / 2u));
		p.hardMaxFrames = std::min(
			m_capacityFrames,
			std::max<size_t>(m_samplesPerBlock, p.effectiveTargetFrames + static_cast<size_t>(kHardSurplusBlocks) * m_samplesPerBlock));
		return p;
	}

	void Clear() noexcept
	{
		m_readFrame = 0;
		m_writeFrame = 0;
		m_sizeFrames = 0;
		m_postPullAvgFrames = 0.0;
		m_postPullAvgInit = false;
		m_sustainedSurplusFrames = 0;
		m_hasOutput = false;
		m_inUnderrun = false;
		m_pendingCrossfade = false;
		m_hasDiscontinuitySeam = false;
		m_discontinuityFramesAhead = 0;
		m_crossfadeTotal = 0;
		m_crossfadeRem = 0;
		m_underrunFadeTotal = 0;
		m_underrunFadeRem = 0;
		m_lastOut.fill(0);
		m_crossfadeFrom.fill(0);
		m_underrunStart.fill(0);
		m_bufferedFramesAtomic.store(0, std::memory_order_release);
	}

	// Signals a rollback or timeline discontinuity. When pre-rollback audio is still
	// buffered, records the exact seam offset so the 3 ms crossfade triggers right
	// where post-rollback audio begins (including mid-Pull()) rather than prematurely
	// at the read head. If the ring is empty (and not in underrun), arms an immediate
	// crossfade for the next block.
	void NotifyDiscontinuity() noexcept
	{
		if (!m_hasOutput || m_inUnderrun)
			return;
		if (m_sizeFrames > 0)
		{
			m_discontinuityFramesAhead = m_sizeFrames;
			m_hasDiscontinuitySeam = true;
		}
		else
		{
			m_pendingCrossfade = true;
		}
	}

	// Trims oldest frames down to effectiveTargetFrames (e.g. before starting stream playback).
	size_t TrimToTarget(uint32_t delayBlocks) noexcept
	{
		const LatencyPolicy p = ComputePolicy(delayBlocks);
		if (m_sizeFrames <= p.effectiveTargetFrames)
			return 0;
		const size_t dropFrames = m_sizeFrames - p.effectiveTargetFrames;
		DiscardOldestFrames(dropFrames);
		if (m_hasOutput && !m_inUnderrun)
			m_pendingCrossfade = true;
		m_postPullAvgFrames = static_cast<double>(m_sizeFrames);
		m_sustainedSurplusFrames = 0;
		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return dropFrames;
	}

	// Producer: appends one block (m_samplesPerBlock frames).
	// On latency ceiling breach, discards oldest stale frames down to effectiveTargetFrames
	// rather than dropping newest audio, keeping latency strictly bounded.
	bool PushBlock(const void* data, uint32_t delayBlocks) noexcept
	{
		if (!data)
			return false;

		const LatencyPolicy p = ComputePolicy(delayBlocks);
		if (m_sizeFrames + m_samplesPerBlock > p.hardMaxFrames)
		{
			const size_t desiredPostPush = std::min(p.hardMaxFrames, std::max<size_t>(p.effectiveTargetFrames, m_samplesPerBlock));
			const size_t keepExisting = (desiredPostPush > m_samplesPerBlock) ? (desiredPostPush - m_samplesPerBlock) : 0u;
			if (m_sizeFrames > keepExisting)
			{
				const size_t dropFrames = m_sizeFrames - keepExisting;
				DiscardOldestFrames(dropFrames);
				++m_stats.hardTrims;
				m_stats.droppedOldFrames += dropFrames;
				m_postPullAvgFrames = static_cast<double>(keepExisting);
				m_sustainedSurplusFrames = 0;
				if (m_hasOutput && !m_inUnderrun)
					m_pendingCrossfade = true;
			}
		}

		// Defensive capacity check in case m_samplesPerBlock exceeds remaining free space.
		if (m_sizeFrames + m_samplesPerBlock > m_capacityFrames)
		{
			const size_t needed = (m_sizeFrames + m_samplesPerBlock) - m_capacityFrames;
			DiscardOldestFrames(std::min(needed, m_sizeFrames));
			if (m_hasOutput && !m_inUnderrun)
				m_pendingCrossfade = true;
		}

		WriteFrames(static_cast<const uint8_t*>(data), m_samplesPerBlock);
		if (m_sizeFrames > m_stats.peakBufferedFrames)
			m_stats.peakBufferedFrames = m_sizeFrames;
		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return true;
	}

	// Consumer: fills `nframes` frames into `outputBuffer` with click-free 3 ms
	// fade-out on underrun, fade-in on resume, crossfade on surplus trim, and
	// sustained mild-drift recovery. Returns `nframes`.
	size_t Pull(void* outputBuffer, size_t nframes, uint32_t delayBlocks) noexcept
	{
		if (!outputBuffer || nframes == 0)
			return 0;

		const size_t maxTrackedPull = std::max<size_t>(m_samplesPerBlock, m_capacityFrames / 4u);
		m_recentPulls[m_pullWindowIdx] = std::min(nframes, maxTrackedPull);
		m_pullWindowIdx = (m_pullWindowIdx + 1u) % kPullWindowSize;

		const size_t available = m_sizeFrames;
		const size_t toRead = std::min(available, nframes);
		auto* outBytes = static_cast<uint8_t*>(outputBuffer);

		const bool canRampS16 = (m_bitsPerSample == 16u && m_bytesPerSample == 2u && m_channels <= kMaxChannels);
		const uint32_t fadeLen = std::max<uint32_t>(1u, (m_sampleRate * kFadeMs) / 1000u);

		if (toRead > 0)
		{
			ReadFrames(outBytes, toRead);

			if (canRampS16)
			{
				auto* outS16 = reinterpret_cast<int16_t*>(outBytes);

				auto applyCrossfade = [&](size_t startFrame, size_t count) {
					if (m_crossfadeRem == 0 || count == 0)
						return;
					const size_t rampFrames = std::min<size_t>(count, m_crossfadeRem);
					const float invTotal = 1.0f / static_cast<float>(std::max<uint32_t>(1u, m_crossfadeTotal));
					for (size_t f = 0; f < rampFrames; ++f)
					{
						const uint32_t done = (m_crossfadeTotal - m_crossfadeRem) + 1u;
						--m_crossfadeRem;
						const float alpha = static_cast<float>(done) * invTotal;
						const float invAlpha = 1.0f - alpha;
						int16_t* framePtr = outS16 + (startFrame + f) * m_channels;
						for (uint32_t ch = 0; ch < m_channels; ++ch)
						{
							const float blended = static_cast<float>(m_crossfadeFrom[ch]) * invAlpha +
								static_cast<float>(framePtr[ch]) * alpha;
							const int32_t rounded = static_cast<int32_t>(std::lround(blended));
							framePtr[ch] = static_cast<int16_t>(std::clamp<int32_t>(rounded, -32768, 32767));
						}
					}
				};

				if (m_inUnderrun)
				{
					m_inUnderrun = false;
					m_underrunFadeRem = 0;
					m_pendingCrossfade = false;
					m_hasDiscontinuitySeam = false;
					m_discontinuityFramesAhead = 0;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}
				else if (m_pendingCrossfade)
				{
					m_pendingCrossfade = false;
					if (m_hasDiscontinuitySeam && m_discontinuityFramesAhead == 0)
						m_hasDiscontinuitySeam = false;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}
				else if (m_hasDiscontinuitySeam && m_discontinuityFramesAhead == 0)
				{
					m_hasDiscontinuitySeam = false;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;
				}

				if (m_hasDiscontinuitySeam && m_discontinuityFramesAhead > 0 && m_discontinuityFramesAhead < toRead)
				{
					const size_t seamOffset = m_discontinuityFramesAhead;
					applyCrossfade(0, seamOffset);

					const int16_t* preSeamFrame = outS16 + (seamOffset - 1u) * m_channels;
					for (uint32_t ch = 0; ch < m_channels; ++ch)
						m_lastOut[ch] = preSeamFrame[ch];

					m_hasDiscontinuitySeam = false;
					m_discontinuityFramesAhead = 0;
					m_crossfadeFrom = m_lastOut;
					m_crossfadeTotal = fadeLen;
					m_crossfadeRem = fadeLen;

					applyCrossfade(seamOffset, toRead - seamOffset);
				}
				else
				{
					applyCrossfade(0, toRead);
					if (m_hasDiscontinuitySeam)
						m_discontinuityFramesAhead -= toRead;
				}

				const int16_t* lastFrame = outS16 + (toRead - 1u) * m_channels;
				for (uint32_t ch = 0; ch < m_channels; ++ch)
					m_lastOut[ch] = lastFrame[ch];
				m_hasOutput = true;
			}
			else if (m_hasDiscontinuitySeam)
			{
				if (toRead >= m_discontinuityFramesAhead)
				{
					m_discontinuityFramesAhead = 0;
					m_hasDiscontinuitySeam = false;
				}
				else
				{
					m_discontinuityFramesAhead -= toRead;
				}
			}
		}

		if (toRead < nframes)
		{
			const size_t missing = nframes - toRead;
			++m_stats.underrunEvents;
			m_stats.underrunFrames += missing;
			m_postPullAvgFrames = 0.0;
			m_sustainedSurplusFrames = 0;

			if (canRampS16)
			{
				if (!m_inUnderrun)
				{
					m_inUnderrun = true;
					m_crossfadeRem = 0;
					m_pendingCrossfade = false;
					m_hasDiscontinuitySeam = false;
					m_discontinuityFramesAhead = 0;
					if (m_hasOutput)
					{
						m_underrunStart = m_lastOut;
						m_underrunFadeTotal = fadeLen;
						m_underrunFadeRem = fadeLen;
					}
					else
					{
						m_underrunFadeTotal = 0;
						m_underrunFadeRem = 0;
					}
				}

				auto* outS16 = reinterpret_cast<int16_t*>(outBytes) + toRead * m_channels;
				size_t filled = 0;
				if (m_underrunFadeRem > 0)
				{
					const size_t rampFrames = std::min<size_t>(missing, m_underrunFadeRem);
					const float invTotal = 1.0f / static_cast<float>(std::max<uint32_t>(1u, m_underrunFadeTotal));
					for (size_t f = 0; f < rampFrames; ++f)
					{
						--m_underrunFadeRem;
						const float gain = static_cast<float>(m_underrunFadeRem) * invTotal;
						int16_t* framePtr = outS16 + f * m_channels;
						for (uint32_t ch = 0; ch < m_channels; ++ch)
						{
							const int32_t scaled = static_cast<int32_t>(std::lround(static_cast<float>(m_underrunStart[ch]) * gain));
							const int16_t s = static_cast<int16_t>(std::clamp<int32_t>(scaled, -32768, 32767));
							framePtr[ch] = s;
							m_lastOut[ch] = s;
						}
					}
					filled = rampFrames;
				}
				if (filled < missing)
				{
					std::memset(outS16 + filled * m_channels, 0, (missing - filled) * m_bytesPerFrame);
					m_lastOut.fill(0);
				}
			}
			else
			{
				std::memset(outBytes + toRead * m_bytesPerFrame, 0, missing * m_bytesPerFrame);
			}
		}
		else
		{
			// Sustained mild clock-drift recovery: track a 200 ms EMA of post-pull
			// buffer depth (smoothing over the 12 ms AX / 10 ms WASAPI beat cycle).
			// If average post-pull depth stays above effectiveTarget + 0.5 block
			// continuously for >= 250 ms, trim oldest surplus cleanly back to target.
			const LatencyPolicy p = ComputePolicy(delayBlocks);
			const double curLevel = static_cast<double>(m_sizeFrames);
			if (!m_postPullAvgInit)
			{
				m_postPullAvgFrames = curLevel;
				m_postPullAvgInit = true;
			}
			else
			{
				const double tauFrames = std::max<double>(static_cast<double>(m_samplesPerBlock) * 2.0,
					static_cast<double>(m_sampleRate) * 0.20);
				const double alpha = std::min(1.0, static_cast<double>(nframes) / tauFrames);
				m_postPullAvgFrames += (curLevel - m_postPullAvgFrames) * alpha;
			}

			if (m_postPullAvgFrames > static_cast<double>(p.softSurplusFrames))
			{
				m_sustainedSurplusFrames += nframes;
				const size_t holdFrames = std::max<size_t>(static_cast<size_t>(m_samplesPerBlock) * 4u, m_sampleRate / 4u);
				if (m_sustainedSurplusFrames >= holdFrames && m_sizeFrames > p.effectiveTargetFrames)
				{
					const size_t dropFrames = m_sizeFrames - p.effectiveTargetFrames;
					DiscardOldestFrames(dropFrames);
					m_postPullAvgFrames = static_cast<double>(m_sizeFrames);
					m_sustainedSurplusFrames = 0;
					++m_stats.softTrims;
					m_stats.droppedOldFrames += dropFrames;
					if (m_hasOutput)
						m_pendingCrossfade = true;
				}
			}
			else
			{
				m_sustainedSurplusFrames = 0;
			}
		}

		m_bufferedFramesAtomic.store(m_sizeFrames, std::memory_order_release);
		return nframes;
	}

private:
	void DiscardOldestFrames(size_t count) noexcept
	{
		const size_t n = std::min(count, m_sizeFrames);
		m_readFrame = (m_readFrame + n) % m_capacityFrames;
		m_sizeFrames -= n;
		if (m_hasDiscontinuitySeam && n > 0)
		{
			if (n >= m_discontinuityFramesAhead)
			{
				m_discontinuityFramesAhead = 0;
				m_hasDiscontinuitySeam = false;
				if (m_hasOutput && !m_inUnderrun)
					m_pendingCrossfade = true;
			}
			else
			{
				m_discontinuityFramesAhead -= n;
			}
		}
	}

	void WriteFrames(const uint8_t* src, size_t count) noexcept
	{
		const size_t first = std::min(count, m_capacityFrames - m_writeFrame);
		std::memcpy(m_storage.data() + m_writeFrame * m_bytesPerFrame, src, first * m_bytesPerFrame);
		if (count > first)
		{
			const size_t second = count - first;
			std::memcpy(m_storage.data(), src + first * m_bytesPerFrame, second * m_bytesPerFrame);
		}
		m_writeFrame = (m_writeFrame + count) % m_capacityFrames;
		m_sizeFrames += count;
	}

	void ReadFrames(uint8_t* dst, size_t count) noexcept
	{
		const size_t first = std::min(count, m_capacityFrames - m_readFrame);
		std::memcpy(dst, m_storage.data() + m_readFrame * m_bytesPerFrame, first * m_bytesPerFrame);
		if (count > first)
		{
			const size_t second = count - first;
			std::memcpy(dst + first * m_bytesPerFrame, m_storage.data(), second * m_bytesPerFrame);
		}
		m_readFrame = (m_readFrame + count) % m_capacityFrames;
		m_sizeFrames -= count;
	}

	uint32_t m_sampleRate = 48000;
	uint32_t m_channels = 2;
	uint32_t m_samplesPerBlock = 576;
	uint32_t m_bitsPerSample = 16;
	uint32_t m_bytesPerSample = 2;
	uint32_t m_bytesPerFrame = 4;
	uint32_t m_capacityBlocks = 24;
	size_t m_capacityFrames = 0;
	std::vector<uint8_t> m_storage;

	size_t m_readFrame = 0;
	size_t m_writeFrame = 0;
	size_t m_sizeFrames = 0;
	std::atomic<size_t> m_bufferedFramesAtomic{0};

	std::array<size_t, kPullWindowSize> m_recentPulls{};
	size_t m_pullWindowIdx = 0;
	double m_postPullAvgFrames = 0.0;
	bool m_postPullAvgInit = false;
	size_t m_sustainedSurplusFrames = 0;

	bool m_hasOutput = false;
	bool m_inUnderrun = false;
	bool m_pendingCrossfade = false;
	bool m_hasDiscontinuitySeam = false;
	size_t m_discontinuityFramesAhead = 0;
	uint32_t m_crossfadeTotal = 0;
	uint32_t m_crossfadeRem = 0;
	uint32_t m_underrunFadeTotal = 0;
	uint32_t m_underrunFadeRem = 0;
	std::array<int16_t, kMaxChannels> m_lastOut{};
	std::array<int16_t, kMaxChannels> m_crossfadeFrom{};
	std::array<int16_t, kMaxChannels> m_underrunStart{};

	Stats m_stats{};
};
