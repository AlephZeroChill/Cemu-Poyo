#pragma once
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Espresso/Const.h"
#include "Cafe/Rollback/Rollback.h"

namespace GX2
{
	struct GX2PerCoreCBState
	{
		uint32be* bufferPtr;
		uint32 bufferSizeInU32s;
		uint32be* currentWritePtr;
		bool isDisplayList;
	};

	extern GX2PerCoreCBState s_perCoreCBState[Espresso::CORE_COUNT];
};

void gx2WriteGather_submitU32AsBE(uint32 v);
void gx2WriteGather_submitU32AsLE(uint32 v);
void gx2WriteGather_submitU32AsLEArray(uint32* v, uint32 numValues);

uint32 PPCInterpreter_getCurrentCoreIndex();

// gx2WriteGather_submit functions
template <typename ...Targs>
inline void gx2WriteGather_submit_(uint32 coreIndex, uint32be* writePtr)
{
	GX2::s_perCoreCBState[coreIndex].currentWritePtr = writePtr;
	cemu_assert_debug(GX2::s_perCoreCBState[coreIndex].currentWritePtr <= (GX2::s_perCoreCBState[coreIndex].bufferPtr + GX2::s_perCoreCBState[coreIndex].bufferSizeInU32s));
}

template <typename T, typename ...Targs>
inline void gx2WriteGather_submit_(uint32 coreIndex, uint32be* writePtr, const betype<T>& arg, Targs... args)
{
	static_assert(sizeof(betype<T>) == sizeof(uint32be));
	*(betype<T>*)writePtr = arg;
	writePtr++;
	gx2WriteGather_submit_(coreIndex, writePtr, args...);
}

template <typename T, typename ...Targs>
	requires std::is_floating_point_v<T>
inline
void gx2WriteGather_submit_(uint32 coreIndex, uint32be* writePtr, const T& arg, Targs... args)
{
	static_assert(sizeof(T) == sizeof(uint32));
	*writePtr = *(uint32*)&arg;
	writePtr++;
	gx2WriteGather_submit_(coreIndex, writePtr, args...);
}

template <typename T, typename ...Targs>
	requires std::is_base_of_v<Latte::LATTEREG, T>
inline
void gx2WriteGather_submit_(uint32 coreIndex, uint32be* writePtr, const T& arg, Targs... args)
{
	static_assert(sizeof(Latte::LATTEREG) == sizeof(uint32be));
	*writePtr = arg.getRawValue();
	writePtr++;
	gx2WriteGather_submit_(coreIndex, writePtr, args...);
}

template <typename T, typename ...Targs>
	requires (!std::is_base_of_v<Latte::LATTEREG, T>) && (!std::is_floating_point_v<T>)
inline
void gx2WriteGather_submit_(uint32 coreIndex, uint32be* writePtr, const T& arg, Targs... args)
{
	*writePtr = arg;
	writePtr++;
	gx2WriteGather_submit_(coreIndex, writePtr, args...);
}

template <typename ...Targs>
inline void gx2WriteGather_submit(Targs... args)
{
	uint32 coreIndex = PPCInterpreter_getCurrentCoreIndex();
	if (GX2::s_perCoreCBState[coreIndex].currentWritePtr == nullptr)
	{
		cemu_assert_suspicious(); // writing to command buffer without valid write pointer?
		return;
	}
	uint32be* writePtr = GX2::s_perCoreCBState[coreIndex].currentWritePtr;
	gx2WriteGather_submit_(coreIndex, writePtr, std::forward<Targs>(args)...);
}

namespace GX2
{
	void GX2Command_Flush(uint32 numU32sForNextBuffer, bool triggerMarkerInterrupt = true);
	void GX2ReserveCmdSpace(uint32 reservedFreeSpaceInU32);
	bool GetCommandBufferPoolRange(uint32& baseOut, uint32& sizeOut);

	// Fast-path PM4 write skip during silent rollback resimulation when writing to the
	// main command buffer ring (never skips guest display lists!). Advances currentWritePtr
	// identically to the full path so flush cadence, gpuCommandReadPtr, and retire markers
	// stay bit-exact between normal and resimulated frames.
	inline bool GX2TrySkipCmdWrite(uint32 reserveU32s, uint32 writtenU32s)
	{
		if (!Rollback::ShouldSkipRenderOnResim()) [[likely]]
			return false;
		uint32 coreIndex = PPCInterpreter_getCurrentCoreIndex();
		auto& cb = s_perCoreCBState[coreIndex];
		if (cb.isDisplayList) [[unlikely]]
			return false;
		if (cb.currentWritePtr == nullptr) [[unlikely]]
		{
			Rollback::RecordResimGx2CmdSkip();
			return true;
		}
		uint32 writeDistance = static_cast<uint32>(cb.currentWritePtr - cb.bufferPtr);
		if (writeDistance + reserveU32s > cb.bufferSizeInU32s) [[unlikely]]
			GX2Command_Flush(reserveU32s, true);
		cb.currentWritePtr += writtenU32s;
		Rollback::RecordResimGx2CmdSkip();
		return true;
	}

	inline bool HasCmdBufferSpaceForLeaf(uint32 coreIndex, uint32 minFreeU32s)
	{
		const auto& cb = s_perCoreCBState[coreIndex];
		if (cb.isDisplayList || cb.currentWritePtr == nullptr)
			return true;
		const uint32 writeDistance = static_cast<uint32>(cb.currentWritePtr - cb.bufferPtr);
		return writeDistance + minFreeU32s <= cb.bufferSizeInU32s;
	}

	uint64 GX2GetLastSubmittedTimeStamp();
	uint64 GX2GetRetiredTimeStamp();
	bool GX2WaitTimeStamp(uint64 tsWait);

	void GX2BeginDisplayList(MEMPTR<void> displayListAddr, uint32 size);
	void GX2BeginDisplayListEx(MEMPTR<void> displayListAddr, uint32 size, bool profiling);
	uint32 GX2EndDisplayList(MEMPTR<void> displayListAddr);

	void GX2CallDisplayList(MPTR addr, uint32 size);
	void GX2DirectCallDisplayList(void* addr, uint32 size);

	bool GX2GetDisplayListWriteStatus();

    void GX2CommandInit();
	void GX2Init_commandBufferPool(void* bufferBase, uint32 bufferSize);
	void GX2Shutdown_commandBufferPool();
    void GX2CommandResetToDefaultState();

	void Rollback_CaptureCommandState(std::vector<uint8_t>& out);
	void Rollback_RestoreCommandState(const uint8_t*& p, const uint8_t* end);
}
