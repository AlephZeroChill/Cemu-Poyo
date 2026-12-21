#pragma once

namespace GX2
{
	void GX2Init_event();
	void GX2EventResetToDefaultState();

	void GX2EventInit();
	void GX2WaitForVsync();
	void GX2WaitForFlip();
	bool GX2DrawDone();

	bool EarlySwapEnabled();
	void SetLoopTopPacing(MPTR swapTokenAddr);
	bool LoopTopPacingEnabled();
	bool ConsumeLoopTopSwap();
	bool IsLoopTopDrained();
	void GX2WaitForVsyncAfterSwap();

	enum class GX2CallbackEventType
	{
		TIMESTAMP_TOP = 0,
		TIMESTAMP_BOTTOM = 1,
		VSYNC = 2,
		FLIP = 3,
		// 4 is buffer overrun?
	};
	inline constexpr size_t GX2CallbackEventTypeCount = 5;

	// notification callbacks for GPU
	void __GX2NotifyNewRetirementTimestamp(uint64 tsRetire);
	void __GX2NotifyEvent(GX2CallbackEventType eventType);

	void Rollback_CaptureEventState(std::vector<uint8_t>& out);
	void Rollback_RestoreEventState(const uint8_t*& p, const uint8_t* end);

}