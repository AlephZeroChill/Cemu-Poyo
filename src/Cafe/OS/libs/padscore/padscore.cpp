#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/Smash4Online.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_SystemInfo.h"
#include "WindowSystem.h"
#include "input/InputManager.h"

constinit COSStaticData s_padscoreStaticData;

// KPAD

enum class KPAD_ERROR : sint32
{
	NONE = 0,
	NO_SAMPLE_DATA = -1,
	NO_CONTROLLER = -2,
	NOT_INITIALIZED = -5,
};

// WPAD (Wii Controller stuff)

enum WPADRumble
{
	kStopRumble = 0,
	kStartRumble = 1,
};

enum class WPADBatteryLevel : uint8
{
	FULL = 4,
};

enum class WPADLed : uint8
{
	CHAN0 = (1 << 0),
	CHAN1 = (1 << 1),
	CHAN2 = (1 << 2),
	CHAN3 = (1 << 3),
};

namespace padscore 
{
	enum WPADState_t
	{
		kWPADStateMaster = 0,
		kWPADStateShutdown,
		kWPADStateInitializing,
		kWPADStateAcquired,
		kWPADStateReleased,
	};
	KPADUnifiedWpadStatus_t* g_kpad_ringbuffer = nullptr;
	uint32 g_kpad_ringbuffer_length = 0;
	bool g_wpad_callback_by_kpad = false;

	WPADState_t g_wpad_state = kWPADStateMaster;

	struct {
		CafeStaticVar<coreinit::OSAlarm_t> alarm{s_padscoreStaticData};
		bool kpad_initialized = false;

		struct WPADData
		{
			MEMPTR<void> extension_callback;
			MEMPTR<void> connectCallback;
			MEMPTR<void> sampling_callback;
			MEMPTR<void> dpd_callback;
			bool dpd_enabled = true;

			bool disconnectCalled = false;

			BtnRepeat btn_repeat{};
		} controller_data[InputManager::kMaxWPADControllers] = {};

		int max_controllers = kWPADMaxControllers; // max bt controllers?
	} g_padscore;
}


#pragma region WPAD

void padscoreExport_WPADGetStatus(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADGetStatus()");
	uint32 status = 1;
	osLib_returnFromFunction(hCPU, status);
}

void padscoreExport_WPADGetBatteryLevel(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADGetBatteryLevel()");
	osLib_returnFromFunction(hCPU, (uint32)WPADBatteryLevel::FULL);
}

static bool g_virtualConnectReported[InputManager::kMaxWPADControllers] = {};
static bool g_virtualExtReported[InputManager::kMaxWPADControllers] = {};

static bool IsVirtualRollbackProChannel(uint32 channel, int& outRollbackSlot)
{
	if (channel >= 3) // KPAD 0..2 <-> rollback slots 1..3 (P2..P4)
		return false;
	outRollbackSlot = static_cast<int>(channel) + 1;
	const uint8_t slotBit = static_cast<uint8_t>(1u << outRollbackSlot);
	if ((Rollback::GetGCModeSlotMask() & slotBit) != 0)
		return false;
	if (Rollback::IsNetConnected() && (Rollback::GetNetActiveSlotMask() & slotBit) != 0)
		return true;
	const auto s4st = Smash4Online::GetState();
	if (Smash4Online::IsGameplayRollbackEligible() &&
	    (s4st == Smash4Online::State::LaunchingMatch || s4st == Smash4Online::State::InMatchRollback) &&
	    (Smash4Online::GetActiveHumanSlotMask() & slotBit) != 0)
		return true;
	if (!Smash4Online::IsGameplayRollbackEnabled())
		return (channel == 0 && Rollback::IsNetEnabled());
	return false;
}

void padscoreExport_WPADProbe(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(type, uint32be, 1);

	cemuLog_log(LogType::InputAPI, "WPADProbe({})", channel);

	int rbSlot = -1;
	if (IsVirtualRollbackProChannel(channel, rbSlot))
	{
		if (type)
			*type = kWAPDevURCC;
		osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
		return;
	}

	if(const auto controller = InputManager::instance().get_wpad_controller(channel))
	{
		if(type)
			*type = controller->get_device_type();

		osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
	}
	else
	{
		if(type)
			*type = 253;

		osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
	}
}

typedef struct
{
	uint32be dpd;
	uint32be speaker;
	uint32be attach;
	uint32be lowBat;
	uint32be nearempty;
	betype<WPADBatteryLevel> batteryLevel;
	betype<WPADLed> led;
	uint8 protocol;
	uint8 firmware;
}WPADInfo_t;

static_assert(sizeof(WPADInfo_t) == 0x18); // unsure

void padscoreExport_WPADGetInfoAsync(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamStructPtr(wpadInfo, WPADInfo_t, 1);
	ppcDefineParamMPTR(callbackFunc, 2);
	cemuLog_log(LogType::InputAPI, "WPADGetInfoAsync({}, 0x{:08x}, 0x{:08x})", channel, memory_getVirtualOffsetFromPointer(wpadInfo), callbackFunc);

	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		if (IsVirtualRollbackProChannel(channel, rbSlot) || InputManager::instance().get_wpad_controller(channel))
		{
			wpadInfo->dpd = FALSE;
			wpadInfo->speaker = FALSE;
			wpadInfo->attach = FALSE;
			wpadInfo->lowBat = FALSE;
			wpadInfo->nearempty = FALSE;
			wpadInfo->batteryLevel = WPADBatteryLevel::FULL;
			wpadInfo->led = WPADLed::CHAN0;

			if(callbackFunc != MPTR_NULL)
				coreinitAsyncCallback_add(callbackFunc, 2, channel, (uint32)KPAD_ERROR::NONE);

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}
	else
	{
		debugBreakpoint();
	}

	if (callbackFunc != MPTR_NULL)
		coreinitAsyncCallback_add(callbackFunc, 2, channel, (uint32)KPAD_ERROR::NO_CONTROLLER);

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADRead(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(wpadStatus, WPADStatus_t, 1);
	cemuLog_log(LogType::InputAPI, "WPADRead({}, {:x})", channel, memory_getVirtualOffsetFromPointer(wpadStatus));

	if (channel < InputManager::kMaxWPADControllers)
	{
		if(const auto controller = InputManager::instance().get_wpad_controller(channel) )
		{
			controller->WPADRead(wpadStatus);
		}
	}
	else
	{
		debugBreakpoint();
	}
	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADSetDataFormat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(fmt, 1);
	cemuLog_log(LogType::InputAPI, "WPADSetDataFormat({}, {})", channel, fmt);

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
			controller->set_data_format((WPADDataFormat)fmt);
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_WPADGetDataFormat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	cemuLog_log(LogType::InputAPI, "WPADGetDataFormat({})", channel);

	sint32 dataFormat = kDataFormat_CORE;
	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		if (IsVirtualRollbackProChannel(channel, rbSlot))
			dataFormat = kDataFormat_URCC;
		else if (const auto controller = InputManager::instance().get_wpad_controller(channel))
			dataFormat = controller->get_data_format();
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, dataFormat);
}

void padscoreExport_WPADGetInfo(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamStructPtr(wpadInfo, WPADInfo_t, 1);
	cemuLog_log(LogType::InputAPI, "WPADGetInfo({}, 0x{:08x})", channel, memory_getVirtualOffsetFromPointer(wpadInfo));

	if (channel < InputManager::kMaxWPADControllers)
	{
		int rbSlot = -1;
		if (IsVirtualRollbackProChannel(channel, rbSlot) || InputManager::instance().get_wpad_controller(channel))
		{
			wpadInfo->dpd = FALSE;
			wpadInfo->speaker = FALSE;
			wpadInfo->attach = FALSE;
			wpadInfo->lowBat = FALSE;
			wpadInfo->nearempty = FALSE;
			wpadInfo->batteryLevel = WPADBatteryLevel::FULL;
			wpadInfo->led = WPADLed::CHAN0;

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}


void padscoreExport_WPADIsMotorEnabled(PPCInterpreter_t* hCPU)
{
	cemuLog_log(LogType::InputAPI, "WPADIsMotorEnabled()");
	osLib_returnFromFunction(hCPU, TRUE);
}

void padscoreExport_WPADControlMotor(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(command, 1);
	cemuLog_log(LogType::InputAPI, "WPADControlMotor({}, {})", channel, command);

	if (Rollback::IsResimulating())
	{
		osLib_returnFromFunction(hCPU, 0);
		return;
	}

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (Rollback::IsNetConnected())
		{
			const int guestSlot = static_cast<int>(channel) + 1;
			if (!Rollback::ShouldDeliverHostRumbleForSlot(guestSlot))
			{
				osLib_returnFromFunction(hCPU, 0);
				return;
			}
			// Route local P2..P4 Pro rumble to the user's actual host controller (WPAD 0 or VPAD 0).
			if (const auto localWpad = InputManager::instance().get_wpad_controller(0))
			{
				if (command == kStartRumble) localWpad->start_rumble();
				else localWpad->stop_rumble();
			}
			else if (const auto localVpad = InputManager::instance().get_vpad_controller(0))
			{
				if (command == kStartRumble)
				{
					uint8_t kFullPattern[1] = { 0xFFu };
					localVpad->push_rumble(kFullPattern, 10);
				}
				else
					localVpad->clear_rumble();
			}
		}
		else if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			if( command == kStartRumble )
				controller->start_rumble();
			else
				controller->stop_rumble();
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, 0);
}
#pragma endregion



#pragma region KPAD
void padscoreExport_KPADGetUnifiedWpadStatus(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(status, KPADUnifiedWpadStatus_t, 1);
	ppcDefineParamU32(count, 2);

	cemuLog_log(LogType::InputAPI, "KPADGetUnifiedWpadStatus({}, 0x{:08x}, 0x{:x})", channel, MEMPTR<void>(status).GetMPTR(), count);

	if (channel < InputManager::kMaxWPADControllers)
	{
		memset(status, 0x00, sizeof(KPADUnifiedWpadStatus_t) * count);

		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			switch (controller->get_data_format())
			{
			case WPAD_FMT_CORE:
			case WPAD_FMT_CORE_ACC:
			case WPAD_FMT_CORE_ACC_DPD:
			{
				status->fmt = controller->get_data_format();
				controller->WPADRead(&status->u.core);
				break;
			}
			default:
				debugBreakpoint();
			}
		}
		else
		{
			status->u.core.err = WPAD_ERR_NO_CONTROLLER;
		}
	}
	else
	{
		debugBreakpoint();
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_KPADSetBtnRepeat(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	float delaySec = hCPU->fpr[1].fpr;
	float pulseSec = hCPU->fpr[2].fpr;
	cemuLog_log(LogType::InputAPI, "KPADSetBtnRepeat({}, {}, {})", channel, delaySec, pulseSec);

	if (channel < InputManager::kMaxWPADControllers)
	{
		padscore::g_padscore.controller_data[channel].btn_repeat = { (int)delaySec, (int)pulseSec };
	}

	osLib_returnFromFunction(hCPU, 0);
}

void padscoreExport_KPADSetSamplingCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "KPADSetSamplingCallback({}, 0x{:x})", channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].sampling_callback;
	padscore::g_padscore.controller_data[channel].sampling_callback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

void padscoreExport_WPADControlDpd(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamU32(command, 1);
	ppcDefineParamMPTR(callback, 2);

	cemuLog_log(LogType::InputAPI, "WPADControlDpd({}, {}, 0x{:x})", channel, command, callback);

	if (channel < InputManager::kMaxWPADControllers)
	{
		if (const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			padscore::g_padscore.controller_data[channel].dpd_callback = callback;
			if (callback)
			{
				coreinitAsyncCallback_add(callback, 2, channel, WPAD_ERR_NONE);
			}

			osLib_returnFromFunction(hCPU, WPAD_ERR_NONE);
			return;
		}
	}

	osLib_returnFromFunction(hCPU, WPAD_ERR_NO_CONTROLLER);
}

void padscoreExport_WPADSetExtensionCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "WPADSetExtensionCallback({}, 0x{:x})", channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].extension_callback;
	padscore::g_padscore.controller_data[channel].extension_callback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

void padscoreExport_KPADSetConnectCallback(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamMPTR(callback, 1);

	cemuLog_log(LogType::InputAPI, "KPADSetConnectCallback({}, 0x{:x})",channel, callback);

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		osLib_returnFromFunction(hCPU, MPTR_NULL);
		return;
	}

	const auto old_callback = padscore::g_padscore.controller_data[channel].connectCallback;
	padscore::g_padscore.controller_data[channel].connectCallback = callback;
	osLib_returnFromFunction(hCPU, old_callback.GetMPTR());
}

uint64 g_kpadLastRead[InputManager::kMaxWPADControllers] = {0};
uint32 g_rollbackKpadPrevHold[InputManager::kMaxWPADControllers] = {0};
bool g_kpadIsInited = true;

static uint32 ConvertVpadButtonsToPro(uint32 v)
{
	uint32 p = 0;
	if (v & 0x8000u) p |= 0x0010u; // A
	if (v & 0x4000u) p |= 0x0040u; // B
	if (v & 0x2000u) p |= 0x0008u; // X
	if (v & 0x1000u) p |= 0x0020u; // Y
	if (v & 0x0020u) p |= 0x2000u; // L
	if (v & 0x0010u) p |= 0x0200u; // R
	if (v & 0x0080u) p |= 0x0080u; // ZL
	if (v & 0x0040u) p |= 0x0004u; // ZR
	if (v & 0x0008u) p |= 0x0400u; // PLUS
	if (v & 0x0004u) p |= 0x1000u; // MINUS
	if (v & 0x0200u) p |= 0x0001u; // UP
	if (v & 0x0100u) p |= 0x4000u; // DOWN
	if (v & 0x0800u) p |= 0x0002u; // LEFT
	if (v & 0x0400u) p |= 0x8000u; // RIGHT
	return p;
}

static bool ApplyScriptedKpad(Rollback::PadInput& out)
{
	struct Entry { uint64_t sf, ef; uint32_t btns; float lx, ly; };
	static std::vector<Entry> s_entries;
	static bool s_active = false;
	static std::once_flag s_once;
	std::call_once(s_once, [] {
		const char* path = std::getenv("CEMU_KPAD_SCRIPT");
		if (!path || !*path)
			return;
		FILE* f = std::fopen(path, "r");
		if (!f)
			return;
		char line[256];
		while (std::fgets(line, sizeof(line), f))
		{
			if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
				continue;
			unsigned long long sf = 0, ef = 0;
			char btns[128] = {};
			float lx = 0.0f, ly = 0.0f;
			if (std::sscanf(line, "%llu %llu %127s %f %f", &sf, &ef, btns, &lx, &ly) >= 3)
			{
				uint32_t m = 0;
				const char* p = btns;
				while (*p)
				{
					const char* c = std::strchr(p, ',');
					std::string tok(p, c ? (size_t)(c - p) : std::strlen(p));
					if (tok == "A") m |= 0x8000u;
					else if (tok == "B") m |= 0x4000u;
					else if (tok == "X") m |= 0x2000u;
					else if (tok == "Y") m |= 0x1000u;
					else if (tok == "L") m |= 0x0020u;
					else if (tok == "R") m |= 0x0010u;
					else if (tok == "ZL") m |= 0x0080u;
					else if (tok == "ZR") m |= 0x0040u;
					else if (tok == "PLUS" || tok == "START") m |= 0x0008u;
					else if (tok == "MINUS" || tok == "SELECT") m |= 0x0004u;
					else if (tok == "UP") m |= 0x0200u;
					else if (tok == "DOWN") m |= 0x0100u;
					else if (tok == "LEFT") m |= 0x0800u;
					else if (tok == "RIGHT") m |= 0x0400u;
					if (!c) break;
					p = c + 1;
				}
				s_entries.push_back({(uint64_t)sf, (uint64_t)ef, m, lx, ly});
			}
		}
		std::fclose(f);
		s_active = true;
	});
	if (!s_active)
		return false;
	const uint64_t f = FrameTelemetry::CurrentFrame();
	out = Rollback::PadInput{};
	for (const auto& e : s_entries)
	{
		if (f >= e.sf && f <= e.ef)
		{
			out.buttons |= e.btns;
			if (e.lx != 0.0f) out.lx = e.lx;
			if (e.ly != 0.0f) out.ly = e.ly;
		}
	}
	return true;
}

sint32 _KPADRead(uint32 channel, KPADStatus_t* samplingBufs, uint32 length, betype<KPAD_ERROR>* errResult)
{

	if (channel >= InputManager::kMaxWPADControllers)
	{
		debugBreakpoint();
		return 0;
	}
	
	if (g_kpadIsInited == false)
	{
		if (errResult)
			*errResult = KPAD_ERROR::NOT_INITIALIZED;

		return 0;
	}

	Rollback::PadInput rbPad{};
	int rbSlot = -1;
	const bool isVirtual = IsVirtualRollbackProChannel(channel, rbSlot);
	const bool hasRbInput = (channel < 3) && Rollback::TryGetRollbackInput(static_cast<int32_t>(channel) + 1, rbPad);
	if (hasRbInput || isVirtual)
	{
		if (!hasRbInput)
			ApplyScriptedKpad(rbPad);
		uint64 currentTime = coreinit::OSGetTime();
		uint64 timeDif = currentTime - g_kpadLastRead[channel];
		if (length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
		{
			if (errResult)
				*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
			return 0;
		}
		g_kpadLastRead[channel] = currentTime;

		memset(samplingBufs, 0x00, sizeof(KPADStatus_t));
		samplingBufs->wpadErr = WPAD_ERR_NONE;
		samplingBufs->data_format = kDataFormat_URCC;
		samplingBufs->devType = kWAPDevURCC;
		// Do NOT OR 0x10000..0x80000 stick-emulation bits here: 0x10000/0x20000 collide with kProButton_StickR/StickL!
		uint32 hold = ConvertVpadButtonsToPro(rbPad.buttons);
		const uint32 prev = g_rollbackKpadPrevHold[channel];
		g_rollbackKpadPrevHold[channel] = hold;
		uint32_t trig = hold & ~prev;
		uint32_t release = ~hold & prev;
		float lx = rbPad.lx;
		float ly = rbPad.ly;
		float rx = rbPad.rx;
		float ry = rbPad.ry;
		if (!Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
			Smash4Online::FilterKpadInput(channel, kWAPDevURCC, hold, trig, release, lx, ly, rx, ry);
		samplingBufs->ex_status.uc.hold = hold;
		samplingBufs->ex_status.uc.trig = trig;
		samplingBufs->ex_status.uc.release = release;
		samplingBufs->ex_status.uc.lstick.x = lx;
		samplingBufs->ex_status.uc.lstick.y = ly;
		samplingBufs->ex_status.uc.rstick.x = rx;
		samplingBufs->ex_status.uc.rstick.y = ry;
		samplingBufs->ex_status.uc.charge = FALSE;
		samplingBufs->ex_status.uc.cable = TRUE;
		if (errResult)
			*errResult = KPAD_ERROR::NONE;
		return 1;
	}

	const auto controller = InputManager::instance().get_wpad_controller(channel);
	if (!controller)
	{
		if (errResult)
			*errResult = KPAD_ERROR::NO_CONTROLLER;

		return 0;
	}

	// On console new input samples are only received every few ms and calling KPADRead(Ex) clears the internal queue regardless of length value
	// thus calling KPADRead(Ex) again too soon on the same channel will result in no data being returned
	// Games that depend on this: Affordable Space Adventures
	uint64 currentTime = coreinit::OSGetTime();
	uint64 timeDif = currentTime - g_kpadLastRead[channel];
	if(length == 0 || timeDif < coreinit::EspressoTime::ConvertNsToTimerTicks(1000000))
	{
		if (errResult)
			*errResult = KPAD_ERROR::NO_SAMPLE_DATA;
		return 0;
	}
	g_kpadLastRead[channel] = currentTime;

	memset(samplingBufs, 0x00, sizeof(KPADStatus_t));
	samplingBufs->wpadErr = WPAD_ERR_NONE;
	samplingBufs->data_format = controller->get_data_format();
	samplingBufs->devType = controller->get_device_type();
	if(!WindowSystem::InputConfigWindowHasFocus())
	{
		const auto btn_repeat = padscore::g_padscore.controller_data[channel].btn_repeat;
		controller->KPADRead(*samplingBufs, btn_repeat);
	}
	if (samplingBufs->devType == kWAPDevClassic)
	{
		uint32 h = samplingBufs->ex_status.cl.hold;
		uint32 t = samplingBufs->ex_status.cl.trig;
		uint32 r = samplingBufs->ex_status.cl.release;
		float lx = samplingBufs->ex_status.cl.lstick.x, ly = samplingBufs->ex_status.cl.lstick.y;
		float rx = samplingBufs->ex_status.cl.rstick.x, ry = samplingBufs->ex_status.cl.rstick.y;
		if (Smash4Online::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->ex_status.cl.hold = h;
			samplingBufs->ex_status.cl.trig = t;
			samplingBufs->ex_status.cl.release = r;
			samplingBufs->ex_status.cl.lstick.x = lx;
			samplingBufs->ex_status.cl.lstick.y = ly;
			samplingBufs->ex_status.cl.rstick.x = rx;
			samplingBufs->ex_status.cl.rstick.y = ry;
		}
	}
	else if (samplingBufs->devType == kWAPDevURCC)
	{
		uint32 h = samplingBufs->ex_status.uc.hold;
		uint32 t = samplingBufs->ex_status.uc.trig;
		uint32 r = samplingBufs->ex_status.uc.release;
		float lx = samplingBufs->ex_status.uc.lstick.x, ly = samplingBufs->ex_status.uc.lstick.y;
		float rx = samplingBufs->ex_status.uc.rstick.x, ry = samplingBufs->ex_status.uc.rstick.y;
		if (Smash4Online::FilterKpadInput(static_cast<int>(channel), samplingBufs->devType, h, t, r, lx, ly, rx, ry))
		{
			samplingBufs->ex_status.uc.hold = h;
			samplingBufs->ex_status.uc.trig = t;
			samplingBufs->ex_status.uc.release = r;
			samplingBufs->ex_status.uc.lstick.x = lx;
			samplingBufs->ex_status.uc.lstick.y = ly;
			samplingBufs->ex_status.uc.rstick.x = rx;
			samplingBufs->ex_status.uc.rstick.y = ry;
		}
	}

	if (errResult)
		*errResult = KPAD_ERROR::NONE;

	return 1;
}

void padscoreExport_KPADReadEx(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(kpadStatus, KPADStatus_t, 1);
	ppcDefineParamU32(length, 2);
	ppcDefineParamPtr(errResult, betype<KPAD_ERROR>, 3);
	cemuLog_log(LogType::InputAPI, "KPADReadEx({}, 0x{:x})", channel, length);

	sint32 samplesRead = _KPADRead(channel, kpadStatus, length, errResult);
	osLib_returnFromFunction(hCPU, samplesRead);
}

void padscoreExport_KPADRead(PPCInterpreter_t* hCPU)
{
	ppcDefineParamU32(channel, 0);
	ppcDefineParamPtr(kpadStatus, KPADStatus_t, 1);
	ppcDefineParamU32(length, 2);
	cemuLog_log(LogType::InputAPI, "KPADRead({}, 0x{:x})", channel, length);

	sint32 samplesRead = _KPADRead(channel, kpadStatus, length, nullptr);
	osLib_returnFromFunction(hCPU, samplesRead);
}






#pragma endregion



namespace padscore
{
	void export_KPADEnableDPD(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamS32(channel, 0);
		cemuLog_log(LogType::InputAPI, "KPADEnableDPD({})", channel);
		cemu_assert_debug(0 <= channel && channel < InputManager::kMaxWPADControllers);

		if(const auto controller = InputManager::instance().get_wpad_controller(channel))
		{
			if (controller->get_data_format() != kDataFormat_FREESTYLE && controller->get_data_format() != 0x1F)
				g_padscore.controller_data[channel].dpd_enabled = true;
		}
		

		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADGetMplsWorkSize(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADGetMplsWorkSize()");
		osLib_returnFromFunction(hCPU, 0x5FE0);
	}

	void KPADInitEx(KPADUnifiedWpadStatus_t ring_buffer[], uint32 length)
	{
		if (g_padscore.kpad_initialized)
			return;

		for (uint32 i = 0; i < InputManager::kMaxWPADControllers; i++)
		{
			g_padscore.controller_data[i].dpd_enabled = true;


		}

		g_kpad_ringbuffer = ring_buffer;
		g_kpad_ringbuffer_length = length;
		g_padscore.kpad_initialized = true;
	}

	void export_KPADInit(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADInit()");
		KPADInitEx(nullptr, 0);
		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADInitEx(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamMEMPTR(ring_buffer, KPADUnifiedWpadStatus_t, 0);
		ppcDefineParamU32(length, 1);
		cemuLog_log(LogType::InputAPI, "KPADInitEx(0x{:08x}, 0x{:x})", ring_buffer.GetMPTR(), length);
		KPADInitEx(ring_buffer.GetPtr(), length);
		osLib_returnFromFunction(hCPU, 0);
	}

	void WPADSetCallbackByKPAD(bool state)
	{
		g_wpad_callback_by_kpad = state;
	}

	void export_WPADSetCallbackByKPAD(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamU32(state, 0);
		cemuLog_log(LogType::InputAPI, "WPADSetCallbackByKPAD({})", state);
		WPADSetCallbackByKPAD(state);
		osLib_returnFromFunction(hCPU, 0);
	}

	void export_KPADGetMaxControllers(PPCInterpreter_t* hCPU)
	{
		cemuLog_log(LogType::InputAPI, "KPADGetMaxControllers()");
		sint32 max_controllers = g_padscore.max_controllers;
		osLib_returnFromFunction(hCPU, max_controllers);
	}

	bool WPADIsUsedCallbackByKPAD()
	{
		return g_wpad_callback_by_kpad == TRUE;
	}

	void* WPADSetSamplingCallback(sint32 channel, void* callback)
	{
		cemu_assert_debug(0 <= channel && channel < kKPADMaxControllers);

		const auto result = g_padscore.controller_data[channel].sampling_callback;
		g_padscore.controller_data[channel].sampling_callback = callback;
		return result.GetPtr();
	}

	void export_KPADSetMaxControllers(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamU32(new_max_count, 0);
		cemuLog_log(LogType::InputAPI, "KPADSetMaxControllers({})", new_max_count);

		if (new_max_count != kKPADMaxControllers && new_max_count != kWPADMaxControllers)
		{
			debugBreakpoint();
			osLib_returnFromFunction(hCPU, -4);
			return;
		}


		const uint32 max_controllers = g_padscore.max_controllers;
		if (max_controllers == new_max_count)
		{
			osLib_returnFromFunction(hCPU, 0);
			return;
		}

		WPADSetCallbackByKPAD(FALSE);
		for (sint32 i = 0; i < kKPADMaxControllers; i++)
		{
			//WPADSetSamplingCallback(i, 0); TODO
		}

		g_padscore.max_controllers = new_max_count;
		
		WPADSetCallbackByKPAD(true);
		osLib_returnFromFunction(hCPU, new_max_count);
	}

	void export_WPADInit()
	{
		if (g_wpad_state != kWPADStateShutdown)
		{
			if (g_wpad_state == kWPADStateInitializing || g_wpad_state == kWPADStateAcquired)
				return;
		}
		g_wpad_state = kWPADStateInitializing;
	}


	enum class WPADStatus : sint32
	{
		Success = 0,
		NoController = -1,
		Busy = -2,
	};

	WPADStatus WPADIsMplsAttached(sint32 index, uint32be* attached, void* callback)
	{
		if (index >= kKPADMaxControllers)
			return WPADStatus::NoController;

		const auto controller = InputManager::instance().get_wpad_controller(index);
		*attached = controller && controller->is_mpls_attached();

		if (callback)
			PPCCoreCallback(MEMPTR(callback), index, controller ? WPADStatus::Success : WPADStatus::NoController);

		return WPADStatus::Success;
	}

	struct WPADAcc
	{
		sint32be x;
		sint32be y;
		sint32be z;
	};
	void WPADGetAccGravityUnit(sint32 index, uint32 type, WPADAcc* acc)
	{
		if (index >= kKPADMaxControllers)
			return;

		// default values for wiimote usually are around 99
		acc->x = 99;
		acc->y = 99;
		acc->z = 99;
	}


#pragma endregion

	void TickFunction(PPCInterpreter_t* hCPU)
	{
		auto& instance = InputManager::instance();
		// test for connected/disconnected controllers
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			if (g_padscore.controller_data[i].connectCallback) 
			{
				if(!g_padscore.controller_data[i].disconnectCalled)
				{
					g_padscore.controller_data[i].disconnectCalled = true;
					cemuLog_log(LogType::InputAPI, "Calling WPADConnectCallback({}, {})", i, WPAD_ERR_NO_CONTROLLER);
					PPCCoreCallback(g_padscore.controller_data[i].connectCallback, i, WPAD_ERR_NO_CONTROLLER);
					continue;
				}

				int rbSlot = -1;
				if (IsVirtualRollbackProChannel(i, rbSlot))
				{
					if (!g_virtualConnectReported[i])
					{
						g_virtualConnectReported[i] = true;
						PPCCoreCallback(g_padscore.controller_data[i].connectCallback, i, WPAD_ERR_NONE);
					}
				}
				else if (const auto controller = instance.get_wpad_controller(i))
				{
					if (controller->m_status == WPADController::ConnectCallbackStatus::ReportDisconnect || controller->was_home_button_down()) // fixed!
					{
						controller->m_status = WPADController::ConnectCallbackStatus::ReportConnect;

						cemuLog_log(LogType::InputAPI, "Calling WPADConnectCallback({}, {})", i, WPAD_ERR_NO_CONTROLLER);
						PPCCoreCallback(g_padscore.controller_data[i].connectCallback, i, WPAD_ERR_NO_CONTROLLER);
						
					}
					else if (controller->m_status == WPADController::ConnectCallbackStatus::ReportConnect) 
					{
						controller->m_status = WPADController::ConnectCallbackStatus::None;
						cemuLog_log(LogType::InputAPI, "Calling WPADConnectCallback({}, {})", i, WPAD_ERR_NONE);
						PPCCoreCallback(g_padscore.controller_data[i].connectCallback, i, WPAD_ERR_NONE);
					}
				}
			}
		}

		// test for connected/disconnected extensions
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			if (g_padscore.controller_data[i].extension_callback) 
			{
				int rbSlot = -1;
				if (IsVirtualRollbackProChannel(i, rbSlot))
				{
					if (!g_virtualExtReported[i])
					{
						g_virtualExtReported[i] = true;
						PPCCoreCallback(g_padscore.controller_data[i].extension_callback, i, kWAPDevURCC);
					}
				}
				else if (const auto controller = instance.get_wpad_controller(i))
				{
					if (controller->m_extension_status == WPADController::ConnectCallbackStatus::ReportConnect)
					{
						controller->m_extension_status = WPADController::ConnectCallbackStatus::None;
						cemuLog_log(LogType::InputAPI, "Calling WPADextensionCallback({})", i);
						PPCCoreCallback(g_padscore.controller_data[i].extension_callback, i, controller->get_device_type());
					}
				}
			}
		}

		// call sampling callback
		for (auto i = 0; i < InputManager::kMaxWPADControllers; ++i)
		{
			if (g_padscore.controller_data[i].sampling_callback)
			{
				if (const auto controller = instance.get_wpad_controller(i))
				{
					cemuLog_log(LogType::InputAPI, "Calling WPADsamplingCallback({})", i);
					PPCCoreCallback(g_padscore.controller_data[i].sampling_callback, i);
				}
			}
		}

		osLib_returnFromFunction(hCPU, 0);
	}
	void start()
	{
		OSCreateAlarm(&g_padscore.alarm);
		const uint64 start_tick = coreinit::OSGetTime();
		const uint64 period_tick = coreinit::EspressoTime::GetTimerClock() / 200; // every 5ms
		MPTR handler = PPCInterpreter_makeCallableExportDepr(TickFunction);
		OSSetPeriodicAlarm(&g_padscore.alarm, start_tick, period_tick, handler);
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "padscore";
		}

		void RPLUnmapped() override
		{
			coreinit::OSCancelAlarm(g_padscore.alarm.GetPtr());
			s_padscoreStaticData.Deallocate();
		}

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
				start();
		}

		void RPLMapped() override
		{
			s_padscoreStaticData.Allocate();
			cafeExportRegister("padscore", WPADIsMplsAttached, LogType::InputAPI);
			cafeExportRegister("padscore", WPADGetAccGravityUnit, LogType::InputAPI);

			// wpad
			//osLib_addFunction("padscore", "WPADInit", padscore::export_WPADInit);

			// kpad
			osLib_addFunction("padscore", "KPADSetMaxControllers", padscore::export_KPADSetMaxControllers);
			osLib_addFunction("padscore", "KPADGetMaxControllers", padscore::export_KPADGetMaxControllers);
			osLib_addFunction("padscore", "KPADEnableDPD", padscore::export_KPADEnableDPD);
			osLib_addFunction("padscore", "KPADGetMplsWorkSize", padscore::export_KPADGetMplsWorkSize);
			osLib_addFunction("padscore", "KPADInit", padscore::export_KPADInit);
			osLib_addFunction("padscore", "KPADInitEx", padscore::export_KPADInitEx);

			osLib_addFunction("padscore", "KPADSetConnectCallback", padscoreExport_KPADSetConnectCallback);
			osLib_addFunction("padscore", "KPADReadEx", padscoreExport_KPADReadEx);
			osLib_addFunction("padscore", "KPADRead", padscoreExport_KPADRead);
			osLib_addFunction("padscore", "KPADGetUnifiedWpadStatus", padscoreExport_KPADGetUnifiedWpadStatus);
			osLib_addFunction("padscore", "KPADSetSamplingCallback", padscoreExport_KPADSetSamplingCallback);
			osLib_addFunction("padscore", "KPADSetBtnRepeat", padscoreExport_KPADSetBtnRepeat);

			osLib_addFunction("padscore", "WPADGetBatteryLevel", padscoreExport_WPADGetBatteryLevel);
			osLib_addFunction("padscore", "WPADControlMotor", padscoreExport_WPADControlMotor);
			osLib_addFunction("padscore", "WPADIsMotorEnabled", padscoreExport_WPADIsMotorEnabled);
			osLib_addFunction("padscore", "WPADGetStatus", padscoreExport_WPADGetStatus);
			osLib_addFunction("padscore", "WPADProbe", padscoreExport_WPADProbe);
			osLib_addFunction("padscore", "WPADGetInfoAsync", padscoreExport_WPADGetInfoAsync);
			osLib_addFunction("padscore", "WPADGetInfo", padscoreExport_WPADGetInfo);
			osLib_addFunction("padscore", "WPADSetConnectCallback", padscoreExport_KPADSetConnectCallback);
			osLib_addFunction("padscore", "WPADSetDataFormat", padscoreExport_WPADSetDataFormat);
			osLib_addFunction("padscore", "WPADGetDataFormat", padscoreExport_WPADGetDataFormat);
			osLib_addFunction("padscore", "WPADRead", padscoreExport_WPADRead);
			osLib_addFunction("padscore", "WPADSetExtensionCallback", padscoreExport_WPADSetExtensionCallback);
			osLib_addFunction("padscore", "WPADSetSamplingCallback", padscoreExport_KPADSetSamplingCallback);
			osLib_addFunction("padscore", "WPADControlDpd", padscoreExport_WPADControlDpd);

			osLib_addFunction("padscore", "WPADSetCallbackByKPAD", padscore::export_WPADSetCallbackByKPAD);
		};

	}s_COSCoreinitModule;

	void Rollback_CaptureState(std::vector<uint8_t>& out)
	{
		const size_t bytes = sizeof(g_kpadLastRead) + sizeof(g_rollbackKpadPrevHold) +
		                     sizeof(g_virtualConnectReported) + sizeof(g_virtualExtReported);
		out.resize(bytes);
		size_t off = 0;
		std::memcpy(out.data() + off, g_kpadLastRead, sizeof(g_kpadLastRead)); off += sizeof(g_kpadLastRead);
		std::memcpy(out.data() + off, g_rollbackKpadPrevHold, sizeof(g_rollbackKpadPrevHold)); off += sizeof(g_rollbackKpadPrevHold);
		std::memcpy(out.data() + off, g_virtualConnectReported, sizeof(g_virtualConnectReported)); off += sizeof(g_virtualConnectReported);
		std::memcpy(out.data() + off, g_virtualExtReported, sizeof(g_virtualExtReported));
	}

	void Rollback_RestoreState(const std::vector<uint8_t>& in)
	{
		const size_t bytes = sizeof(g_kpadLastRead) + sizeof(g_rollbackKpadPrevHold) +
		                     sizeof(g_virtualConnectReported) + sizeof(g_virtualExtReported);
		if (in.size() < bytes)
			return;
		size_t off = 0;
		std::memcpy(g_kpadLastRead, in.data() + off, sizeof(g_kpadLastRead)); off += sizeof(g_kpadLastRead);
		std::memcpy(g_rollbackKpadPrevHold, in.data() + off, sizeof(g_rollbackKpadPrevHold)); off += sizeof(g_rollbackKpadPrevHold);
		std::memcpy(g_virtualConnectReported, in.data() + off, sizeof(g_virtualConnectReported)); off += sizeof(g_virtualConnectReported);
		std::memcpy(g_virtualExtReported, in.data() + off, sizeof(g_virtualExtReported));
	}

	COSModule* GetModule()
	{
		return &s_COSCoreinitModule;
	}

}
