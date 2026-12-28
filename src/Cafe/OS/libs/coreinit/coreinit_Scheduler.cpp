#include "Cafe/OS/common/OSCommon.h"
#include "coreinit_Scheduler.h"
#include "coreinit_Thread.h"

namespace coreinit
{
	bool g_singleThreadSchedulerBypass = false;

#if BOOST_OS_WINDOWS
	namespace
	{
		DWORD GetSchedulerLockCountTlsSlot() noexcept
		{
			static const DWORD s_slot = ::TlsAlloc();
			return s_slot;
		}

		DWORD GetSingleCoreSchedTlsSlot() noexcept
		{
			static const DWORD s_slot = ::TlsAlloc();
			return s_slot;
		}
	}

	TLS_WORKAROUND_NOINLINE bool IsCurrentThreadSingleCoreSched() noexcept
	{
		return ::TlsGetValue(GetSingleCoreSchedTlsSlot()) != nullptr;
	}

	TLS_WORKAROUND_NOINLINE sint32 GetSchedulerLockCount() noexcept
	{
		return static_cast<sint32>(reinterpret_cast<intptr_t>(::TlsGetValue(GetSchedulerLockCountTlsSlot())));
	}

	TLS_WORKAROUND_NOINLINE void AdjustSchedulerLockCount(sint32 delta) noexcept
	{
		const DWORD slot = GetSchedulerLockCountTlsSlot();
		const sint32 next = static_cast<sint32>(reinterpret_cast<intptr_t>(::TlsGetValue(slot))) + delta;
		::TlsSetValue(slot, reinterpret_cast<void*>(static_cast<intptr_t>(next)));
	}

	void SetSingleThreadSchedulerBypass(bool enabled)
	{
		cemu_assert_debug(GetSchedulerLockCount() == 0);
		g_singleThreadSchedulerBypass = enabled && !__CemuIsParallelCore2();
	}

	TLS_WORKAROUND_NOINLINE void SetCurrentThreadIsSingleCoreSched(bool isSched)
	{
		::TlsSetValue(GetSingleCoreSchedTlsSlot(), reinterpret_cast<void*>(static_cast<uintptr_t>(isSched ? 1u : 0u)));
	}
#else
	thread_local sint32 s_schedulerLockCount = 0;
	thread_local bool t_isSingleCoreSchedThread = false;

	void SetSingleThreadSchedulerBypass(bool enabled)
	{
		cemu_assert_debug(s_schedulerLockCount == 0);
		g_singleThreadSchedulerBypass = enabled && !__CemuIsParallelCore2();
	}

	void SetCurrentThreadIsSingleCoreSched(bool isSched)
	{
		t_isSingleCoreSchedThread = isSched;
	}
#endif
}

#if BOOST_OS_WINDOWS
#include <synchapi.h>
CRITICAL_SECTION s_csSchedulerLock;
#else
#include <pthread.h>
pthread_mutex_t s_ptmSchedulerLock;
#endif

void __OSLockSchedulerSlow(void* obj)
{
#if BOOST_OS_WINDOWS
	EnterCriticalSection(&s_csSchedulerLock);
#else
	pthread_mutex_lock(&s_ptmSchedulerLock);
#endif
	coreinit::AdjustSchedulerLockCount(1);
	cemu_assert_debug(coreinit::GetSchedulerLockCount() <= 1); // >= 2 should not happen. Scheduler lock does not allow recursion
}

bool __OSTryLockSchedulerSlow(void* obj)
{
	bool r;
#if BOOST_OS_WINDOWS
	r = TryEnterCriticalSection(&s_csSchedulerLock);
#else
	r = pthread_mutex_trylock(&s_ptmSchedulerLock) == 0;
#endif
	if (r)
	{
		coreinit::AdjustSchedulerLockCount(1);
		return true;
	}
	return false;
}

void __OSUnlockSchedulerSlow(void* obj)
{
	coreinit::AdjustSchedulerLockCount(-1);
	cemu_assert_debug(coreinit::GetSchedulerLockCount() >= 0);
#if BOOST_OS_WINDOWS
	LeaveCriticalSection(&s_csSchedulerLock);
#else
	pthread_mutex_unlock(&s_ptmSchedulerLock);
#endif
}

static void __OSLockSchedulerExport(void* obj)
{
	__OSLockScheduler(obj);
}

static void __OSUnlockSchedulerExport(void* obj)
{
	__OSUnlockScheduler(obj);
}

namespace coreinit
{
	uint32 OSIsInterruptEnabled()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;

		return hCPU->coreInterruptMask;
	}

	// disables interrupts and scheduling
	uint32 OSDisableInterrupts()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		if (hCPU->coreInterruptMask != 0)
		{
			// we have no efficient method to turn off scheduling completely, so instead we just increase the remaining cycles
			if (hCPU->remainingCycles >= 0x40000000)
				cemuLog_log(LogType::Force, "OSDisableInterrupts(): Warning - Interrupts already disabled but the mask was still set? remCycles {:08x} LR {:08x}", hCPU->remainingCycles, hCPU->spr.LR);
			hCPU->remainingCycles += 0x40000000;
		}
		hCPU->coreInterruptMask = 0;
		return prevInterruptMask;
	}

	uint32 OSRestoreInterrupts(uint32 interruptMask)
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (hCPU == nullptr)
			return 0;
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		if (hCPU->coreInterruptMask == 0 && interruptMask != 0)
		{
			hCPU->remainingCycles -= 0x40000000;
		}
		hCPU->coreInterruptMask = interruptMask;
		return prevInterruptMask;
	}

	uint32 OSEnableInterrupts()
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		uint32 prevInterruptMask = hCPU->coreInterruptMask;
		OSRestoreInterrupts(1);
		return prevInterruptMask;
	}

	void InitializeSchedulerLock()
	{
#if BOOST_OS_WINDOWS
		InitializeCriticalSection(&s_csSchedulerLock);
#else
		pthread_mutexattr_t ma;
		pthread_mutexattr_init(&ma);
		pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
		pthread_mutex_init(&s_ptmSchedulerLock, &ma);
#endif
		cafeExportRegisterFunc(__OSLockSchedulerExport, "coreinit", "__OSLockScheduler", LogType::Placeholder);
		cafeExportRegisterFunc(__OSUnlockSchedulerExport, "coreinit", "__OSUnlockScheduler", LogType::Placeholder);

		cafeExportRegister("coreinit", OSDisableInterrupts, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSEnableInterrupts, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSRestoreInterrupts, LogType::CoreinitThread);
	}
};
