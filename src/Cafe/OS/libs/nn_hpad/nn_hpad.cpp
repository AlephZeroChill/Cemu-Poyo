#include "Cafe/OS/libs/nn_hpad/nn_hpad.h"

#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/Rollback/Rollback.h"
#include "input/InputManager.h"
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
#include "input/api/GameCube/GameCubeControllerProvider.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace nn::hpad
{
	namespace
	{
		constinit COSStaticData s_hpadStaticData;

		struct HPADRuntimeState
		{
			bool initialized = false;
			bool alarmActive = false;

			uint32 prevHold[kMaxChannels]{};
			sint8 lastNotifiedPortConnected[kMaxChannels]{};
			sint32 motorCommand[kMaxChannels]{};
			MPTR connectCallback[kMaxChannels]{};

			sint8 lastNotifiedGgggConnected[kMaxAdapters]{};
			sint8 lastNotifiedPowerSupply[kMaxAdapters]{};
			MPTR ggggConnectCallback[kMaxAdapters]{};
			MPTR powerSupplyCallback[kMaxAdapters]{};
			MPTR samplingCallback[kMaxAdapters]{};
			MPTR pendingResetCallback[kMaxAdapters]{};
		};

		struct
		{
			CafeStaticVar<coreinit::OSAlarm_t> alarm{s_hpadStaticData};
			HPADRuntimeState rt{};
		} g_hpad;

		void ResetRuntimeState()
		{
			g_hpad.rt = HPADRuntimeState{};
			for (int i = 0; i < kMaxChannels; ++i)
				g_hpad.rt.lastNotifiedPortConnected[i] = -1;
			for (int i = 0; i < kMaxAdapters; ++i)
			{
				g_hpad.rt.lastNotifiedGgggConnected[i] = -1;
				g_hpad.rt.lastNotifiedPowerSupply[i] = -1;
			}
		}

		// Nintendo PADClampCircle matching nn_hpad.rpl stick ranges:
		//   Main stick: deadzone=15, max=56 (HPAD_STICK_AXIS_MAX)
		//   C-stick:    deadzone=15, max=44 (HPAD_SUBSTICK_AXIS_MAX)
		void ClampStickCircle(uint8_t rawX, uint8_t rawY, int deadzone, int maxRadius, sint8& outX, sint8& outY)
		{
			const double dx = static_cast<double>(static_cast<int>(rawX) - 128);
			const double dy = static_cast<double>(static_cast<int>(rawY) - 128);
			const double r = std::hypot(dx, dy);
			if (r <= static_cast<double>(deadzone))
			{
				outX = 0;
				outY = 0;
				return;
			}
			const double clampedR = std::min(r - static_cast<double>(deadzone), static_cast<double>(maxRadius));
			const double scale = clampedR / r;
			const int ix = static_cast<int>(std::lround(dx * scale));
			const int iy = static_cast<int>(std::lround(dy * scale));
			outX = static_cast<sint8>(std::clamp(ix, -maxRadius, maxRadius));
			outY = static_cast<sint8>(std::clamp(iy, -maxRadius, maxRadius));
		}

		// Nintendo trigger clamp: deadzone=30, max=150 (HPAD_TRIGGER_MAX)
		uint8 ClampTrigger(uint8_t raw)
		{
			constexpr int kTriggerDeadzone = 30;
			const int v = static_cast<int>(raw);
			if (v <= kTriggerDeadzone)
				return 0;
			return static_cast<uint8>(std::min(v - kTriggerDeadzone, kTriggerMax));
		}

		void FillHPADStatus(uint32 chan, const GameCube::PadStatus& pad, HPADStatus& out)
		{
			std::memset(&out, 0, sizeof(out));
			if (!pad.IsConnected())
			{
				out.status = 0;
				out.error = -1;
				g_hpad.rt.prevHold[chan] = 0;
				return;
			}

			sint8 sx = 0, sy = 0, cx = 0, cy = 0;
			ClampStickCircle(pad.stickX, pad.stickY, 15, kStickAxisMax, sx, sy);
			ClampStickCircle(pad.cStickX, pad.cStickY, 15, kSubstickAxisMax, cx, cy);

			uint32 hold = static_cast<uint32>(pad.buttons & GameCube::BTN_MASK);
			if (sx <= -28) hold |= HPAD_STICK_EMULATION_LEFT;
			if (sx >= 28)  hold |= HPAD_STICK_EMULATION_RIGHT;
			if (sy <= -28) hold |= HPAD_STICK_EMULATION_DOWN;
			if (sy >= 28)  hold |= HPAD_STICK_EMULATION_UP;
			if (cx <= -22) hold |= HPAD_SUBSTICK_EMULATION_LEFT;
			if (cx >= 22)  hold |= HPAD_SUBSTICK_EMULATION_RIGHT;
			if (cy <= -22) hold |= HPAD_SUBSTICK_EMULATION_DOWN;
			if (cy >= 22)  hold |= HPAD_SUBSTICK_EMULATION_UP;

			const uint32 prev = g_hpad.rt.prevHold[chan];
			out.hold = static_cast<sint32>(hold);
			out.trigger = static_cast<sint32>(hold & ~prev);
			out.release = static_cast<sint32>((~hold) & prev);
			g_hpad.rt.prevHold[chan] = hold;

			out.stickX = sx;
			out.stickY = sy;
			out.substickX = cx;
			out.substickY = cy;
			out.triggerL = ClampTrigger(pad.triggerL);
			out.triggerR = ClampTrigger(pad.triggerR);
			out.status = 1;
			out.pad = 0;
			out.error = 0;
		}

		void TickFunction(PPCInterpreter_t* hCPU)
		{
			if (!g_hpad.rt.initialized)
			{
				osLib_returnFromFunction(hCPU, 0);
				return;
			}

			// Deliver any pending HPADResetDevice callbacks first.
			for (uint32 gggg = 0; gggg < kMaxAdapters; ++gggg)
			{
				if (g_hpad.rt.pendingResetCallback[gggg] != MPTR_NULL)
				{
					const MPTR cb = g_hpad.rt.pendingResetCallback[gggg];
					g_hpad.rt.pendingResetCallback[gggg] = MPTR_NULL;
					PPCCoreCallback(cb, gggg, 0);
				}
			}

			const bool adapter0Connected = nsyshid::GameCubeAdapterDevice::IsEmulationEnabled();

			// Notify GGGG connect & power supply state transitions.
			for (uint32 gggg = 0; gggg < kMaxAdapters; ++gggg)
			{
				const sint8 conn = (gggg == 0 && adapter0Connected) ? 1 : 0;
				if (g_hpad.rt.lastNotifiedGgggConnected[gggg] != conn)
				{
					g_hpad.rt.lastNotifiedGgggConnected[gggg] = conn;
					if (g_hpad.rt.ggggConnectCallback[gggg] != MPTR_NULL)
						PPCCoreCallback(g_hpad.rt.ggggConnectCallback[gggg], gggg, static_cast<uint32>(conn));
				}
				if (g_hpad.rt.lastNotifiedPowerSupply[gggg] != conn)
				{
					g_hpad.rt.lastNotifiedPowerSupply[gggg] = conn;
					if (g_hpad.rt.powerSupplyCallback[gggg] != MPTR_NULL)
						PPCCoreCallback(g_hpad.rt.powerSupplyCallback[gggg], gggg, static_cast<uint32>(conn));
				}
			}

			// Notify per-port controller connect state transitions.
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			if (adapter0Connected)
				nsyshid::GameCubeAdapterDevice::SampleEffectivePorts(ports);

			for (uint32 chan = 0; chan < kMaxChannels; ++chan)
			{
				const bool connected = (chan < GameCube::kNumPorts) && adapter0Connected && ports[chan].IsConnected();
				const sint8 state = connected ? 1 : 0;
				if (g_hpad.rt.lastNotifiedPortConnected[chan] != state)
				{
					g_hpad.rt.lastNotifiedPortConnected[chan] = state;
					if (g_hpad.rt.connectCallback[chan] != MPTR_NULL)
						PPCCoreCallback(g_hpad.rt.connectCallback[chan], chan, static_cast<uint32>(state));
				}
			}

			// Fire sampling callback for active adapter 0.
			if (adapter0Connected && g_hpad.rt.samplingCallback[0] != MPTR_NULL)
			{
				PPCCoreCallback(g_hpad.rt.samplingCallback[0], 0u);
			}

			osLib_returnFromFunction(hCPU, 0);
		}

		void StartAlarm()
		{
			if (g_hpad.rt.alarmActive)
				return;
			coreinit::OSCreateAlarm(&g_hpad.alarm);
			const uint64 startTick = coreinit::OSGetTime();
			// 125 Hz (8 ms) periodic cadence matching WUP-028 nn_hpad.rpl
			const uint64 periodTick = coreinit::EspressoTime::GetTimerClock() * 8 / 1000;
			const MPTR handler = PPCInterpreter_makeCallableExportDepr(TickFunction);
			coreinit::OSSetPeriodicAlarm(&g_hpad.alarm, startTick, periodTick, handler);
			g_hpad.rt.alarmActive = true;
		}

		void StopAlarm()
		{
			if (!g_hpad.rt.alarmActive)
				return;
			coreinit::OSCancelAlarm(g_hpad.alarm.GetPtr());
			g_hpad.rt.alarmActive = false;
		}
	} // namespace

	sint32 HPADInit()
	{
		if (!g_hpad.rt.initialized)
		{
			ResetRuntimeState();
			g_hpad.rt.initialized = true;
			cemuLog_log(LogType::Force, "[nn_hpad] HPADInit() (adapterEnabled={})",
				nsyshid::GameCubeAdapterDevice::IsEmulationEnabled());
		}
		StartAlarm();
		return 0;
	}

	sint32 HPADShutdown()
	{
		StopAlarm();
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
			nsyshid::GameCubeAdapterDevice::ForwardPortRumble(p, false);
		g_hpad.rt.initialized = false;
		return 0;
	}

	sint32 HPADRead(uint32 chan, HPADStatus* buffers, sint32 count)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels) || !buffers || count <= 0)
			return -6;

		const uint32 ggggChan = chan / kPortsPerAdapter;
		const uint32 port = chan % kPortsPerAdapter;
		if (ggggChan != 0 || !nsyshid::GameCubeAdapterDevice::IsEmulationEnabled())
			return 0;

		std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
		nsyshid::GameCubeAdapterDevice::SampleEffectivePorts(ports);

		Rollback::EnsureWritable(buffers, sizeof(HPADStatus));
		FillHPADStatus(chan, ports[port], buffers[0]);
		return 1;
	}

	sint32 HPADControlMotor(uint32 chan, sint32 command)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels))
			return -6;
		g_hpad.rt.motorCommand[chan] = command;
		if (chan < GameCube::kNumPorts)
			nsyshid::GameCubeAdapterDevice::ForwardPortRumble(chan, command == HPAD_MOTOR_COMMAND_RUMBLE);
		return 0;
	}

	sint32 HPADRecalibrate(uint32 chan)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (chan >= static_cast<uint32>(kMaxChannels))
			return -6;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (chan < GameCube::kNumPorts && !Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->reset_device_type(0, chan);
			}
		}
#endif
		return 0;
	}

	sint32 HPADGetGGGGStatus(uint32 ggggChan, HPADGGGGStatus* status)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (ggggChan >= static_cast<uint32>(kMaxAdapters) || !status)
			return -6;

		Rollback::EnsureWritable(status, sizeof(HPADGGGGStatus));
		const bool active = (ggggChan == 0) && nsyshid::GameCubeAdapterDevice::IsEmulationEnabled();
		status->connected = active ? 1u : 0u;
		status->powerSupplyConnected = active ? 1u : 0u;
		status->active = active ? 1u : 0u;
		return 0;
	}

	MPTR HPADSetConnectCallback(uint32 chan, MPTR callback)
	{
		if (chan >= static_cast<uint32>(kMaxChannels))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.connectCallback[chan];
		g_hpad.rt.connectCallback[chan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedPortConnected[chan] = -1;
		return prev;
	}

	MPTR HPADSetGgggConnectCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.ggggConnectCallback[ggggChan];
		g_hpad.rt.ggggConnectCallback[ggggChan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedGgggConnected[ggggChan] = -1;
		return prev;
	}

	MPTR HPADSetPowerSupplyCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.powerSupplyCallback[ggggChan];
		g_hpad.rt.powerSupplyCallback[ggggChan] = callback;
		if (callback != MPTR_NULL)
			g_hpad.rt.lastNotifiedPowerSupply[ggggChan] = -1;
		return prev;
	}

	MPTR HPADSetSamplingCallback(uint32 ggggChan, MPTR callback)
	{
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return MPTR_NULL;
		const MPTR prev = g_hpad.rt.samplingCallback[ggggChan];
		g_hpad.rt.samplingCallback[ggggChan] = callback;
		return prev;
	}

	sint32 HPADResetDevice(uint32 ggggChan, MPTR callback)
	{
		if (!g_hpad.rt.initialized)
			return -5;
		if (ggggChan >= static_cast<uint32>(kMaxAdapters))
			return -6;
		g_hpad.rt.pendingResetCallback[ggggChan] = callback;
		return 0;
	}

	sint32 BETA_DEBUG_DUMP() { return 0; }
	sint32 BETA_DEBUG_GET_QUEUE_SIZE() { return 0; }
	sint32 BETA_DEBUG_GET_RAW_DATA() { return 0; }
	sint32 BETA_DEBUG_SEND_REPT_ID() { return 0; }
	sint32 BETA_DEBUG_SET_DUMP_MODE() { return 0; }

	void Rollback_CaptureState(std::vector<uint8_t>& out)
	{
		out.resize(sizeof(HPADRuntimeState));
		std::memcpy(out.data(), &g_hpad.rt, sizeof(HPADRuntimeState));
	}

	void Rollback_RestoreState(const std::vector<uint8_t>& in)
	{
		if (in.size() < sizeof(HPADRuntimeState))
			return;
		std::memcpy(&g_hpad.rt, in.data(), sizeof(HPADRuntimeState));
	}

	class : public COSModule
	{
	public:
		std::string_view GetName() override
		{
			return "nn_hpad";
		}

		void RPLMapped() override
		{
			s_hpadStaticData.Allocate();
			ResetRuntimeState();

			cafeExportRegister("nn_hpad", HPADInit, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADShutdown, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADRead, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADControlMotor, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADRecalibrate, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADGetGGGGStatus, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetConnectCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetGgggConnectCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetPowerSupplyCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADSetSamplingCallback, LogType::InputAPI);
			cafeExportRegister("nn_hpad", HPADResetDevice, LogType::InputAPI);

			cafeExportRegister("nn_hpad", BETA_DEBUG_DUMP, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_GET_QUEUE_SIZE, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_GET_RAW_DATA, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_SEND_REPT_ID, LogType::InputAPI);
			cafeExportRegister("nn_hpad", BETA_DEBUG_SET_DUMP_MODE, LogType::InputAPI);
		}

		void RPLUnmapped() override
		{
			StopAlarm();
			for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
				nsyshid::GameCubeAdapterDevice::ForwardPortRumble(p, false);
			ResetRuntimeState();
			s_hpadStaticData.Deallocate();
		}
	} s_COSNNHPADModule;

	COSModule* GetModule()
	{
		return &s_COSNNHPADModule;
	}
} // namespace nn::hpad
