#pragma once

namespace coreinit
{
	extern bool g_singleThreadSchedulerBypass;
#if !BOOST_OS_WINDOWS
	extern thread_local sint32 s_schedulerLockCount;
	extern thread_local bool t_isSingleCoreSchedThread;
#endif

	void SetSingleThreadSchedulerBypass(bool enabled);
	void SetCurrentThreadIsSingleCoreSched(bool isSched);

#if BOOST_OS_WINDOWS
	bool IsCurrentThreadSingleCoreSched() noexcept;
	sint32 GetSchedulerLockCount() noexcept;
	void AdjustSchedulerLockCount(sint32 delta) noexcept;
#else
	inline bool IsCurrentThreadSingleCoreSched() noexcept { return t_isSingleCoreSchedThread; }
	inline sint32 GetSchedulerLockCount() noexcept { return s_schedulerLockCount; }
	inline void AdjustSchedulerLockCount(sint32 delta) noexcept { s_schedulerLockCount += delta; }
#endif
}

void __OSLockSchedulerSlow(void* obj = nullptr);
bool __OSTryLockSchedulerSlow(void* obj = nullptr);
void __OSUnlockSchedulerSlow(void* obj = nullptr);

inline void __OSLockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
	{
		coreinit::AdjustSchedulerLockCount(1);
		return;
	}
	__OSLockSchedulerSlow(obj);
}

inline bool __OSHasSchedulerLock()
{
	return coreinit::GetSchedulerLockCount() > 0;
}

inline bool __OSTryLockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
	{
		coreinit::AdjustSchedulerLockCount(1);
		return true;
	}
	return __OSTryLockSchedulerSlow(obj);
}

inline void __OSUnlockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
	{
		coreinit::AdjustSchedulerLockCount(-1);
		return;
	}
	__OSUnlockSchedulerSlow(obj);
}

namespace coreinit
{
	uint32 OSIsInterruptEnabled();
	uint32 OSDisableInterrupts();
	uint32 OSRestoreInterrupts(uint32 interruptMask);
	uint32 OSEnableInterrupts();

	void InitializeSchedulerLock();
}