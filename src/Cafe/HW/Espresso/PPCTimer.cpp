#include "Cafe/HW/Espresso/Const.h"
#include "config/ActiveSettings.h"
#include "util/helpers/fspinlock.h"
#include "util/highresolutiontimer/HighResolutionTimer.h"
#include "Common/cpu_features.h"

#include <algorithm>
#include <atomic>

#if defined(ARCH_X86_64)
#include <immintrin.h>
#pragma intrinsic(__rdtsc)
#endif

uint64 _rdtscLastMeasure = 0;
std::atomic<uint64> _rdtscFrequency{ 0 };

struct uint128_t
{
	uint64 low;
	uint64 high;
};

static_assert(sizeof(uint128_t) == 16);

uint128_t _rdtscAcc{};

uint64 muldiv64(uint64 a, uint64 b, uint64 d)
{
	uint64 diva = a / d;
	uint64 moda = a % d;
	uint64 divb = b / d;
	uint64 modb = b % d;
	return diva * b + moda * divb + moda * modb / d;
}

static void PPCTimer_sampleTscAndHrt(uint64& outTsc, HRTick& outTick)
{
	// Bracket each HighResolutionTimer read with two TSC reads and retain the
	// tightest pair so OS thread preemption cannot skew the calibration window.
	uint64 bestSpan = ~uint64{ 0 };
	uint64 bestTsc = 0;
	HRTick bestTick = 0;
	for (int attempt = 0; attempt < 8; ++attempt)
	{
		_mm_mfence();
		const uint64 t0 = __rdtsc();
		const HRTick hrt = HighResolutionTimer::now().getTick();
		_mm_mfence();
		const uint64 t1 = __rdtsc();
		const uint64 span = (t1 >= t0) ? (t1 - t0) : (~uint64{ 0 });
		if (attempt == 0 || span < bestSpan)
		{
			bestSpan = span;
			bestTsc = (t1 >= t0) ? (t0 + (span >> 1)) : t0;
			bestTick = hrt;
		}
	}
	outTsc = bestTsc;
	outTick = bestTick;
}

uint64 PPCTimer_estimateRDTSCFrequency()
{
    #if defined(ARCH_X86_64)
	if (!g_CPUFeatures.x86.invariant_tsc)
		cemuLog_log(LogType::Force, "Invariant TSC not supported");
    #endif

	// Calibrate over 100 ms using HighResolutionTimer (10 MHz QPC on Windows ->
	// >= 1,000,000 ticks -> <= 1 ppm quantization error; 1 GHz monotonic raw on
	// Linux/macOS -> <= 0.01 ppm) instead of sleeping 3,000 ms on GetTickCount().
	const uint64 targetFreq = std::max<uint64>(1, HighResolutionTimer::getFrequency());
	const uint64 targetTicks = std::max<uint64>(1, targetFreq / 10ULL); // 100 ms

	uint64 tscStart = 0;
	HRTick startTick = 0;
	PPCTimer_sampleTscAndHrt(tscStart, startTick);

	while ((HighResolutionTimer::now().getTick() - startTick) < targetTicks)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}

	uint64 tscEnd = 0;
	HRTick stopTick = 0;
	PPCTimer_sampleTscAndHrt(tscEnd, stopTick);

	// derive frequency approximation from measured time difference
	const uint64 tsc_diff = (tscEnd > tscStart) ? (tscEnd - tscStart) : 1;
	uint64 hrtFreq = targetFreq;
	const uint64 rawHrtDiff = (stopTick > startTick) ? HighResolutionTimer::getTimeDiffEx(startTick, stopTick, hrtFreq) : 1;
	const uint64 hrtDiff = std::max<uint64>(1, rawHrtDiff);
	const uint64 tsc_freq = muldiv64(tsc_diff, std::max<uint64>(1, hrtFreq), hrtDiff);

	return std::max<uint64>(1, tsc_freq);
}

int PPCTimer_initThread()
{
	_rdtscFrequency.store(PPCTimer_estimateRDTSCFrequency(), std::memory_order_release);
	return 0;
}

void PPCTimer_init()
{
	std::thread t(PPCTimer_initThread);
	t.detach();
	_rdtscLastMeasure = __rdtsc();
}

uint64 _tickSummary = 0;

void PPCTimer_start()
{
	_rdtscLastMeasure = __rdtsc();
	_tickSummary = 0;
}

uint64 PPCTimer_getRawTsc()
{
	return __rdtsc();
}

uint64 PPCTimer_microsecondsToTsc(uint64 us)
{
	return (us * _rdtscFrequency.load(std::memory_order_relaxed)) / 1000000ULL;
}

uint64 PPCTimer_tscToMicroseconds(uint64 us)
{
	uint128_t r{};
	r.low = _umul128(us, 1000000ULL, &r.high);

	uint64 remainder;
	const uint64 microseconds = _udiv128(r.high, r.low, _rdtscFrequency.load(std::memory_order_relaxed), &remainder);

	return microseconds;
}

bool PPCTimer_isReady()
{
	return _rdtscFrequency.load(std::memory_order_acquire) != 0;
}

void PPCTimer_waitForInit()
{
	while (!PPCTimer_isReady()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

FSpinlock sTimerSpinlock;

void PPCTimer_syncFromVirtualCycles(uint64 virtualCycles)
{
	sTimerSpinlock.lock();
	_mm_mfence();
	_rdtscLastMeasure = __rdtsc();
	_rdtscAcc = { 0, 0 };
	_tickSummary = virtualCycles;
	sTimerSpinlock.unlock();
}

// thread safe
uint64 PPCTimer_getFromRDTSC()
{
	sTimerSpinlock.lock();
	_mm_mfence();
	uint64 rdtscCurrentMeasure = __rdtsc();
	uint64 rdtscDif = rdtscCurrentMeasure - _rdtscLastMeasure;
	// optimized max(rdtscDif, 0) without conditionals
	rdtscDif = rdtscDif & ~(uint64)((sint64)rdtscDif >> 63);

	uint128_t diff{};
	diff.low = _umul128(rdtscDif, Espresso::CORE_CLOCK, &diff.high);

	if(rdtscCurrentMeasure > _rdtscLastMeasure)
		_rdtscLastMeasure = rdtscCurrentMeasure; // only travel forward in time

	uint8 c = 0;
	#if BOOST_OS_WINDOWS
	c = _addcarry_u64(c, _rdtscAcc.low, diff.low, &_rdtscAcc.low);
	_addcarry_u64(c, _rdtscAcc.high, diff.high, &_rdtscAcc.high);
	#else
	// requires casting because of long / long long nonesense
	c = _addcarry_u64(c, _rdtscAcc.low, diff.low, (unsigned long long*)&_rdtscAcc.low);
	_addcarry_u64(c, _rdtscAcc.high, diff.high, (unsigned long long*)&_rdtscAcc.high);
	#endif

	uint64 remainder;
	uint64 elapsedTick = _udiv128(_rdtscAcc.high, _rdtscAcc.low, _rdtscFrequency.load(std::memory_order_relaxed), &remainder);

	_rdtscAcc.low = remainder;
	_rdtscAcc.high = 0;

	// timer scaling
	elapsedTick <<= 3ull; // *8
	uint8 timerShiftFactor = ActiveSettings::GetTimerShiftFactor();
	elapsedTick >>= timerShiftFactor;

	_tickSummary += elapsedTick;

	sTimerSpinlock.unlock();
	return _tickSummary;
}
