#pragma once

#include <atomic>

namespace coreinit
{
	extern std::atomic<bool> g_singleThreadSchedulerBypass;

	void SetSingleThreadSchedulerBypass(bool enabled);
	void SetCurrentThreadIsSingleCoreSched(bool isSched);
	bool IsCurrentThreadSingleCoreSched();
	sint32 GetSchedulerLockCount();
	void AdjustSchedulerLockCount(sint32 delta);
}

void __OSLockSchedulerSlow(void* obj = nullptr);
bool __OSTryLockSchedulerSlow(void* obj = nullptr);
void __OSUnlockSchedulerSlow(void* obj = nullptr);

inline void __OSLockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass.load(std::memory_order_acquire) && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
	{
		coreinit::AdjustSchedulerLockCount(+1);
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
	if (coreinit::g_singleThreadSchedulerBypass.load(std::memory_order_acquire) && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
	{
		coreinit::AdjustSchedulerLockCount(+1);
		return true;
	}
	return __OSTryLockSchedulerSlow(obj);
}

inline void __OSUnlockScheduler(void* obj = nullptr)
{
	if (coreinit::g_singleThreadSchedulerBypass.load(std::memory_order_acquire) && coreinit::IsCurrentThreadSingleCoreSched()) [[likely]]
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