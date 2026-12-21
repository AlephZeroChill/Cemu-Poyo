#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/TCL/TCL.h"
#include "HW/Latte/Core/LattePM4.h"
#include "OS/libs/coreinit/coreinit_Time.h"
#include "Common/CafeStaticVar.h"
#include "Cafe/Rollback/Rollback.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace
{
	inline void TclCpuPause() noexcept
	{
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
		_mm_pause();
#elif defined(__aarch64__)
		asm volatile("yield" ::: "memory");
#elif defined(_M_ARM64)
		__yield();
#endif
	}
}

namespace TCL
{
	constinit COSStaticData s_rplData;

	CafeStaticVar<coreinit::OSEvent> s_updateRetirementEvent{s_rplData};
	uint64 s_currentRetireMarker = 0;
	std::atomic<uint64> s_hostSubmittedMarker{0}; // strictly monotonic host GPU submission counter (never rewound on rollback)
	std::atomic<uint64> s_hostCompletedMarker{0}; // updated by Latte GPU thread on host-only EOP markers
	std::atomic<uint64> s_hostAbortUntilMarker{0}; // non-zero while RestoreToFrame is aborting an abandoned frame's draws
	std::atomic<bool> s_frameHasGpuGuestWrite{false}; // true if frame submitted a GPU->guest-RAM write (e.g. occlusion query)

	struct TCLStatePPC // mapped into PPC space
	{
		uint64be gpuRetireMarker; // written by GPU
	};

	CafeStaticVar<TCLStatePPC> s_tclStatePPC{s_rplData};

	// called from GPU for timestamp EOP event
	void TCLGPUNotifyNewRetirementTimestamp()
	{
		if (Rollback::IsActive())
			return;
		if (!s_updateRetirementEvent.IsAllocated())
			return;
		// gpuRetireMarker is updated via event eop command
		__OSLockScheduler();
		coreinit::OSSignalEventAllInternal(s_updateRetirementEvent.GetPtr());
		__OSUnlockScheduler();
	}

	void TCLGPUHostRetireMarker(uint64 hostSeq)
	{
		s_hostCompletedMarker.store(hostSeq, std::memory_order_release);
	}

	int TCLTimestamp(TCLTimestampId id, uint64be* timestampOut)
	{
		if (id == TCLTimestampId::TIMESTAMP_LAST_BUFFER_RETIRED)
		{
			if (Rollback::IsActive())
			{
				*timestampOut = s_currentRetireMarker;
				return 0;
			}
			MEMPTR<uint32> b;
			// this is the timestamp of the last buffer that was retired by the GPU
			stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
			*timestampOut = retireTimestamp.load();
			return 0;
		}
		else
		{
			cemuLog_log(LogType::Force, "TCLTimestamp(): Unsupported timestamp ID {}", (uint32)id);
			*timestampOut = 0;
			return 0;
		}
	}

	int TCLWaitTimestamp(TCLTimestampId id, uint64 waitTs, uint64 timeout)
	{
		if (id == TCLTimestampId::TIMESTAMP_LAST_BUFFER_RETIRED)
		{
			while ( true )
			{
				stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
				uint64 currentTimestamp = retireTimestamp.load();
				if (currentTimestamp >= waitTs)
					return 0;
				if (Rollback::ShouldSkipRenderOnResim())
				{
					Rollback_SyncRetireMarkerToSubmitted(waitTs);
					return 0;
				}
				if (Rollback::IsActive())
				{
					std::this_thread::sleep_for(std::chrono::microseconds(25));
					continue;
				}
				coreinit::OSWaitEvent(s_updateRetirementEvent.GetPtr());
			}
		}
		else
		{
			cemuLog_log(LogType::Force, "TCLWaitTimestamp(): Unsupported timestamp ID {}", (uint32)id);
		}
		return 0;
	}

	static constexpr uint32 TCL_RING_BUFFER_SIZE = 4096; // in U32s

	std::atomic<uint32> tclRingBufferA[TCL_RING_BUFFER_SIZE];
	std::atomic<uint32> tclRingBufferA_readIndex{0};
	std::atomic<uint32> tclRingBufferA_writeIndex{0};

	// GPU code calls this to grab the next command word
	bool TCLGPUReadRBWord(uint32& cmdWord)
	{
		uint32 readIndex = tclRingBufferA_readIndex.load(std::memory_order::relaxed);
		uint32 writeIndex = tclRingBufferA_writeIndex.load(std::memory_order::acquire);
		if (readIndex == writeIndex)
			return false;
		cmdWord = tclRingBufferA[readIndex].load(std::memory_order::relaxed);
		tclRingBufferA_readIndex.store((readIndex + 1) % TCL_RING_BUFFER_SIZE, std::memory_order::release);
		return true;
	}

	void TCLWaitForRBSpace(uint32be numU32s)
	{
		uint32 writeIndex = tclRingBufferA_writeIndex.load(std::memory_order::relaxed);
		while (true)
		{
			uint32 readIndex = tclRingBufferA_readIndex.load(std::memory_order::acquire);
			uint32 distance = (readIndex + TCL_RING_BUFFER_SIZE - writeIndex) & (TCL_RING_BUFFER_SIZE - 1);
			if (writeIndex == readIndex) // buffer completely empty
				distance = TCL_RING_BUFFER_SIZE;
			if (distance >= numU32s + 1) // assume distance minus one, because we are never allowed to completely wrap around
				break;
			if (Rollback::IsActive())
			{
				std::this_thread::sleep_for(std::chrono::microseconds(25));
				continue;
			}
			coreinit::OSSleepTicks(coreinit::EspressoTime::ConvertNsToTimerTicks(500000)); // sleep 0.5ms
		}
	}

	// this function assumes that TCLWaitForRBSpace was called and that there is enough space
	void TCLWriteCmd(uint32be* cmd, uint32 cmdLen)
	{
		uint32 writeIndex = tclRingBufferA_writeIndex.load(std::memory_order::relaxed);

		while (cmdLen > 0)
		{
			tclRingBufferA[writeIndex].store(*cmd, std::memory_order::relaxed);
			writeIndex++;
			writeIndex &= (TCL_RING_BUFFER_SIZE - 1);
			cmd++;
			cmdLen--;
		}

		tclRingBufferA_writeIndex.store(writeIndex, std::memory_order::release);
	}

	#define EVENT_TYPE_TS		5

	void TCLSubmitRetireMarker(bool triggerEventInterrupt)
	{
		s_currentRetireMarker++;
		uint32be cmd[6];
		cmd[0] = pm4HeaderType3(IT_EVENT_WRITE_EOP, 5);
		cmd[1] = (4 | (EVENT_TYPE_TS << 8)); // event type (bits 8-15) and event index (bits 0-7).
		if (Rollback::IsActive())
		{
			// Update guest retire marker deterministically on CPU so async GPU execution
			// never races with rollback snapshots; emit a host-only monotonic EOP marker (addr=0).
			if (s_tclStatePPC.IsAllocated())
			{
				stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
				retireTimestamp.store(s_currentRetireMarker);
			}
			const uint64 hostSeq = s_hostSubmittedMarker.fetch_add(1, std::memory_order_acq_rel) + 1;
			cmd[2] = 0; // sentinel: host-only marker, do not write guest RAM
			cmd[3] = 0x40000000;
			cmd[4] = (uint32)hostSeq;
			cmd[5] = (uint32)(hostSeq >> 32);
		}
		else
		{
			cmd[2] = MEMPTR<void>(&s_tclStatePPC->gpuRetireMarker).GetMPTR(); // address lower 32bits + data sel bits
			cmd[3] = 0x40000000; // select 64bit write, lower 16 bits are the upper bits of the address
			if (triggerEventInterrupt)
				cmd[3] |= 0x2000000; // trigger interrupt after value has been written
			cmd[4] = (uint32)s_currentRetireMarker; // data lower 32 bits
			cmd[5] = (uint32)(s_currentRetireMarker>>32); // data higher 32 bits
		}
		TCLWriteCmd(cmd, 6);
	}

	int TCLSubmitToRing(uint32be* cmd, uint32 cmdLen, betype<TCLSubmissionFlag>* controlFlags, uint64be* timestampValueOut)
	{
		TCLSubmissionFlag flags = *controlFlags;
		cemu_assert_debug(timestampValueOut); // handle case where this is null

		// make sure there is enough space to submit all commands at one
		uint32 totalCommandLength = cmdLen;
		totalCommandLength += 6; // space needed for TCLSubmitRetireMarker

		TCLWaitForRBSpace(totalCommandLength);

		// submit command buffer
		TCLWriteCmd(cmd, cmdLen);

		// create new marker timestamp and tell GPU to write it to our variable after its done processing the command
		if ((HAS_FLAG(flags, TCLSubmissionFlag::USE_RETIRED_MARKER)))
		{
			const bool triggerInt = !Rollback::IsActive() && !HAS_FLAG(flags, TCLSubmissionFlag::NO_MARKER_INTERRUPT);
			TCLSubmitRetireMarker(triggerInt);
			*timestampValueOut = s_currentRetireMarker; // incremented before each submit
		}
		else
		{
			cemu_assert_unimplemented();
		}
		return 0;
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "tcl";
		}

		void RPLUnmapped() override
		{
			s_rplData.Deallocate();
		}

		void RPLMapped() override
		{
			tclRingBufferA_readIndex = 0;
			tclRingBufferA_writeIndex = 0;
			s_rplData.Allocate();
			cafeExportRegister("TCL", TCLSubmitToRing, LogType::Placeholder);
			cafeExportRegister("TCL", TCLTimestamp, LogType::Placeholder);
			cafeExportRegister("TCL", TCLWaitTimestamp, LogType::Placeholder);
		};

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
			{
				s_currentRetireMarker = 0;
				s_hostSubmittedMarker.store(0, std::memory_order_relaxed);
				s_hostCompletedMarker.store(0, std::memory_order_relaxed);
				s_hostAbortUntilMarker.store(0, std::memory_order_relaxed);
				s_frameHasGpuGuestWrite.store(false, std::memory_order_relaxed);
				s_tclStatePPC->gpuRetireMarker = 0;
				coreinit::OSInitEvent(s_updateRetirementEvent.GetPtr(), coreinit::OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, coreinit::OSEvent::EVENT_MODE::MODE_AUTO);
			}
			else if (reason == coreinit::RplEntryReason::Unloaded)
			{
				s_currentRetireMarker = 0;
				s_hostSubmittedMarker.store(0, std::memory_order_relaxed);
				s_hostCompletedMarker.store(0, std::memory_order_relaxed);
				s_hostAbortUntilMarker.store(0, std::memory_order_relaxed);
				s_frameHasGpuGuestWrite.store(false, std::memory_order_relaxed);
				s_tclStatePPC->gpuRetireMarker = 0;
			}
		}
	}s_COStclModule;

	void Rollback_AdvanceRetireMarkerFake(void* timestampOutBe64)
	{
		s_currentRetireMarker++;
		if (s_tclStatePPC.IsAllocated())
		{
			stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
			retireTimestamp.store(s_currentRetireMarker);
		}
		if (timestampOutBe64)
		{
			uint64be* outPtr = static_cast<uint64be*>(timestampOutBe64);
			*outPtr = s_currentRetireMarker;
		}
	}

	void Rollback_SyncRetireMarkerToSubmitted(uint64_t submittedTs)
	{
		if (submittedTs > s_currentRetireMarker)
			s_currentRetireMarker = submittedTs;
		if (s_tclStatePPC.IsAllocated())
		{
			stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
			uint64 current = retireTimestamp.load();
			if (s_currentRetireMarker > current)
				retireTimestamp.store(s_currentRetireMarker);
		}
	}

	uint64 Rollback_GetHostSubmittedMarker()
	{
		return s_hostSubmittedMarker.load(std::memory_order_acquire);
	}

	void Rollback_MarkFrameHasGpuGuestWrite()
	{
		s_frameHasGpuGuestWrite.store(true, std::memory_order_release);
	}

	bool Rollback_ConsumeFrameHasGpuGuestWrite()
	{
		return s_frameHasGpuGuestWrite.exchange(false, std::memory_order_acq_rel);
	}

	void Rollback_WaitGpuMarker(uint64 targetHostSeq)
	{
		if (targetHostSeq == 0)
			return;
		uint32 spins = 0;
		while (s_hostCompletedMarker.load(std::memory_order_acquire) < targetHostSeq)
		{
			if (++spins < 2000)
				std::this_thread::yield();
			else
				std::this_thread::sleep_for(std::chrono::microseconds(25));
		}
	}

	bool Rollback_ShouldAbortDraws()
	{
		const uint64 abortTarget = s_hostAbortUntilMarker.load(std::memory_order_acquire);
		if (abortTarget == 0) [[likely]]
			return false;
		return s_hostCompletedMarker.load(std::memory_order_relaxed) < abortTarget;
	}

	void Rollback_WaitGpuIdle(bool abortPendingDraws)
	{
		if (!s_tclStatePPC.IsAllocated())
			return;
		static const bool allowAbortDraws = [] {
			const char* v = std::getenv("CEMU_ROLLBACK_ABORT_GPU");
			return !(v && v[0] == '0');
		}();
		const uint64 hostTarget = s_hostSubmittedMarker.load(std::memory_order_acquire);
		const uint64 guestTarget = s_currentRetireMarker;
		stdx::atomic_ref<uint64be> retireTimestamp(s_tclStatePPC->gpuRetireMarker);
		const bool armedAbort = abortPendingDraws && allowAbortDraws && hostTarget > 0 &&
			s_hostCompletedMarker.load(std::memory_order_acquire) < hostTarget;
		if (armedAbort)
			s_hostAbortUntilMarker.store(hostTarget, std::memory_order_release);
		uint32 spins = 0;
		while ((hostTarget > 0 ? (s_hostCompletedMarker.load(std::memory_order_acquire) < hostTarget) : (retireTimestamp.load() < guestTarget)) ||
			tclRingBufferA_readIndex.load(std::memory_order::acquire) != tclRingBufferA_writeIndex.load(std::memory_order::acquire))
		{
			if (++spins < 4000)
			{
				TclCpuPause();
			}
			else if (spins < 6000)
			{
				std::this_thread::yield();
			}
			else
			{
				std::this_thread::sleep_for(std::chrono::microseconds(15));
			}
		}
		if (armedAbort)
			s_hostAbortUntilMarker.store(0, std::memory_order_release);
	}

	void Rollback_CaptureState(std::vector<uint8_t>& out)
	{
		out.resize(sizeof(uint64));
		std::memcpy(out.data(), &s_currentRetireMarker, sizeof(uint64));
	}

	void Rollback_RestoreState(const std::vector<uint8_t>& in)
	{
		if (in.size() >= sizeof(uint64))
			std::memcpy(&s_currentRetireMarker, in.data(), sizeof(uint64));
	}

	COSModule* GetModule()
	{
		return &s_COStclModule;
	}
}
