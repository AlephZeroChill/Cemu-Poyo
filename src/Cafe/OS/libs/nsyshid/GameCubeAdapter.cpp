#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"

#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/Smash4Online.h"
#include "config/CemuConfig.h"
#include "input/InputManager.h"
#include "input/api/GameCube/GameCubeControllerProvider.h"
#include "input/emulated/ProController.h"
#include "input/emulated/VPADController.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

namespace nsyshid
{
	namespace
	{
		std::mutex g_activeAdapterMutex;
		std::weak_ptr<GameCubeAdapterDevice> g_activeAdapter;

		struct GCScriptEntry
		{
			uint64_t frame = 0;
			uint8_t port = 0;
			GameCube::PadStatus pad{};
		};

		bool ShouldSuppressHostRumble()
		{
			if (Rollback::IsResimulating())
				return true;
			static const bool scriptedRun = [] {
				const char* envs[] = {
					"CEMU_GC_DISABLE_HOST_RUMBLE",
					"CEMU_GC_SCRIPT",
					"CEMU_GC_P0_SCRIPT",
					"CEMU_GC_P1_SCRIPT",
					"CEMU_NET_SCRIPT",
					"CEMU_ROLLBACK_TEST",
					"CEMU_ROLLBACK_FUZZ",
				};
				for (const char* name : envs)
				{
					if (const char* v = std::getenv(name); v && v[0] && v[0] != '0')
						return true;
				}
				return false;
			}();
			return scriptedRun;
		}

		struct GCScriptTable
		{
			bool loaded = false;
			bool hasAny = false;
			std::array<bool, GameCube::kNumPorts> portPresent{};
			std::array<std::unordered_map<uint64_t, GameCube::PadStatus>, GameCube::kNumPorts> frames;
		};

		GCScriptTable& GetScriptTable()
		{
			static GCScriptTable table;
			if (table.loaded)
				return table;
			table.loaded = true;

			auto loadSinglePortFile = [&](const char* path, uint8_t defaultPort, bool multiPort) {
				if (!path || !path[0])
					return;
				std::ifstream f(path);
				if (!f.is_open())
				{
					cemuLog_log(LogType::Force, "[GCAdapter] Failed to open script: {}", path);
					return;
				}
				std::string line;
				size_t count = 0;
				while (std::getline(f, line))
				{
					if (line.empty() || line[0] == '#')
						continue;
					std::istringstream iss(line);
					uint64_t frame = 0;
					uint32_t port = defaultPort;
					std::string btnStr;
					int lx = 128, ly = 128, cx = 128, cy = 128, tl = 0, tr = 0;
					if (multiPort)
					{
						if (!(iss >> frame >> port >> btnStr))
							continue;
					}
					else
					{
						if (!(iss >> frame >> btnStr))
							continue;
					}
					if (port >= GameCube::kNumPorts)
						continue;
					iss >> lx >> ly >> cx >> cy >> tl >> tr;

					uint32_t buttons = 0;
					try
					{
						buttons = static_cast<uint32_t>(std::stoul(btnStr, nullptr, 0));
					}
					catch (...)
					{
						continue;
					}
					GameCube::PadStatus pad = GameCube::PadStatus::Neutral();
					pad.buttons = static_cast<uint16_t>(buttons & GameCube::BTN_MASK);
					pad.stickX = static_cast<uint8_t>(std::clamp(lx, 0, 255));
					pad.stickY = static_cast<uint8_t>(std::clamp(ly, 0, 255));
					pad.cStickX = static_cast<uint8_t>(std::clamp(cx, 0, 255));
					pad.cStickY = static_cast<uint8_t>(std::clamp(cy, 0, 255));
					pad.triggerL = static_cast<uint8_t>(std::clamp(tl, 0, 255));
					pad.triggerR = static_cast<uint8_t>(std::clamp(tr, 0, 255));

					table.frames[port][frame] = pad;
					table.portPresent[port] = true;
					table.hasAny = true;
					++count;
				}
				cemuLog_log(LogType::Force, "[GCAdapter] Loaded {} script entries from {}", count, path);
			};

			// Multi-port script: `frame port btnHex [lx ly cx cy tl tr]`
			loadSinglePortFile(std::getenv("CEMU_GC_SCRIPT"), 0, true);
			// Per-port scripts: `frame btnHex [lx ly cx cy tl tr]`
			const char* portEnv[4] = {"CEMU_GC_P0_SCRIPT", "CEMU_GC_P1_SCRIPT", "CEMU_GC_P2_SCRIPT", "CEMU_GC_P3_SCRIPT"};
			for (uint8_t p = 0; p < GameCube::kNumPorts; ++p)
				loadSinglePortFile(std::getenv(portEnv[p]), p, false);

			// Optional explicit connected port count override (e.g. CEMU_GC_PORTS=2)
			if (const char* pe = std::getenv("CEMU_GC_PORTS"); pe && pe[0])
			{
				const int n = std::clamp(std::atoi(pe), 0, static_cast<int>(GameCube::kNumPorts));
				for (int p = 0; p < n; ++p)
				{
					table.portPresent[p] = true;
					table.hasAny = true;
				}
			}

			return table;
		}

		// Map a Cemu EmulatedController (VPAD or ProController) into a native 8-bit GameCube::PadStatus.
		bool SampleFromMappedController(uint32 port, GameCube::PadStatus& outPad)
		{
			auto ctrl = InputManager::instance().get_controller(port);
			if (!ctrl)
				return false;

			auto toAxisByte = [](float v) -> uint8_t {
				const float clamped = std::clamp(v, -1.0f, 1.0f);
				const int val = static_cast<int>(std::lround(128.0f + clamped * 100.0f));
				return static_cast<uint8_t>(std::clamp(val, 0, 255));
			};
			auto toTrigByte = [](float v, bool digital) -> uint8_t {
				if (digital)
					return 220;
				const float clamped = std::clamp(v, 0.0f, 1.0f);
				return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(clamped * 220.0f)), 0, 255));
			};

			GameCube::PadStatus pad = GameCube::PadStatus::Neutral();
			uint16_t btns = 0;

			if (ctrl->type() == EmulatedController::Type::VPAD)
			{
				auto* vpad = static_cast<VPADController*>(ctrl.get());
				if (vpad->is_mapping_down(VPADController::kButtonId_A)) btns |= GameCube::BTN_A;
				if (vpad->is_mapping_down(VPADController::kButtonId_B)) btns |= GameCube::BTN_B;
				if (vpad->is_mapping_down(VPADController::kButtonId_X)) btns |= GameCube::BTN_X;
				if (vpad->is_mapping_down(VPADController::kButtonId_Y)) btns |= GameCube::BTN_Y;
				if (vpad->is_mapping_down(VPADController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
				if (vpad->is_mapping_down(VPADController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
				if (vpad->is_mapping_down(VPADController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
				if (vpad->is_mapping_down(VPADController::kButtonId_Up)) btns |= GameCube::BTN_UP;
				if (vpad->is_mapping_down(VPADController::kButtonId_Plus)) btns |= GameCube::BTN_START;
				if (vpad->is_mapping_down(VPADController::kButtonId_R) || vpad->is_mapping_down(VPADController::kButtonId_Minus)) btns |= GameCube::BTN_Z;
				const bool lDown = vpad->is_mapping_down(VPADController::kButtonId_ZL) || vpad->is_mapping_down(VPADController::kButtonId_L);
				const bool rDown = vpad->is_mapping_down(VPADController::kButtonId_ZR);
				if (lDown) btns |= GameCube::BTN_L;
				if (rDown) btns |= GameCube::BTN_R;

				const glm::vec2 stick = vpad->get_axis();
				const glm::vec2 cstick = vpad->get_rotation();
				const glm::vec2 trig = vpad->get_trigger();
				pad.buttons = btns;
				pad.stickX = toAxisByte(stick.x);
				pad.stickY = toAxisByte(stick.y);
				pad.cStickX = toAxisByte(cstick.x);
				pad.cStickY = toAxisByte(cstick.y);
				pad.triggerL = toTrigByte(trig.x, lDown);
				pad.triggerR = toTrigByte(trig.y, rDown);
				outPad = pad;
				return true;
			}
			if (ctrl->type() == EmulatedController::Type::Pro)
			{
				auto* pro = static_cast<ProController*>(ctrl.get());
				if (pro->is_mapping_down(ProController::kButtonId_A)) btns |= GameCube::BTN_A;
				if (pro->is_mapping_down(ProController::kButtonId_B)) btns |= GameCube::BTN_B;
				if (pro->is_mapping_down(ProController::kButtonId_X)) btns |= GameCube::BTN_X;
				if (pro->is_mapping_down(ProController::kButtonId_Y)) btns |= GameCube::BTN_Y;
				if (pro->is_mapping_down(ProController::kButtonId_Left)) btns |= GameCube::BTN_LEFT;
				if (pro->is_mapping_down(ProController::kButtonId_Right)) btns |= GameCube::BTN_RIGHT;
				if (pro->is_mapping_down(ProController::kButtonId_Down)) btns |= GameCube::BTN_DOWN;
				if (pro->is_mapping_down(ProController::kButtonId_Up)) btns |= GameCube::BTN_UP;
				if (pro->is_mapping_down(ProController::kButtonId_Plus)) btns |= GameCube::BTN_START;
				if (pro->is_mapping_down(ProController::kButtonId_R) || pro->is_mapping_down(ProController::kButtonId_Minus)) btns |= GameCube::BTN_Z;
				const bool lDown = pro->is_mapping_down(ProController::kButtonId_ZL) || pro->is_mapping_down(ProController::kButtonId_L);
				const bool rDown = pro->is_mapping_down(ProController::kButtonId_ZR);
				if (lDown) btns |= GameCube::BTN_L;
				if (rDown) btns |= GameCube::BTN_R;

				const glm::vec2 stick = pro->get_axis();
				const glm::vec2 cstick = pro->get_rotation();
				const glm::vec2 trig = pro->get_trigger();
				pad.buttons = btns;
				pad.stickX = toAxisByte(stick.x);
				pad.stickY = toAxisByte(stick.y);
				pad.cStickX = toAxisByte(cstick.x);
				pad.cStickY = toAxisByte(cstick.y);
				pad.triggerL = toTrigByte(trig.x, lDown);
				pad.triggerR = toTrigByte(trig.y, rDown);
				outPad = pad;
				return true;
			}
			return false;
		}
	} // namespace

	std::shared_ptr<GameCubeAdapterDevice> GetActiveGameCubeAdapter()
	{
		std::scoped_lock lk(g_activeAdapterMutex);
		return g_activeAdapter.lock();
	}

	void SetActiveGameCubeAdapter(const std::shared_ptr<GameCubeAdapterDevice>& dev)
	{
		std::scoped_lock lk(g_activeAdapterMutex);
		g_activeAdapter = dev;
	}

	bool GameCubeAdapterDevice::IsEmulationEnabled()
	{
		if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] == '0')
			return false;
		if (GetConfig().emulated_usb_devices.emulate_gamecube_adapter)
			return true;
		if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] && e[0] != '0')
			return true;
		if (const char* e = std::getenv("CEMU_NET_GC"); e && e[0] && e[0] != '0')
			return true;
		if (const char* e = std::getenv("CEMU_GC_SCRIPT"); e && e[0])
			return true;
		if (const char* e = std::getenv("CEMU_GC_P0_SCRIPT"); e && e[0])
			return true;
		if (const char* e = std::getenv("CEMU_GC_P1_SCRIPT"); e && e[0])
			return true;
		// Guarantee identical nsyshid WUP-028 & BaseSnapshot topology across peers during Smash 4 Online / Netplay!
		if (Smash4Online::IsGameplayRollbackEnabled() || Rollback::IsNetEnabled())
			return true;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		// Auto-attach emulated WUP-028 if a physical USB GameCube adapter is currently connected.
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
				return true;
		}
#endif
		return false;
	}

	void GameCubeAdapterDevice::RecenterRawPad(GameCube::PadStatus& raw, const GameCube::PadStatus& orig) noexcept
	{
		auto recenterStick = [](uint8_t val, uint8_t org) -> uint8_t {
			return static_cast<uint8_t>(std::clamp(128 + static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		auto recenterTrig = [](uint8_t val, uint8_t org) -> uint8_t {
			return static_cast<uint8_t>(std::clamp(static_cast<int>(val) - static_cast<int>(org), 0, 255));
		};
		raw.stickX = recenterStick(raw.stickX, orig.stickX);
		raw.stickY = recenterStick(raw.stickY, orig.stickY);
		raw.cStickX = recenterStick(raw.cStickX, orig.cStickX);
		raw.cStickY = recenterStick(raw.cStickY, orig.cStickY);
		raw.triggerL = recenterTrig(raw.triggerL, orig.triggerL);
		raw.triggerR = recenterTrig(raw.triggerR, orig.triggerR);
	}

	uint32 GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort()
	{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
			{
				for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
				{
					if (prov->device_connected(0, p))
						return p;
				}
			}
		}
#endif
		return 0u;
	}

	bool GameCubeAdapterDevice::SampleLocalHostPad(uint32 port, GameCube::PadStatus& outPad, bool allowMappedFallback)
	{
		if (port >= GameCube::kNumPorts)
			return false;

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0) && prov->device_connected(0, port))
			{
				GameCube::PadStatus raw = prov->input(0, port);
				if (!raw.IsConnected())
					return false;
				// Recenter raw analog values relative to sanitized origin so 128/0 is always exact rest.
				const GameCube::PadStatus orig = prov->origin(0, port).value_or(GameCube::PadStatus::Neutral());
				RecenterRawPad(raw, orig);
				outPad = raw;
				return true;
			}
		}
#endif
		if (allowMappedFallback)
			return SampleFromMappedController(port, outPad);
		return false;
	}

	GameCubeAdapterDevice::GameCubeAdapterDevice()
		: Device(kVendorId, kProductId, /*interfaceIndex*/ 0, /*interfaceSubClass*/ 0, /*protocol*/ 0)
	{
		// Exact WUP-028 USB interrupt endpoint packet sizes
		m_maxPacketSizeRX = static_cast<uint16>(GameCube::kAdapterInputPayloadSize); // 37
		m_maxPacketSizeTX = static_cast<uint16>(GameCube::kAdapterRumblePayloadSize); // 5
	}

	GameCubeAdapterDevice::~GameCubeAdapterDevice()
	{
		Close();
	}

	bool GameCubeAdapterDevice::Open()
	{
		if (!m_isOpened.exchange(true, std::memory_order_acq_rel))
		{
			cemuLog_log(LogType::Force, "[GCAdapter] Emulated WUP-028 (057e:0337) opened by guest");
		}
		return true;
	}

	void GameCubeAdapterDevice::Close()
	{
		if (m_isOpened.exchange(false, std::memory_order_acq_rel))
		{
			m_pollingActive.store(false, std::memory_order_release);
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->reset_rumble(0);
			}
#endif
		}
	}

	bool GameCubeAdapterDevice::IsOpened()
	{
		return m_isOpened.load(std::memory_order_acquire);
	}

	void GameCubeAdapterDevice::SampleEffectivePorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		outPorts.fill(GameCube::PadStatus{});

		// 1. Deterministic rollback session inputs take top priority for ports 0..3 when active.
		bool anyRollbackGC = false;
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			GameCube::PadStatus rbPad{};
			if (Rollback::TryGetRollbackGCInput(static_cast<int32_t>(p), rbPad))
			{
				outPorts[p] = rbPad;
				anyRollbackGC = true;
			}
		}
		if (anyRollbackGC)
		{
			if (!Rollback::IsNetConnected() && !Rollback::IsSessionRunning())
				Smash4Online::FilterGCAdapterPorts(outPorts);
			return;
		}

		// 2. Headless script inputs (CEMU_GC_SCRIPT / CEMU_GC_P{0..3}_SCRIPT)
		const auto& script = GetScriptTable();
		if (script.hasAny)
		{
			const uint64_t f = FrameTelemetry::CurrentFrame();
			for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
			{
				if (!script.portPresent[p])
					continue;
				auto it = script.frames[p].find(f);
				if (it != script.frames[p].end())
					outPorts[p] = it->second;
				else
					outPorts[p] = GameCube::PadStatus::Neutral();
			}
			return;
		}

		// 3. During rollback netplay or active simulation lockstep, never sample non-deterministic host USB
		//    if no script/rollback GC input is active (ports remain neutral/disconnected identically on peers).
		//    Outside active lockstep (e.g. free-running Online menus/CSS/SSS), allow live GC controllers!
		if (Rollback::IsNetConnected() || Rollback::IsSessionRunning())
			return;

		// 4. Live play: prefer physical USB WUP-028 adapter ports; optionally map Cemu controllers on empty ports.
		const bool mapFallback = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers;
		for (uint32 p = 0; p < GameCube::kNumPorts; ++p)
		{
			GameCube::PadStatus pad{};
			if (SampleLocalHostPad(p, pad, mapFallback))
				outPorts[p] = pad;
		}
		Smash4Online::FilterGCAdapterPorts(outPorts);
	}

	void GameCubeAdapterDevice::ForwardPortRumble(uint32 port, bool rumble)
	{
		if (port >= GameCube::kNumPorts)
			return;
		// Never buzz physical hardware motors during rollback re-simulation or automated/scripted runs.
		if (ShouldSuppressHostRumble())
			return;
		if (Rollback::IsNetConnected() && !Rollback::ShouldDeliverHostRumbleForSlot(static_cast<int>(port)))
			return;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
			{
				const uint32 hostPort = Rollback::IsNetConnected() ? Rollback::GetLocalGCPhysicalPort() : port;
				if (hostPort < GameCube::kNumPorts)
				{
					const bool portEnabled = GetConfig().emulated_usb_devices.gamecube_adapter_rumble[hostPort];
					prov->set_rumble_state(0, hostPort, portEnabled && rumble);
				}
			}
		}
#endif
	}

	void GameCubeAdapterDevice::SyncHostRumbleFromState()
	{
		if (ShouldSuppressHostRumble())
			return;
		auto dev = GetActiveGameCubeAdapter();
		if (!dev)
			return;
		std::array<uint8_t, GameCube::kNumPorts> st{};
		{
			std::scoped_lock lk(dev->m_mutex);
			st = dev->m_rumbleState;
		}
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
			{
				const auto& cfg = GetConfig().emulated_usb_devices;
				if (Rollback::IsNetConnected())
				{
					const int localSlot = Rollback::GetLocalPlayerSlot();
					const uint32 hostPort = Rollback::GetLocalGCPhysicalPort();
					const bool want = (localSlot >= 0 && localSlot < static_cast<int>(GameCube::kNumPorts)) && (st[localSlot] == 1);
					for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
					{
						const bool on = (i == hostPort) && cfg.gamecube_adapter_rumble[i] && want;
						prov->set_rumble_state(0, i, on);
					}
				}
				else
				{
					for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						prov->set_rumble_state(0, i, cfg.gamecube_adapter_rumble[i] && (st[i] == 1));
				}
			}
		}
#endif
	}

	void GameCubeAdapterDevice::StopAllHostRumble()
	{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0))
				prov->reset_rumble(0);
		}
#endif
	}

	void GameCubeAdapterDevice::SampleAllPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& outPorts)
	{
		SampleEffectivePorts(outPorts);
	}

	bool GameCubeAdapterDevice::FillReportDeterministic(uint8* outBuf, uint32 maxLen, uint32& outBytes)
	{
		if (!outBuf || maxLen < GameCube::kAdapterInputPayloadSize)
			return false;
		std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
		SampleAllPorts(ports);
		uint8_t report[GameCube::kAdapterInputPayloadSize]{};
		GameCube::EncodeAdapterReport(ports, report);
		Rollback::EnsureWritable(outBuf, GameCube::kAdapterInputPayloadSize);
		std::memcpy(outBuf, report, GameCube::kAdapterInputPayloadSize);
		outBytes = static_cast<uint32>(GameCube::kAdapterInputPayloadSize);
		return true;
	}

	void GameCubeAdapterDevice::ApplyRumbleCommand(const uint8* data, uint32 len)
	{
		if (!data || len == 0)
			return;

		if (data[0] == 0x13)
		{
			if (!m_pollingActive.exchange(true, std::memory_order_acq_rel))
				cemuLog_log(LogType::Force, "[GCAdapter] Guest enabled WUP-028 polling (0x13)");
			return;
		}

		if (data[0] == 0x11 && len >= GameCube::kAdapterRumblePayloadSize)
		{
			{
				std::scoped_lock lk(m_mutex);
				for (size_t i = 0; i < GameCube::kNumPorts; ++i)
					m_rumbleState[i] = data[1 + i];
			}
			// Never buzz physical hardware motors during rollback re-simulation or automated/scripted runs.
			if (ShouldSuppressHostRumble())
				return;

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				if (prov->is_connected(0))
				{
					const auto& cfg = GetConfig().emulated_usb_devices;
					if (Rollback::IsNetConnected())
					{
						const int localSlot = Rollback::GetLocalPlayerSlot();
						const uint32 hostPort = Rollback::GetLocalGCPhysicalPort();
						const bool want = (localSlot >= 0 && localSlot < static_cast<int>(GameCube::kNumPorts)) && (data[1 + localSlot] == 1);
						for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						{
							const bool on = (i == hostPort) && cfg.gamecube_adapter_rumble[i] && want;
							prov->set_rumble_state(0, i, on);
						}
					}
					else
					{
						for (uint32 i = 0; i < GameCube::kNumPorts; ++i)
						{
							const bool portEnabled = cfg.gamecube_adapter_rumble[i];
							prov->set_rumble_state(0, i, portEnabled && (data[1 + i] == 1));
						}
					}
				}
			}
#endif
		}
	}

	void GameCubeAdapterDevice::HandleWriteDeterministic(const uint8* data, uint32 len)
	{
		ApplyRumbleCommand(data, len);
	}

	Device::ReadResult GameCubeAdapterDevice::Read(ReadMessage* message)
	{
		if (!message || !message->data || message->length < GameCube::kAdapterInputPayloadSize)
			return ReadResult::Error;

		// Pace non-rollback reads to avoid busy-spinning the guest HID callback thread.
		// Match real WUP-028 125 Hz (8ms) cadence, or faster (~2ms) if an overclocked physical adapter is active.
		int sleepMs = 8;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			if (prov->is_connected(0) && prov->get_poll_rate(0) > 200.0)
				sleepMs = 2;
		}
#endif
		std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));

		if (!IsOpened())
			return ReadResult::Error;

		uint32 bytes = 0;
		if (!FillReportDeterministic(message->data, message->length, bytes))
			return ReadResult::Error;
		message->bytesRead = static_cast<sint32>(bytes);
		return ReadResult::Success;
	}

	Device::WriteResult GameCubeAdapterDevice::Write(WriteMessage* message)
	{
		if (!message || !message->data)
			return WriteResult::Error;
		ApplyRumbleCommand(message->data, message->length);
		message->bytesWritten = static_cast<sint32>(message->length);
		return WriteResult::Success;
	}

	bool GameCubeAdapterDevice::GetDescriptor(uint8 descType,
	                                          uint8 /*descIndex*/,
	                                          uint16 /*lang*/,
	                                          uint8* output,
	                                          uint32 outputMaxLength)
	{
		if (!output || outputMaxLength == 0)
			return false;
		if (descType != 0x02)
		{
			std::memset(output, 0, outputMaxLength);
			return false;
		}
		// Standard WUP-028 0x29-byte USB Configuration Descriptor (bLength > 0 so HID scanners never loop).
		uint8 desc[0x29]{};
		uint8* p = desc;
		// Configuration descriptor (9 bytes)
		p[0] = 9; p[1] = 0x02;
		*reinterpret_cast<uint16be*>(p + 2) = 0x0029;
		p[4] = 1; p[5] = 1; p[6] = 0; p[7] = 0x80; p[8] = 0xFA;
		p += 9;
		// Interface descriptor (9 bytes)
		p[0] = 9; p[1] = 0x04; p[2] = 0; p[3] = 0; p[4] = 2; p[5] = 3; p[6] = 0; p[7] = 0; p[8] = 0;
		p += 9;
		// HID descriptor (9 bytes)
		p[0] = 9; p[1] = 0x21;
		*reinterpret_cast<uint16be*>(p + 2) = 0x0111;
		p[4] = 0x00; p[5] = 0x01; p[6] = 0x22;
		*reinterpret_cast<uint16be*>(p + 7) = 0x0025;
		p += 9;
		// Endpoint 0x81 IN (7 bytes, 37-byte interrupt)
		p[0] = 7; p[1] = 0x05; p[2] = 0x81; p[3] = 0x03;
		*reinterpret_cast<uint16be*>(p + 4) = static_cast<uint16>(GameCube::kAdapterInputPayloadSize);
		p[6] = 0x01;
		p += 7;
		// Endpoint 0x02 OUT (7 bytes, 5-byte interrupt)
		p[0] = 7; p[1] = 0x05; p[2] = 0x02; p[3] = 0x03;
		*reinterpret_cast<uint16be*>(p + 4) = static_cast<uint16>(GameCube::kAdapterRumblePayloadSize);
		p[6] = 0x01;

		const uint32 copyLen = std::min<uint32>(outputMaxLength, sizeof(desc));
		std::memcpy(output, desc, copyLen);
		if (outputMaxLength > copyLen)
			std::memset(output + copyLen, 0, outputMaxLength - copyLen);
		return true;
	}

	bool GameCubeAdapterDevice::SetIdle(uint8 /*ifIndex*/, uint8 /*reportId*/, uint8 /*duration*/)
	{
		return true;
	}

	bool GameCubeAdapterDevice::SetProtocol(uint8 /*ifIndex*/, uint8 /*protocol*/)
	{
		return true;
	}

	bool GameCubeAdapterDevice::SetReport(ReportMessage* message)
	{
		if (message && message->data && message->length > 0)
			ApplyRumbleCommand(message->data, message->length);
		return true;
	}

	void GameCubeAdapterDevice::CaptureRollbackState(std::vector<uint8_t>& out) const
	{
		std::scoped_lock lk(m_mutex);
		const size_t base = out.size();
		out.resize(base + 2 + GameCube::kNumPorts);
		out[base + 0] = m_isOpened.load(std::memory_order_acquire) ? 1u : 0u;
		out[base + 1] = m_pollingActive.load(std::memory_order_acquire) ? 1u : 0u;
		std::memcpy(out.data() + base + 2, m_rumbleState.data(), GameCube::kNumPorts);
	}

	void GameCubeAdapterDevice::RestoreRollbackState(const uint8_t*& p, const uint8_t* end)
	{
		if (static_cast<size_t>(end - p) < 2 + GameCube::kNumPorts)
			return;
		std::scoped_lock lk(m_mutex);
		m_isOpened.store(p[0] != 0, std::memory_order_release);
		m_pollingActive.store(p[1] != 0, std::memory_order_release);
		std::memcpy(m_rumbleState.data(), p + 2, GameCube::kNumPorts);
		p += 2 + GameCube::kNumPorts;
	}
} // namespace nsyshid
