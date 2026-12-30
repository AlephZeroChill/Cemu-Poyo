#include "input/api/GameCube/GameCubeControllerProvider.h"
#include "input/api/GameCube/GameCubeController.h"

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)

#include <chrono>
#include <cstring>
#ifdef _WIN32
#include <winsock2.h>
#endif
#include <libusb.h>

static_assert(sizeof(libusb_hotplug_callback_handle) == sizeof(int));

namespace
{
	int LIBUSB_CALL GCAdapterHotplugTrampoline(libusb_context* ctx, libusb_device* dev, libusb_hotplug_event event, void* user_data);
}

namespace
{
	constexpr uint16_t kVendorId = 0x057e;
	constexpr uint16_t kProductId = 0x0337;
	constexpr unsigned int kUsbTimeoutMs = 100;
	constexpr int kPollRateSampleCount = 50;
	constexpr uint64_t kReducedRateThreshold = 80;
} // namespace

GameCubeControllerProvider::GameCubeControllerProvider()
{
	for (auto& adapter : m_adapters)
	{
		for (auto& en : adapter.m_rumble_enabled)
			en.store(true, std::memory_order_relaxed);
	}

	int rc = LIBUSB_ERROR_OTHER;
#ifdef _WIN32
	// Prefer the UsbDk backend on Windows when installed (matching Dolphin's LibusbUtils),
	// allowing plug-and-play WUP-028 adapters without requiring Zadig WinUSB replacement.
	// Transparently falls back to the default WinUSB backend when UsbDk is absent.
#if defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x0100010A
	const libusb_init_option usbdkOpt{ LIBUSB_OPTION_USE_USBDK, { 0 } };
	rc = libusb_init_context(&m_context, &usbdkOpt, 1);
	if (rc != LIBUSB_SUCCESS || !m_context)
	{
		if (m_context)
		{
			libusb_exit(m_context);
			m_context = nullptr;
		}
		if (rc != LIBUSB_ERROR_NOT_FOUND && rc != LIBUSB_ERROR_NOT_SUPPORTED)
		{
			cemuLog_log(LogType::Force, "[GCAdapter] UsbDk init unavailable ({}), falling back to default libusb backend",
				libusb_strerror(static_cast<libusb_error>(rc)));
		}
		rc = libusb_init(&m_context);
	}
#else
	rc = libusb_init(&m_context);
	if (rc == LIBUSB_SUCCESS && m_context)
	{
		const int usbdkRc = libusb_set_option(m_context, LIBUSB_OPTION_USE_USBDK);
		if (usbdkRc != LIBUSB_SUCCESS && usbdkRc != LIBUSB_ERROR_NOT_FOUND && usbdkRc != LIBUSB_ERROR_NOT_SUPPORTED)
		{
			cemuLog_log(LogType::Force, "[GCAdapter] LIBUSB_OPTION_USE_USBDK returned: {}",
				libusb_strerror(static_cast<libusb_error>(usbdkRc)));
		}
	}
#endif
#else
	rc = libusb_init(&m_context);
#endif
	if (rc != LIBUSB_SUCCESS || !m_context)
	{
		cemuLog_log(LogType::Force, "[GCAdapter] libusb_init failed: {}", libusb_strerror(static_cast<libusb_error>(rc)));
		throw std::runtime_error("libusb_init failed for GameCubeControllerProvider");
	}

	m_hotplug_enabled = (libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG) != 0);
	if (m_hotplug_enabled)
	{
		libusb_hotplug_callback_handle handle = 0;
		const int hp = libusb_hotplug_register_callback(
			m_context,
			static_cast<libusb_hotplug_event>(LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT),
			LIBUSB_HOTPLUG_NO_FLAGS,
			kVendorId,
			kProductId,
			LIBUSB_HOTPLUG_MATCH_ANY,
			&GCAdapterHotplugTrampoline,
			this,
			&handle);
		m_callback_handle = static_cast<int>(handle);
		if (hp != LIBUSB_SUCCESS)
		{
			cemuLog_log(LogType::Force, "[GCAdapter] hotplug registration failed ({}), falling back to polling scan",
				libusb_strerror(static_cast<libusb_error>(hp)));
			m_hotplug_enabled = false;
			m_callback_handle = 0;
		}
	}

	m_running.store(true, std::memory_order_release);
	m_writer_thread = std::thread(&GameCubeControllerProvider::writer_thread, this);
	m_scan_thread = std::thread(&GameCubeControllerProvider::scan_thread, this);
}

GameCubeControllerProvider::~GameCubeControllerProvider()
{
	m_running.store(false, std::memory_order_release);

	{
		std::scoped_lock lk(m_scan_mutex);
		m_scan_requested = true;
		m_scan_cond.notify_all();
	}
	{
		std::scoped_lock lk(m_writer_mutex);
		m_rumble_changed = true;
		m_writer_cond.notify_all();
	}

	if (m_callback_handle && m_context)
	{
		libusb_hotplug_deregister_callback(m_context, static_cast<libusb_hotplug_callback_handle>(m_callback_handle));
		m_callback_handle = 0;
	}

	if (m_scan_thread.joinable())
		m_scan_thread.join();

	for (uint32 i = 0; i < kMaxAdapters; ++i)
		close_adapter(i);

	if (m_writer_thread.joinable())
		m_writer_thread.join();

	if (m_context)
	{
		libusb_exit(m_context);
		m_context = nullptr;
	}
}

std::vector<ControllerPtr> GameCubeControllerProvider::get_controllers()
{
	std::vector<ControllerPtr> result;
	const uint32 adapter_count = std::max<uint32>(get_adapter_count(), is_connected(0) ? 1u : 0u);
	for (uint32 adapter_index = 0; adapter_index < adapter_count && adapter_index < kMaxAdapters; ++adapter_index)
	{
		for (int index = 0; index < static_cast<int>(kMaxIndex); ++index)
			result.emplace_back(std::make_shared<GameCubeController>(adapter_index, index));
	}
	return result;
}

uint32 GameCubeControllerProvider::get_adapter_count() const
{
	if (!m_context)
		return 0;

	uint32 adapter_count = 0;
	libusb_device** devices = nullptr;
	const ssize_t count = libusb_get_device_list(m_context, &devices);
	if (count < 0)
		return 0;

	for (ssize_t i = 0; i < count; ++i)
	{
		if (!devices[i])
			continue;
		libusb_device_descriptor desc{};
		if (libusb_get_device_descriptor(devices[i], &desc) == LIBUSB_SUCCESS &&
		    desc.idVendor == kVendorId && desc.idProduct == kProductId)
		{
			++adapter_count;
		}
	}

	libusb_free_device_list(devices, 1);
	return adapter_count;
}

bool GameCubeControllerProvider::has_rumble_connected(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters)
		return false;
	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	return m_adapters[adapter_index].m_rumble_connected;
}

bool GameCubeControllerProvider::is_connected(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters)
		return false;
	return m_adapters[adapter_index].m_status.load(std::memory_order_acquire) == AdapterStatus::Detected;
}

GameCubeControllerProvider::AdapterStatus GameCubeControllerProvider::get_adapter_status(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters)
		return AdapterStatus::NotDetected;
	return m_adapters[adapter_index].m_status.load(std::memory_order_acquire);
}

std::string GameCubeControllerProvider::get_adapter_error(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters)
		return {};
	const int err = m_adapters[adapter_index].m_last_error.load(std::memory_order_acquire);
	if (err == LIBUSB_SUCCESS)
		return {};
	return libusb_strerror(static_cast<libusb_error>(err));
}

bool GameCubeControllerProvider::device_connected(uint32 adapter_index, uint32 port) const
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex || !is_connected(adapter_index))
		return false;
	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	return m_adapters[adapter_index].m_ports[port].controller_type != GameCube::ControllerType::None;
}

GameCube::PadStatus GameCubeControllerProvider::input(uint32 adapter_index, uint32 port)
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex || !is_connected(adapter_index))
		return {};

	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	auto& ps = m_adapters[adapter_index].m_ports[port];
	if (ps.is_new_connection)
	{
		ps.is_new_connection = false;
		return ps.origin;
	}
	return ps.status;
}

std::optional<GameCube::PadStatus> GameCubeControllerProvider::input_at(
	uint32 adapter_index, uint32 port, GameCube::Clock::time_point t)
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex || !is_connected(adapter_index))
		return GameCube::PadStatus{};

	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	auto& ps = m_adapters[adapter_index].m_ports[port];
	if (ps.is_new_connection)
	{
		ps.is_new_connection = false;
		return ps.origin;
	}
	if (const GameCube::PadStatus* pad = ps.history.At(t))
		return *pad;
	return std::nullopt;
}

GameCube::PadStatus GameCubeControllerProvider::peek(uint32 adapter_index, uint32 port) const
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex || !is_connected(adapter_index))
		return {};

	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	const auto& ps = m_adapters[adapter_index].m_ports[port];
	return ps.is_new_connection ? GameCube::PadStatus{} : ps.status;
}

std::optional<GameCube::PadStatus> GameCubeControllerProvider::origin(uint32 adapter_index, uint32 port) const
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex || !is_connected(adapter_index))
		return std::nullopt;

	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	const auto& ps = m_adapters[adapter_index].m_ports[port];
	if (ps.controller_type == GameCube::ControllerType::None)
		return std::nullopt;
	return ps.origin;
}

void GameCubeControllerProvider::reset_device_type(uint32 adapter_index, uint32 port)
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex)
		return;
	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	m_adapters[adapter_index].m_ports[port].controller_type = GameCube::ControllerType::None;
	m_adapters[adapter_index].m_ports[port].is_new_connection = false;
}

double GameCubeControllerProvider::get_poll_rate(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters || !is_connected(adapter_index))
		return 0.0;
	return m_adapters[adapter_index].m_poll_rate.load(std::memory_order_relaxed);
}

bool GameCubeControllerProvider::is_reading_at_reduced_rate(uint32 adapter_index) const
{
	if (adapter_index >= kMaxAdapters || !is_connected(adapter_index))
		return false;
	return m_adapters[adapter_index].m_consecutive_slow_transfers.load(std::memory_order_relaxed) > kReducedRateThreshold;
}

void GameCubeControllerProvider::set_rumble_enabled(uint32 adapter_index, uint32 port, bool enabled)
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex)
		return;
	m_adapters[adapter_index].m_rumble_enabled[port].store(enabled, std::memory_order_relaxed);
	if (!enabled)
		set_rumble_state(adapter_index, port, false);
}

bool GameCubeControllerProvider::is_rumble_enabled(uint32 adapter_index, uint32 port) const
{
	if (adapter_index >= kMaxAdapters || port >= kMaxIndex)
		return false;
	return m_adapters[adapter_index].m_rumble_enabled[port].load(std::memory_order_relaxed);
}

void GameCubeControllerProvider::set_rumble_state(uint32 adapter_index, uint32 index, bool state)
{
	if (adapter_index >= kMaxAdapters || index >= kMaxIndex)
		return;
	if (state && !m_adapters[adapter_index].m_rumble_enabled[index].load(std::memory_order_relaxed))
		state = false;

	// Never rumble WaveBirds (wireless)
	{
		std::scoped_lock slk(m_adapters[adapter_index].m_state_mutex);
		if (m_adapters[adapter_index].m_ports[index].controller_type == GameCube::ControllerType::Wireless)
			state = false;
	}

	const uint8_t cmd = state ? 1u : 0u;
	std::scoped_lock lk(m_writer_mutex);
	if (m_adapters[adapter_index].m_rumble_states[index] != cmd)
	{
		m_adapters[adapter_index].m_rumble_states[index] = cmd;
		m_rumble_changed = true;
		m_writer_cond.notify_all();
	}
}

void GameCubeControllerProvider::reset_rumble(uint32 adapter_index)
{
	if (adapter_index >= kMaxAdapters)
		return;
	std::scoped_lock lk(m_writer_mutex);
	m_adapters[adapter_index].m_rumble_states.fill(0);
	m_adapters[adapter_index].m_last_sent_rumble.fill(0xFF); // force send
	m_rumble_changed = true;
	m_writer_cond.notify_all();
}

void GameCubeControllerProvider::set_report_hook(ReportHook hook)
{
	m_report_hook.store(hook, std::memory_order_release);
}

void GameCubeControllerProvider::set_adapter_callback(std::function<void()> cb)
{
	std::scoped_lock lk(m_cb_mutex);
	m_adapter_callback = std::move(cb);
}

void GameCubeControllerProvider::notify_adapter_callback()
{
	std::function<void()> cb;
	{
		std::scoped_lock lk(m_cb_mutex);
		cb = m_adapter_callback;
	}
	if (cb)
		cb();
}

GameCubeControllerProvider::GCState GameCubeControllerProvider::get_state(uint32 adapter_index, uint32 index)
{
	GCState out{};
	if (adapter_index >= kMaxAdapters || index >= kMaxIndex || !is_connected(adapter_index))
		return out;

	std::scoped_lock lk(m_adapters[adapter_index].m_state_mutex);
	const auto& ps = m_adapters[adapter_index].m_ports[index];
	if (ps.controller_type == GameCube::ControllerType::None)
		return out;

	out.valid = true;
	out.type = ps.controller_type;
	out.button = ps.status.buttons;
	out.lstick_x = ps.status.stickX;
	out.lstick_y = ps.status.stickY;
	out.rstick_x = ps.status.cStickX;
	out.rstick_y = ps.status.cStickY;
	out.lstick = ps.status.triggerL;
	out.rstick = ps.status.triggerR;
	out.origin = ps.origin;
	return out;
}

#ifdef interface
#undef interface
#endif

bool GameCubeControllerProvider::try_open_adapter(uint32 adapter_index, libusb_device* dev)
{
	auto& adapter = m_adapters[adapter_index];
	libusb_device_handle* handle = nullptr;
	int ret = libusb_open(dev, &handle);
	if (ret != LIBUSB_SUCCESS)
	{
		adapter.m_last_error.store(ret, std::memory_order_release);
		adapter.m_status.store(AdapterStatus::Error, std::memory_order_release);
		cemuLog_log(LogType::Force, "[GCAdapter] libusb_open failed: {}", libusb_strerror(static_cast<libusb_error>(ret)));
		notify_adapter_callback();
		return false;
	}

#if !defined(__APPLE__)
	if (libusb_kernel_driver_active(handle, 0) == 1)
	{
		ret = libusb_detach_kernel_driver(handle, 0);
		if (ret != LIBUSB_SUCCESS && ret != LIBUSB_ERROR_NOT_SUPPORTED && ret != LIBUSB_ERROR_NOT_FOUND)
		{
			adapter.m_last_error.store(ret, std::memory_order_release);
			adapter.m_status.store(AdapterStatus::Error, std::memory_order_release);
			cemuLog_log(LogType::Force, "[GCAdapter] libusb_detach_kernel_driver failed: {}", libusb_strerror(static_cast<libusb_error>(ret)));
			libusb_close(handle);
			notify_adapter_callback();
			return false;
		}
	}
#endif

	ret = libusb_claim_interface(handle, 0);
	if (ret != LIBUSB_SUCCESS)
	{
		adapter.m_last_error.store(ret, std::memory_order_release);
		adapter.m_status.store(AdapterStatus::Error, std::memory_order_release);
		cemuLog_log(LogType::Force, "[GCAdapter] libusb_claim_interface failed: {}", libusb_strerror(static_cast<libusb_error>(ret)));
		libusb_close(handle);
		notify_adapter_callback();
		return false;
	}

	uint8 ep_in = 0x81;
	uint8 ep_out = 0x02;
	libusb_config_descriptor* config = nullptr;
	if (libusb_get_config_descriptor(dev, 0, &config) == LIBUSB_SUCCESS && config)
	{
		for (uint8 ic = 0; ic < config->bNumInterfaces; ++ic)
		{
			const auto& iface = config->interface[ic];
			for (int j = 0; j < iface.num_altsetting; ++j)
			{
				const auto& alt = iface.altsetting[j];
				for (uint8 k = 0; k < alt.bNumEndpoints; ++k)
				{
					const auto& ep = alt.endpoint[k];
					if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN)
						ep_in = ep.bEndpointAddress;
					else
						ep_out = ep.bEndpointAddress;
				}
			}
		}
		libusb_free_config_descriptor(config);
	}

	// Send WUP-028 polling start command (0x13) and initial rumble reset (0x11 0 0 0 0)
	int transferred = 0;
	uint8_t init_payload = 0x13;
	ret = libusb_interrupt_transfer(handle, ep_out, &init_payload, 1, &transferred, kUsbTimeoutMs);
	if (ret != LIBUSB_SUCCESS)
	{
		cemuLog_log(LogType::Force, "[GCAdapter] init 0x13 transfer warning: {}", libusb_strerror(static_cast<libusb_error>(ret)));
	}
	std::array<uint8_t, GameCube::kAdapterRumblePayloadSize> rumble_reset{0x11, 0, 0, 0, 0};
	libusb_interrupt_transfer(handle, ep_out, rumble_reset.data(), static_cast<int>(rumble_reset.size()), &transferred, kUsbTimeoutMs);

	{
		std::scoped_lock lk(adapter.m_handle_mutex);
		adapter.m_device_handle = handle;
		adapter.m_device = libusb_ref_device(dev);
		adapter.m_endpoint_reader = ep_in;
		adapter.m_endpoint_writer = ep_out;
	}
	{
		std::scoped_lock slk(adapter.m_state_mutex);
		for (auto& ps : adapter.m_ports)
		{
			ps = {};
		}
		adapter.m_rumble_connected = false;
	}
	{
		std::scoped_lock wlk(m_writer_mutex);
		adapter.m_rumble_states.fill(0);
		adapter.m_last_sent_rumble.fill(0);
	}

	adapter.m_last_error.store(LIBUSB_SUCCESS, std::memory_order_release);
	adapter.m_consecutive_slow_transfers.store(0, std::memory_order_relaxed);
	adapter.m_poll_rate.store(0.0, std::memory_order_relaxed);
	adapter.m_status.store(AdapterStatus::Detected, std::memory_order_release);

	adapter.m_reader_running.store(true, std::memory_order_release);
	adapter.m_reader_thread = std::thread(&GameCubeControllerProvider::reader_thread_for, this, adapter_index);

	cemuLog_log(LogType::Force, "[GCAdapter] Wii U GameCube Adapter #{} attached (epIn=0x{:02x}, epOut=0x{:02x})",
		adapter_index, ep_in, ep_out);
	notify_adapter_callback();
	return true;
}

void GameCubeControllerProvider::close_adapter(uint32 adapter_index)
{
	auto& adapter = m_adapters[adapter_index];
	adapter.m_reader_running.store(false, std::memory_order_release);
	if (adapter.m_reader_thread.joinable())
		adapter.m_reader_thread.join();

	libusb_device_handle* handle = nullptr;
	libusb_device* dev = nullptr;
	uint8 ep_out = 0x02;
	{
		std::scoped_lock lk(adapter.m_handle_mutex);
		handle = adapter.m_device_handle;
		dev = adapter.m_device;
		ep_out = adapter.m_endpoint_writer;
		adapter.m_device_handle = nullptr;
		adapter.m_device = nullptr;
	}

	if (handle)
	{
		// Best-effort rumble off before closing
		std::array<uint8_t, GameCube::kAdapterRumblePayloadSize> rumble_off{0x11, 0, 0, 0, 0};
		int transferred = 0;
		libusb_interrupt_transfer(handle, ep_out, rumble_off.data(), static_cast<int>(rumble_off.size()), &transferred, 25);
		libusb_release_interface(handle, 0);
		libusb_close(handle);
	}
	if (dev)
		libusb_unref_device(dev);

	{
		std::scoped_lock slk(adapter.m_state_mutex);
		for (auto& ps : adapter.m_ports)
			ps = {};
		adapter.m_rumble_connected = false;
	}

	adapter.m_poll_rate.store(0.0, std::memory_order_relaxed);
	adapter.m_consecutive_slow_transfers.store(0, std::memory_order_relaxed);
	const auto prev = adapter.m_status.exchange(AdapterStatus::NotDetected, std::memory_order_release);
	if (prev == AdapterStatus::Detected)
	{
		cemuLog_log(LogType::Force, "[GCAdapter] Wii U GameCube Adapter #{} detached", adapter_index);
		notify_adapter_callback();
	}
}

void GameCubeControllerProvider::scan_all_devices()
{
	if (!m_context)
		return;

	libusb_device** devices = nullptr;
	const ssize_t count = libusb_get_device_list(m_context, &devices);
	if (count < 0)
		return;

	for (ssize_t i = 0; i < count; ++i)
	{
		libusb_device* dev = devices[i];
		if (!dev)
			continue;
		libusb_device_descriptor desc{};
		if (libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS)
			continue;
		if (desc.idVendor != kVendorId || desc.idProduct != kProductId)
			continue;

		// Check if already opened in any slot
		bool already_open = false;
		for (uint32 slot = 0; slot < kMaxAdapters; ++slot)
		{
			std::scoped_lock lk(m_adapters[slot].m_handle_mutex);
			if (m_adapters[slot].m_device == dev)
			{
				already_open = true;
				break;
			}
		}
		if (already_open)
			continue;

		// Find first free slot
		for (uint32 slot = 0; slot < kMaxAdapters; ++slot)
		{
			bool free_slot = false;
			{
				std::scoped_lock lk(m_adapters[slot].m_handle_mutex);
				free_slot = (m_adapters[slot].m_device_handle == nullptr);
			}
			if (free_slot)
			{
				try_open_adapter(slot, dev);
				break;
			}
		}
	}

	libusb_free_device_list(devices, 1);
}

void GameCubeControllerProvider::scan_thread()
{
	SetThreadName("GCAdapterScan");
	scan_all_devices();

	while (m_running.load(std::memory_order_acquire))
	{
		if (m_hotplug_enabled && m_context)
		{
			timeval tv{0, 250000}; // 250ms so shutdown is responsive
			libusb_handle_events_timeout_completed(m_context, &tv, nullptr);

			bool do_scan = false;
			{
				std::scoped_lock lk(m_scan_mutex);
				do_scan = m_scan_requested;
				m_scan_requested = false;
			}
			// Reap any adapter whose reader thread exited due to transfer errors
			for (uint32 i = 0; i < kMaxAdapters; ++i)
			{
				if (!m_adapters[i].m_reader_running.load(std::memory_order_acquire) &&
				    m_adapters[i].m_status.load(std::memory_order_acquire) == AdapterStatus::Detected)
				{
					close_adapter(i);
					do_scan = true;
				}
			}
			if (do_scan)
				scan_all_devices();
		}
		else
		{
			std::unique_lock lk(m_scan_mutex);
			m_scan_cond.wait_for(lk, std::chrono::milliseconds(1000), [this] {
				return !m_running.load(std::memory_order_relaxed) || m_scan_requested;
			});
			m_scan_requested = false;
			lk.unlock();

			if (!m_running.load(std::memory_order_acquire))
				break;

			for (uint32 i = 0; i < kMaxAdapters; ++i)
			{
				if (!m_adapters[i].m_reader_running.load(std::memory_order_acquire) &&
				    m_adapters[i].m_status.load(std::memory_order_acquire) == AdapterStatus::Detected)
				{
					close_adapter(i);
				}
			}
			scan_all_devices();
		}
	}
}

void GameCubeControllerProvider::process_input_payload(uint32 adapter_index, const uint8_t* data, size_t size)
{
	if (size != GameCube::kAdapterInputPayloadSize || data[0] != GameCube::kAdapterReportId)
		return;

	const auto now = GameCube::Clock::now();
	const ReportHook hook = m_report_hook.load(std::memory_order_acquire);
	std::array<std::optional<GameCube::PadStatus>, kMaxIndex> hook_reports{};

	auto& adapter = m_adapters[adapter_index];
	{
		std::scoped_lock lk(adapter.m_state_mutex);
		bool any_rumble_power = false;

		for (uint32 port = 0; port < kMaxIndex; ++port)
		{
			const uint8_t* portBytes = data + 1 + port * 9;
			GameCube::PadStatus pad = GameCube::DecodePortPayload(portBytes);
			any_rumble_power |= pad.rumblePower;

			auto& ps = adapter.m_ports[port];
			if (pad.type != GameCube::ControllerType::None && ps.controller_type == GameCube::ControllerType::None)
			{
				GameCube::PadStatus originPad = pad;
				originPad.isOrigin = true;
				if (GameCube::HeldSticksToRest(originPad))
				{
					cemuLog_log(LogType::Force,
						"[GCAdapter] Adapter #{} port {} connected with held stick ({},{}, C {},{}); clamped origin to ({},{}, C {},{})",
						adapter_index, port + 1,
						pad.stickX, pad.stickY, pad.cStickX, pad.cStickY,
						originPad.stickX, originPad.stickY, originPad.cStickX, originPad.cStickY);
				}
				else
				{
					cemuLog_log(LogType::Force,
						"[GCAdapter] Adapter #{} port {} connected (type={}, origin stick={},{}, C={},{}, L={}, R={})",
						adapter_index, port + 1,
						pad.type == GameCube::ControllerType::Wireless ? "WaveBird" : "Wired",
						originPad.stickX, originPad.stickY, originPad.cStickX, originPad.cStickY,
						originPad.triggerL, originPad.triggerR);
				}
				ps.origin = originPad;
				ps.is_new_connection = true;
				ps.history.Clear();
			}
			else if (pad.type == GameCube::ControllerType::None && ps.controller_type != GameCube::ControllerType::None)
			{
				cemuLog_log(LogType::Force, "[GCAdapter] Adapter #{} port {} disconnected", adapter_index, port + 1);
				ps.is_new_connection = false;
				ps.history.Clear();
			}

			ps.controller_type = pad.type;
			ps.status = pad;
			ps.history.Push(now, pad);

			if (hook && pad.type != GameCube::ControllerType::None && !ps.is_new_connection)
				hook_reports[port] = pad;
		}
		adapter.m_rumble_connected = any_rumble_power;
	}

	if (hook)
	{
		for (uint32 port = 0; port < kMaxIndex; ++port)
		{
			if (hook_reports[port])
				hook(adapter_index, port, *hook_reports[port], now);
		}
	}
}

void GameCubeControllerProvider::reader_thread_for(uint32 adapter_index)
{
	SetThreadName("GCAdapterRead");
	auto& adapter = m_adapters[adapter_index];

	libusb_device_handle* handle = nullptr;
	uint8 ep_in = 0x81;
	{
		std::scoped_lock lk(adapter.m_handle_mutex);
		handle = adapter.m_device_handle;
		ep_in = adapter.m_endpoint_reader;
	}
	if (!handle)
	{
		adapter.m_reader_running.store(false, std::memory_order_release);
		return;
	}

	auto last_ok = GameCube::Clock::now();
	auto rate_start = GameCube::Clock::now();
	int rate_count = 0;
	bool last_failed = false;

	std::array<uint8_t, GameCube::kAdapterInputPayloadSize> buf{};

	while (m_running.load(std::memory_order_acquire) && adapter.m_reader_running.load(std::memory_order_acquire))
	{
		int payload_size = 0;
		const auto t0 = GameCube::Clock::now();
		const int rc = libusb_interrupt_transfer(handle, ep_in, buf.data(), static_cast<int>(buf.size()), &payload_size, kUsbTimeoutMs);
		const auto t1 = GameCube::Clock::now();

		const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
		if (elapsed_ms > 15.0)
			adapter.m_consecutive_slow_transfers.fetch_add(1, std::memory_order_relaxed);
		else
			adapter.m_consecutive_slow_transfers.store(0, std::memory_order_relaxed);

		if (rc == LIBUSB_SUCCESS)
		{
			process_input_payload(adapter_index, buf.data(), static_cast<size_t>(payload_size));
			last_ok = t1;
			last_failed = false;

			if (++rate_count == kPollRateSampleCount)
			{
				const double dt_s = std::chrono::duration<double>(t1 - rate_start).count();
				if (dt_s > 0.0)
					adapter.m_poll_rate.store(static_cast<double>(kPollRateSampleCount) / dt_s, std::memory_order_relaxed);
				rate_start = t1;
				rate_count = 0;
			}
		}
		else
		{
			if (rc == LIBUSB_ERROR_NO_DEVICE)
			{
				cemuLog_log(LogType::Force, "[GCAdapter] Adapter #{} removed during read", adapter_index);
				break;
			}
			if (last_failed)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			else if (rc != LIBUSB_ERROR_TIMEOUT)
				cemuLog_log(LogType::Force, "[GCAdapter] Read error on adapter #{}: {}", adapter_index, libusb_strerror(static_cast<libusb_error>(rc)));
			last_failed = true;

			if (std::chrono::duration_cast<std::chrono::milliseconds>(t1 - last_ok).count() > 500)
			{
				cemuLog_log(LogType::Force, "[GCAdapter] Adapter #{} transfers failing >500ms, resetting", adapter_index);
				break;
			}
		}
	}

	adapter.m_poll_rate.store(0.0, std::memory_order_relaxed);
	adapter.m_reader_running.store(false, std::memory_order_release);

	std::scoped_lock slk(m_scan_mutex);
	m_scan_requested = true;
	m_scan_cond.notify_all();
}

void GameCubeControllerProvider::writer_thread()
{
	SetThreadName("GCAdapterWrite");

	while (m_running.load(std::memory_order_acquire))
	{
		std::unique_lock lk(m_writer_mutex);
		m_writer_cond.wait_for(lk, std::chrono::milliseconds(250), [this] {
			return !m_running.load(std::memory_order_relaxed) || m_rumble_changed;
		});
		if (!m_running.load(std::memory_order_acquire))
			break;

		m_rumble_changed = false;

		for (uint32 i = 0; i < kMaxAdapters; ++i)
		{
			auto& adapter = m_adapters[i];
			if (adapter.m_rumble_states == adapter.m_last_sent_rumble)
				continue;

			const std::array<uint8_t, GameCube::kAdapterRumblePayloadSize> payload{
				0x11,
				adapter.m_rumble_states[0],
				adapter.m_rumble_states[1],
				adapter.m_rumble_states[2],
				adapter.m_rumble_states[3],
			};
			adapter.m_last_sent_rumble = adapter.m_rumble_states;
			lk.unlock();

			libusb_device_handle* handle = nullptr;
			uint8 ep_out = 0x02;
			{
				std::scoped_lock hlk(adapter.m_handle_mutex);
				handle = adapter.m_device_handle;
				ep_out = adapter.m_endpoint_writer;
			}
			if (handle && adapter.m_status.load(std::memory_order_acquire) == AdapterStatus::Detected)
			{
				int written = 0;
				const int rc = libusb_interrupt_transfer(
					handle, ep_out,
					const_cast<uint8_t*>(payload.data()),
					static_cast<int>(payload.size()),
					&written, kUsbTimeoutMs);
				if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_NO_DEVICE)
				{
					cemuLog_log(LogType::Force, "[GCAdapter] Rumble write error on adapter #{}: {}",
						i, libusb_strerror(static_cast<libusb_error>(rc)));
				}
			}

			lk.lock();
		}
	}
}

void GameCubeControllerProvider::on_hotplug_event(libusb_device* dev, bool arrived)
{
	if (!m_running.load(std::memory_order_relaxed))
		return;

	if (arrived)
	{
		std::scoped_lock lk(m_scan_mutex);
		m_scan_requested = true;
		m_scan_cond.notify_all();
	}
	else
	{
		for (uint32 i = 0; i < kMaxAdapters; ++i)
		{
			bool match = false;
			{
				std::scoped_lock lk(m_adapters[i].m_handle_mutex);
				match = (m_adapters[i].m_device == dev);
			}
			if (match)
			{
				m_adapters[i].m_reader_running.store(false, std::memory_order_release);
				std::scoped_lock lk(m_scan_mutex);
				m_scan_requested = true;
				m_scan_cond.notify_all();
			}
		}
	}
}

namespace
{
	int LIBUSB_CALL GCAdapterHotplugTrampoline(
		libusb_context* /*ctx*/, libusb_device* dev, libusb_hotplug_event event, void* user_data)
	{
		auto* self = static_cast<GameCubeControllerProvider*>(user_data);
		if (self)
			self->on_hotplug_event(dev, event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED);
		return 0;
	}
} // namespace

#endif
