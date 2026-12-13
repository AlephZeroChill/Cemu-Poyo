#pragma once

#include "util/helpers/Semaphore.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/Rollback/Rollback.h"
#include <atomic>
#include <condition_variable>
#include <memory>
#include "Cafe/OS/libs/coreinit/coreinit_SysHeap.h"

#include "Cafe/OS/libs/h264_avc/parser/H264Parser.h"

namespace H264
{
	class H264DecoderBackend
	{
	  protected:
		struct DataToDecode
		{
			uint8* m_data;
			uint32 m_length;
			std::vector<uint8> m_buffer;
		};

		static constexpr uint32 CMD_FLUSH = 0xFFFFFFFF;

	  public:
		struct DecodeResult
		{
			bool isDecoded{false};
			bool hasFrame{false}; // set to true if a full frame was successfully decoded
			double timestamp{};
			void* imageOutput{nullptr};
			sint32 frameWidth{0};
			sint32 frameHeight{0};
			uint32 bytesPerRow{0};
			bool cropEnable{false};
			sint32 cropTop{0};
			sint32 cropBottom{0};
			sint32 cropLeft{0};
			sint32 cropRight{0};
		};

		struct DecodedSlice
		{
			bool isUsed{false};
			DecodeResult result;
			DataToDecode dataToDecode;
		};

		H264DecoderBackend()
		{
			m_displayQueueEvt = (coreinit::OSEvent*)coreinit::OSAllocFromSystem(sizeof(coreinit::OSEvent), 4);
			coreinit::OSInitEvent(m_displayQueueEvt, coreinit::OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, coreinit::OSEvent::EVENT_MODE::MODE_AUTO);
			m_flushEvt = (coreinit::OSEvent*)coreinit::OSAllocFromSystem(sizeof(coreinit::OSEvent), 4);
			coreinit::OSInitEvent(m_flushEvt, coreinit::OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, coreinit::OSEvent::EVENT_MODE::MODE_AUTO);
		};

		virtual ~H264DecoderBackend()
		{
			coreinit::OSFreeToSystem(m_displayQueueEvt);
			coreinit::OSFreeToSystem(m_flushEvt);
		};

		virtual void Init(bool isBufferedMode) = 0;

		void QueueForDecode(uint8* data, uint32 length, double timestamp, void* imagePtr)
		{
			std::unique_lock _l(m_decodeQueueMtx);
			m_stateVersion++;

			DecodedSlice& ds = GetFreeDecodedSliceEntry();

			ds.dataToDecode.m_buffer.assign(data, data + length);
			ds.dataToDecode.m_data = ds.dataToDecode.m_buffer.data();
			ds.dataToDecode.m_length = length;

			ds.result.isDecoded = false;
			ds.result.imageOutput = imagePtr;
			ds.result.timestamp = timestamp;

			m_decodeQueue.push_back(std::distance(m_decodedSliceArray.data(), &ds));
			m_inflightJobs.fetch_add(1, std::memory_order_release);
			m_decodeSem.increment();
			if (Rollback::IsActive())
			{
				m_doneCV.wait(_l, [this] { return m_inflightJobs.load(std::memory_order_acquire) == 0; });
				_l.unlock();
				// Simulate deterministic Wii U hardware H.264 decode latency (2ms virtual) so lower-priority
				// background loaders (e.g. ResourceSystem:Dividing) aren't starved on Core 0.
				coreinit::OSSleepTicks(coreinit::EspressoTime::ConvertNsToTimerTicks(2'000'000));
			}
		}

		void QueueFlush()
		{
			std::unique_lock _l(m_decodeQueueMtx);
			m_stateVersion++;
			m_decodeQueue.push_back(CMD_FLUSH);
			m_inflightJobs.fetch_add(1, std::memory_order_release);
			m_decodeSem.increment();
			if (Rollback::IsActive())
			{
				m_doneCV.wait(_l, [this] { return m_inflightJobs.load(std::memory_order_acquire) == 0; });
			}
		}

		bool GetFrameOutputIfReady(DecodeResult& result)
		{
			std::unique_lock _l(m_decodeQueueMtx);
			if(m_displayQueue.empty())
				return false;
			m_stateVersion++;
			uint32 sliceIndex = m_displayQueue.front();
			DecodedSlice& ds = m_decodedSliceArray[sliceIndex];
			cemu_assert_debug(ds.result.isDecoded);
			std::swap(result, ds.result);
			ds.isUsed = false;
			m_displayQueue.erase(m_displayQueue.begin());
			return true;
		}

		struct BackendSnapshot
		{
			struct SavedSlice
			{
				bool isUsed{false};
				DecodeResult result;
			};
			std::vector<uint32> displayQueue;
			std::array<SavedSlice, 32> slices;
			std::shared_ptr<void> codecState;
		};

		virtual std::shared_ptr<void> CaptureCodecState() { return nullptr; }
		virtual void RestoreCodecState(const std::shared_ptr<void>&) {}

		std::shared_ptr<BackendSnapshot> CaptureRollbackState()
		{
			std::unique_lock _l(m_decodeQueueMtx);
			if (m_cachedSnap && m_cachedVersion == m_stateVersion)
				return m_cachedSnap;
			auto snap = std::make_shared<BackendSnapshot>();
			snap->displayQueue = m_displayQueue;
			for (size_t i = 0; i < m_decodedSliceArray.size(); ++i)
			{
				snap->slices[i].isUsed = m_decodedSliceArray[i].isUsed;
				snap->slices[i].result = m_decodedSliceArray[i].result;
			}
			snap->codecState = CaptureCodecState();
			m_cachedSnap = snap;
			m_cachedVersion = m_stateVersion;
			return snap;
		}

		void RestoreRollbackState(const std::shared_ptr<BackendSnapshot>& snap)
		{
			if (!snap)
				return;
			std::unique_lock _l(m_decodeQueueMtx);
			if (m_cachedSnap == snap && m_cachedVersion == m_stateVersion && m_decodeQueue.empty())
				return;
			m_decodeQueue.clear();
			m_displayQueue = snap->displayQueue;
			for (size_t i = 0; i < m_decodedSliceArray.size(); ++i)
			{
				m_decodedSliceArray[i].isUsed = snap->slices[i].isUsed;
				m_decodedSliceArray[i].result = snap->slices[i].result;
			}
			RestoreCodecState(snap->codecState);
			m_stateVersion++;
			m_cachedSnap = snap;
			m_cachedVersion = m_stateVersion;
		}

		coreinit::OSEvent& GetFrameOutputEvent()
		{
			return *m_displayQueueEvt;
		}

		coreinit::OSEvent& GetFlushEvent()
		{
			return *m_flushEvt;
		}

	  protected:
		DecodedSlice& GetFreeDecodedSliceEntry()
		{
			for (auto& slice : m_decodedSliceArray)
			{
				if (!slice.isUsed)
				{
					slice.isUsed = true;
					return slice;
				}
			}
			cemu_assert_suspicious();
			return m_decodedSliceArray[0];
		}

		std::mutex m_decodeQueueMtx;
		std::condition_variable m_doneCV;
		std::atomic<uint32_t> m_inflightJobs{0};
		std::vector<uint32> m_decodeQueue; // indices into m_decodedSliceArray, in order of decode input
		CounterSemaphore m_decodeSem;
		std::vector<uint32> m_displayQueue; // indices into m_decodedSliceArray, in order of frame display output
		coreinit::OSEvent* m_displayQueueEvt; // signalled when a new frame is ready for display
		coreinit::OSEvent* m_flushEvt; // signalled after flush operation finished and all queued slices are decoded

		// frame output queue
		std::mutex m_frameOutputMtx;
		std::array<DecodedSlice, 32> m_decodedSliceArray;

		uint64_t m_stateVersion{0};
		uint64_t m_cachedVersion{UINT64_MAX};
		std::shared_ptr<BackendSnapshot> m_cachedSnap;
	};
}