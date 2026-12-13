#pragma once

namespace coreinit
{
	extern bool g_singleThreadSchedulerBypass;
	extern thread_local sint32 s_schedulerLockCount;
	extern thread_local bool t_isSingleCoreSchedThread;

	void SetSingleThreadSchedulerBypass(bool enabled);
	void SetCurrentThreadIsSingleCoreSched(bool isSched);
}

void __OSLockSchedulerSlow(void* obj = nullptr);
bool __OSTryLockSchedulerSlow(void* obj = nullptr);
void __OSUnlockSchedulerSlow(void* obj = nullptr);

inline void __OSLockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::t_isSingleCoreSchedThread) [[likely]]
	{
		coreinit::s_schedulerLockCount++;
		return;
	}
	__OSLockSchedulerSlow(obj);
}

inline bool __OSHasSchedulerLock()
{
	return coreinit::s_schedulerLockCount > 0;
}

inline bool __OSTryLockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::t_isSingleCoreSchedThread) [[likely]]
	{
		coreinit::s_schedulerLockCount++;
		return true;
	}
	return __OSTryLockSchedulerSlow(obj);
}

inline void __OSUnlockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass && coreinit::t_isSingleCoreSchedThread) [[likely]]
	{
		coreinit::s_schedulerLockCount--;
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