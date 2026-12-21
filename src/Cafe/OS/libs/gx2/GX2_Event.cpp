#include "Cafe/OS/common/OSCommon.h"
#include "GX2_Command.h"
#include "GX2_Event.h"
#include "Cafe/HW/Latte/Core/LattePM4.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "GX2.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "config/ActiveSettings.h"
#include "util/helpers/ConcurrentQueue.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/GameProfile/GameProfile.h"
#include <cstring>
#include <cstdlib>

namespace GX2
{
	CafeStaticVar<coreinit::OSThreadQueue> g_vsyncThreadQueue{s_gx2StaticData};
	CafeStaticVar<coreinit::OSThreadQueue> g_flipThreadQueue{s_gx2StaticData};

	void GX2SetGPUFence(uint32be* fencePtr, uint32 mask, uint32 compareOp, uint32 compareValue)
	{
		if (GX2TrySkipCmdWrite(7, 7))
			return;
		GX2ReserveCmdSpace(7);
		uint8 compareOpTable[] = { 0x7,0x1,0x3,0x2,0x6,0x4,0x5,0x0 };
		gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_WAIT_REG_MEM, 6));
		gx2WriteGather_submitU32AsBE((uint32)(compareOpTable[compareOp & 7]) | 0x10); // compare operand + memory select (0x10)
		gx2WriteGather_submitU32AsBE(memory_virtualToPhysical(memory_getVirtualOffsetFromPointer(fencePtr)) | 2); // physical address + type size flag(?)
		gx2WriteGather_submitU32AsBE(0); // ukn, always set to 0
		gx2WriteGather_submitU32AsBE(compareValue); // fence value
		gx2WriteGather_submitU32AsBE(mask); // fence mask
		gx2WriteGather_submitU32AsBE(0xA); // unknown purpose
	}

	enum class GX2PipeEventType : uint32
	{
		TOP = 0,
		BOTTOM = 1,
		BOTTOM_AFTER_FLUSH = 2
	};

	void GX2SubmitUserTimeStamp(uint64* timestampOut, uint64 value, GX2PipeEventType eventType, uint32 triggerInterrupt)
	{
		if (Rollback::IsActive())
		{
			uint32 valHigh = (uint32)(value >> 32);
			uint32 valLow = (uint32)(value & 0xffffffff);
			if (timestampOut)
			{
				uint32be* p32 = reinterpret_cast<uint32be*>(timestampOut);
				p32[0] = valLow;
				p32[1] = valHigh;
			}
			if (triggerInterrupt != 0)
			{
				if (eventType == GX2PipeEventType::TOP)
					__GX2NotifyEvent(GX2CallbackEventType::TIMESTAMP_TOP);
				else
					__GX2NotifyEvent(GX2CallbackEventType::TIMESTAMP_BOTTOM);
			}
			return;
		}

		GX2ReserveCmdSpace(11);

		MPTR physTimestampAddr = memory_virtualToPhysical(memory_getVirtualOffsetFromPointer(timestampOut));
		uint32 valHigh = (uint32)(value >> 32);
		uint32 valLow = (uint32)(value & 0xffffffff);

		if (eventType == GX2PipeEventType::TOP)
		{
			// write when on top of pipe
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
			gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
			gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
			gx2WriteGather_submitU32AsBE(valLow); // low
			gx2WriteGather_submitU32AsBE(valHigh); // high
			if (triggerInterrupt != 0)
			{
				// top callback
				gx2WriteGather_submitU32AsBE(0x0000304A);
				gx2WriteGather_submitU32AsBE(0x40000000);
			}
		}
		else if (eventType == GX2PipeEventType::BOTTOM_AFTER_FLUSH)
		{
			// write when on bottom of pipe
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
			gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
			gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
			gx2WriteGather_submitU32AsBE(valLow); // low
			gx2WriteGather_submitU32AsBE(valHigh); // high
			// trigger CB
			if (triggerInterrupt != 0)
			{
				// bottom callback
				// todo -> Fix this
				gx2WriteGather_submitU32AsBE(0x0000304B); // hax -> This event is handled differently and uses a different packet?
				gx2WriteGather_submitU32AsBE(0x40000000);
				// trigger bottom of pipe callback
				// used by Mario & Sonic Rio
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_BOTTOM_OF_PIPE_CB, 3));
				gx2WriteGather_submitU32AsBE(physTimestampAddr);
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
		}
		else if (eventType == GX2PipeEventType::BOTTOM)
		{
			// fix this
			// write timestamp when on bottom of pipe
			if (triggerInterrupt != 0)
			{
				// write value and trigger CB
				// todo: Use correct packet
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_BOTTOM_OF_PIPE_CB, 3));
				gx2WriteGather_submitU32AsBE(physTimestampAddr);
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
			else
			{
				// write value but don't trigger CB
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
				gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
				gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
		}
		else
		{
			cemu_assert_debug(false);
		}
	}

	struct GX2EventFunc
	{
		MEMPTR<void> callbackFuncPtr;
		MEMPTR<void> userData;
	}s_eventCallback[GX2CallbackEventTypeCount]{};

	void GX2SetEventCallback(GX2CallbackEventType eventType, void* callbackFuncPtr, void* userData)
	{
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemuLog_log(LogType::Force, "GX2SetEventCallback(): Unknown eventType");
			return;
		}
		s_eventCallback[(size_t)eventType].callbackFuncPtr = callbackFuncPtr;
		s_eventCallback[(size_t)eventType].userData = userData;
	}

	void GX2GetEventCallback(GX2CallbackEventType eventType, MEMPTR<void>* callbackFuncPtrOut, MEMPTR<void>* userDataOut)
	{
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemuLog_log(LogType::Force, "GX2GetEventCallback(): Unknown eventType");
			return;
		}
		if (callbackFuncPtrOut)
			*callbackFuncPtrOut = s_eventCallback[(size_t)eventType].callbackFuncPtr;
		if (userDataOut)
			*userDataOut = s_eventCallback[(size_t)eventType].userData;
	}

	// event callback thread
	bool s_callbackThreadLaunched{};
	CafeStaticVar<OSThread_t> s_eventCallbackThread{s_gx2StaticData};
	CafeStaticVar<uint8, 0x2000> s_eventCallbackThreadStack{s_gx2StaticData};
	CafeStaticVar<char, 64> s_eventCallbackThreadName{s_gx2StaticData};
	// event callback queue
	struct GX2EventQueueEntry
	{
		GX2EventQueueEntry() {};
		GX2EventQueueEntry(GX2CallbackEventType eventType) : eventType(eventType) {};
		GX2CallbackEventType eventType{(GX2CallbackEventType)-1};
	};

	CafeStaticVar<coreinit::OSSemaphore> s_eventCbQueueSemaphore{s_gx2StaticData};
	ConcurrentQueue<GX2EventQueueEntry> s_eventCbQueue;

	void __GX2NotifyEvent(GX2CallbackEventType eventType)
	{
		if (!g_vsyncThreadQueue.IsAllocated())
			return;
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemu_assert_debug(false);
			return;
		}
		if (s_eventCallback[(size_t)eventType].callbackFuncPtr)
		{
			s_eventCbQueue.push(eventType);
			coreinit::OSSignalSemaphore(s_eventCbQueueSemaphore);
		}
		// wake up threads that are waiting for VSYNC or FLIP event
		if (eventType == GX2CallbackEventType::VSYNC)
		{
			__OSLockScheduler();
			g_vsyncThreadQueue->wakeupEntireWaitQueue(false);
			__OSUnlockScheduler();
		}
		else if (eventType == GX2CallbackEventType::FLIP)
		{
			__OSLockScheduler();
			g_flipThreadQueue->wakeupEntireWaitQueue(false);
			__OSUnlockScheduler();
		}
	}

	void __GX2CallbackThread(PPCInterpreter_t* hCPU)
	{
		while (coreinit::OSWaitSemaphore(s_eventCbQueueSemaphore))
		{
			GX2EventQueueEntry entry;
			if (!s_eventCbQueue.try_pop(entry))
				continue;
			if(!s_eventCallback[(size_t)entry.eventType].callbackFuncPtr)
				continue;
			PPCCoreCallback(s_eventCallback[(size_t)entry.eventType].callbackFuncPtr, (sint32)entry.eventType, s_eventCallback[(size_t)entry.eventType].userData);
		}
		osLib_returnFromFunction(hCPU, 0);
	}

	// Early swap (latency hack, enabled per title via the game profile option [Graphics] earlySwap = true).
	// Some games (e.g. Smash 4) wait for vsync right *before* calling GX2SwapScanBuffers, so every finished frame
	// sits idle for most of a refresh before Cemu gets to present it. With early swap the swap goes out immediately
	// and the vsync wait is performed right *after* it instead; the thread's next GX2WaitForVsync() is then already
	// "paid for" and returns at once. The guest still sees exactly one vsync per swap, so its pacing is unchanged.
	// Changes guest timing, so all rollback netplay peers must agree on it (checked in the session handshake).
	// CEMU_EARLY_SWAP=0/1 overrides the game profile.
	static MPTR s_prepaidVsyncThread = MPTR_NULL;

	// Loop-top pacing (set by a game-specific main loop patch): the game's main thread waits for vsync itself
	// right before reading input. Each swap requested by that loop bumps a counter in guest memory; the swap thread
	// then skips its pre-swap vsync wait (it would hold up rendering). Swaps from anywhere else stay vsync paced.
	// The guest counter is only ever written by guest code; the host just remembers how far it consumed it
	static MPTR s_loopTopToken = MPTR_NULL;
	static uint32 s_loopTopConsumed = 0;
	static MPTR s_swapThread = MPTR_NULL;
	static bool s_loopTopSwapPending = false; // the swap thread skipped its vsync wait for a loop-top paced swap
	void SetLoopTopPacing(MPTR swapTokenAddr) { s_loopTopToken = swapTokenAddr; }
	bool LoopTopPacingEnabled() { return s_loopTopToken != MPTR_NULL; }
	bool ConsumeLoopTopSwap()
	{
		s_swapThread = memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread());
		const bool r = s_loopTopSwapPending;
		s_loopTopSwapPending = false;
		return r;
	}

	bool EarlySwapEnabled()
	{
		static const int s_envOverride = [] {
			const char* e = std::getenv("CEMU_EARLY_SWAP");
			if (!e || !e[0])
				return -1;
			return e[0] != '0' ? 1 : 0;
		}();
		if (s_envOverride >= 0)
			return s_envOverride != 0;
		return g_current_game_profile && g_current_game_profile->GetEarlySwap();
	}

	void GX2WaitForVsyncAfterSwap()
	{
		__OSLockScheduler();
		g_vsyncThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
		__OSUnlockScheduler();
		s_prepaidVsyncThread = memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread());
	}

	void GX2WaitForVsync()
	{
		if (s_loopTopToken != MPTR_NULL && s_swapThread != MPTR_NULL && s_swapThread == memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread()) && memory_readU32(s_loopTopToken) != s_loopTopConsumed)
		{
			s_loopTopConsumed = memory_readU32(s_loopTopToken);
			s_loopTopSwapPending = true;
			s_prepaidVsyncThread = MPTR_NULL;
			return;
		}
		if (s_prepaidVsyncThread != MPTR_NULL && s_prepaidVsyncThread == memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread()))
		{
			s_prepaidVsyncThread = MPTR_NULL;
			return;
		}
		__OSLockScheduler();
		g_vsyncThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
		__OSUnlockScheduler();
		// loop-top paced main thread: if the swap thread has not even picked up the frame requested before this
		// wait, it is a whole frame behind (a finished frame is queued behind a pending flip). Skip a vsync to drain
		// that queue instead of carrying the extra frame of latency forever
		if (s_loopTopToken != MPTR_NULL && s_swapThread != MPTR_NULL && s_swapThread != memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread()) && memory_readU32(s_loopTopToken) != s_loopTopConsumed)
		{
			__OSLockScheduler();
			g_vsyncThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
			__OSUnlockScheduler();
		}
	}

	void GX2WaitForFlip()
	{
		if ((sint32)(_swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) == _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE)))
			return; // dont wait if no flip is requested
		__OSLockScheduler();
		g_flipThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
		__OSUnlockScheduler();
	}

	bool GX2DrawDone()
	{
		if (Rollback::ShouldSkipRenderOnResim())
		{
			// Flush any pending command buffer (advances deterministic fake retire marker without
			// submitting to Vulkan/OpenGL) and sync retired timestamp to last submitted immediately.
			GX2Command_Flush(0x100, true);
			const uint64 ts = GX2GetLastSubmittedTimeStamp();
			TCL::Rollback_SyncRetireMarkerToSubmitted(ts);
			Rollback::RecordResimGx2DrawDoneFastReturn();
			return true;
		}
		// optional force full sync (texture readback and occlusion queries)
		bool forceFullSync = false;
		if (g_renderer && g_renderer->GetType() == RendererAPI::Vulkan)
			forceFullSync = true;
		if (forceFullSync || ActiveSettings::WaitForGX2DrawDoneEnabled())
		{
			GX2ReserveCmdSpace(2);
			// write PM4 command
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_SYNC_ASYNC_OPERATIONS, 1));
			gx2WriteGather_submitU32AsBE(0x00000000); // unused
		}
		// flush pipeline
		GX2Command_Flush(0x100, true);

		uint64 ts = GX2GetLastSubmittedTimeStamp();
		return GX2WaitTimeStamp(ts);
	}

	void GX2Init_event()
	{
		// clear queue

		// launch event callback thread
		if (s_callbackThreadLaunched)
			return;
		s_callbackThreadLaunched = true;
		strcpy(s_eventCallbackThreadName.GetPtr(), "GX2 event callback");
		coreinit::OSCreateThreadType(s_eventCallbackThread, PPCInterpreter_makeCallableExportDepr(__GX2CallbackThread), 0, nullptr, (uint8*)s_eventCallbackThreadStack.GetPtr() + s_eventCallbackThreadStack.GetByteSize(), (sint32)s_eventCallbackThreadStack.GetByteSize(), 16, OSThread_t::ATTR_DETACHED, OSThread_t::THREAD_TYPE::TYPE_IO);
		coreinit::OSSetThreadName(s_eventCallbackThread, s_eventCallbackThreadName);
		coreinit::OSResumeThread(s_eventCallbackThread);
	}

	void GX2EventInit()
	{
		cafeExportRegister("gx2", GX2SetGPUFence, LogType::GX2);
		cafeExportRegister("gx2", GX2SubmitUserTimeStamp, LogType::GX2);

		cafeExportRegister("gx2", GX2SetEventCallback, LogType::GX2);
		cafeExportRegister("gx2", GX2GetEventCallback, LogType::GX2);

		cafeExportRegister("gx2", GX2WaitForVsync, LogType::GX2);
		cafeExportRegister("gx2", GX2WaitForFlip, LogType::GX2);
		cafeExportRegister("gx2", GX2DrawDone, LogType::GX2);

		coreinit::OSInitThreadQueue(g_vsyncThreadQueue.GetPtr());
		coreinit::OSInitThreadQueue(g_flipThreadQueue.GetPtr());

		coreinit::OSInitSemaphore(s_eventCbQueueSemaphore, 0);
	}

    void GX2EventResetToDefaultState()
    {
        s_eventCbQueue.clear();
        s_callbackThreadLaunched = false;
        s_prepaidVsyncThread = MPTR_NULL;
        s_swapThread = MPTR_NULL;
        s_loopTopSwapPending = false;
        s_loopTopConsumed = s_loopTopToken != MPTR_NULL ? memory_readU32(s_loopTopToken) : 0;
        for(auto& it : s_eventCallback)
        {
            it.callbackFuncPtr = nullptr;
            it.userData = nullptr;
        }
    }

	void Rollback_CaptureEventState(std::vector<uint8_t>& out)
	{
		// Drain and re-push s_eventCbQueue so we capture its exact FIFO contents.
		std::vector<GX2EventQueueEntry> entries;
		GX2EventQueueEntry e;
		while (s_eventCbQueue.try_pop(e))
			entries.push_back(e);
		for (const auto& item : entries)
			s_eventCbQueue.push(item);

		const uint32_t count = (uint32_t)entries.size();
		const size_t base = out.size();
		const size_t bytes = sizeof(s_eventCallback) + sizeof(uint32_t) + count * sizeof(uint32_t);
		out.resize(base + bytes);
		uint8_t* dst = out.data() + base;
		std::memcpy(dst, s_eventCallback, sizeof(s_eventCallback));
		dst += sizeof(s_eventCallback);
		std::memcpy(dst, &count, sizeof(uint32_t));
		dst += sizeof(uint32_t);
		for (const auto& item : entries)
		{
			uint32_t ev = (uint32_t)item.eventType;
			std::memcpy(dst, &ev, sizeof(uint32_t));
			dst += sizeof(uint32_t);
		}
		const uint32_t prepaid = s_prepaidVsyncThread;
		out.insert(out.end(), (const uint8_t*)&prepaid, (const uint8_t*)&prepaid + sizeof(prepaid));
		const uint32_t loopTop[3] = { s_loopTopSwapPending ? 1u : 0u, s_loopTopConsumed, s_swapThread };
		out.insert(out.end(), (const uint8_t*)loopTop, (const uint8_t*)loopTop + sizeof(loopTop));
	}

	void Rollback_RestoreEventState(const uint8_t*& p, const uint8_t* end)
	{
		if ((size_t)(end - p) < sizeof(s_eventCallback) + sizeof(uint32_t))
			return;
		std::memcpy(s_eventCallback, p, sizeof(s_eventCallback));
		p += sizeof(s_eventCallback);
		uint32_t count = 0;
		std::memcpy(&count, p, sizeof(uint32_t));
		p += sizeof(uint32_t);
		s_eventCbQueue.clear();
		for (uint32_t i = 0; i < count && (size_t)(end - p) >= sizeof(uint32_t); ++i)
		{
			uint32_t ev = 0;
			std::memcpy(&ev, p, sizeof(uint32_t));
			p += sizeof(uint32_t);
			s_eventCbQueue.push(GX2EventQueueEntry((GX2CallbackEventType)ev));
		}
		uint32_t prepaid = MPTR_NULL;
		if ((size_t)(end - p) >= sizeof(prepaid))
		{
			std::memcpy(&prepaid, p, sizeof(prepaid));
			p += sizeof(prepaid);
		}
		s_prepaidVsyncThread = prepaid;
		uint32_t loopTop[3] = { 0, 0, MPTR_NULL };
		if ((size_t)(end - p) >= sizeof(loopTop))
		{
			std::memcpy(loopTop, p, sizeof(loopTop));
			p += sizeof(loopTop);
		}
		s_loopTopSwapPending = loopTop[0] != 0;
		s_loopTopConsumed = loopTop[1];
		s_swapThread = loopTop[2];
	}
}
