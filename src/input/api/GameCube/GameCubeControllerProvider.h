#pragma once

#include "input/api/ControllerProvider.h"
#include "input/api/GameCube/GCPadStatus.h"

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

struct libusb_context;
struct libusb_device;
struct libusb_device_handle;

class GameCubeControllerProvider : public ControllerProviderBase
{
	friend class DSUController;

public:
	constexpr static size_t kMaxAdapters = 4;
	constexpr static size_t kMaxIndex = GameCube::kNumPorts;
	constexpr static size_t kPortHistorySize = 128;

	// Fired directly on the USB reader thread for every 37-byte report on every connected port
	// (excluding a new connection's first origin report). Used by RollbackNet for instant
	// hardware-driven BrawlOnline subframe input suggestions.
	using ReportHook = void (*)(uint32 adapter_index, uint32 port, const GameCube::PadStatus& status, GameCube::Clock::time_point timestamp);

	enum class AdapterStatus : uint8_t
	{
		NotDetected = 0,
		Detected = 1,
		Error = 2,
	};

	GameCubeControllerProvider();
	~GameCubeControllerProvider();

	inline static InputAPI::Type kAPIType = InputAPI::GameCube;
	InputAPI::Type api() const override { return kAPIType; }

	std::vector<std::shared_ptr<ControllerBase>> get_controllers() override;

	uint32 get_adapter_count() const;
	bool has_rumble_connected(uint32 adapter_index = 0) const;
	bool is_connected(uint32 adapter_index = 0) const;
	AdapterStatus get_adapter_status(uint32 adapter_index = 0) const;
	std::string get_adapter_error(uint32 adapter_index = 0) const;

	// BrawlOnline/Dolphin GCAdapter-compatible API
	bool device_connected(uint32 adapter_index, uint32 port) const;
	GameCube::PadStatus input(uint32 adapter_index, uint32 port);
	std::optional<GameCube::PadStatus> input_at(uint32 adapter_index, uint32 port, GameCube::Clock::time_point t);
	GameCube::PadStatus peek(uint32 adapter_index, uint32 port) const;
	std::optional<GameCube::PadStatus> origin(uint32 adapter_index, uint32 port) const;
	void reset_device_type(uint32 adapter_index, uint32 port);

	double get_poll_rate(uint32 adapter_index = 0) const;
	bool is_reading_at_reduced_rate(uint32 adapter_index = 0) const;

	void set_rumble_enabled(uint32 adapter_index, uint32 port, bool enabled);
	bool is_rumble_enabled(uint32 adapter_index, uint32 port) const;
	void set_rumble_state(uint32 adapter_index, uint32 index, bool state);
	void reset_rumble(uint32 adapter_index = 0);

	// Register/unregister a hardware report hook (nullptr clears).
	void set_report_hook(ReportHook hook);
	// Optional UI status callback on adapter attach/detach/error.
	void set_adapter_callback(std::function<void()> cb);
	void on_hotplug_event(libusb_device* dev, bool arrived);

	// Legacy GameCubeController compatibility state
	struct GCState
	{
		bool valid = false;
		GameCube::ControllerType type = GameCube::ControllerType::None;
		uint16 button = 0;

		uint8 lstick_x = GameCube::kMainStickCenter;
		uint8 lstick_y = GameCube::kMainStickCenter;

		uint8 rstick_x = GameCube::kCStickCenter;
		uint8 rstick_y = GameCube::kCStickCenter;

		uint8 lstick = GameCube::kTriggerRest;
		uint8 rstick = GameCube::kTriggerRest;

		GameCube::PadStatus origin{};
	};
	GCState get_state(uint32 adapter_index, uint32 index);

private:
	struct PortState
	{
		GameCube::PadStatus origin{};
		GameCube::PadStatus status{};
		GameCube::ControllerType controller_type = GameCube::ControllerType::None;
		bool is_new_connection = false;
		GameCube::TimedHistory<GameCube::PadStatus, kPortHistorySize> history{};
	};

	struct Adapter
	{
		mutable std::mutex m_handle_mutex;
		libusb_device_handle* m_device_handle = nullptr;
		libusb_device* m_device = nullptr;
		uint8 m_endpoint_reader = 0xFF;
		uint8 m_endpoint_writer = 0xFF;

		std::atomic<AdapterStatus> m_status{AdapterStatus::NotDetected};
		std::atomic<int> m_last_error{0};
		std::atomic<double> m_poll_rate{0.0};
		std::atomic<uint64_t> m_consecutive_slow_transfers{0};

		mutable std::mutex m_state_mutex;
		std::array<PortState, kMaxIndex> m_ports{};
		bool m_rumble_connected = false;

		std::array<std::atomic<bool>, kMaxIndex> m_rumble_enabled{};
		std::array<uint8_t, kMaxIndex> m_rumble_states{};
		std::array<uint8_t, kMaxIndex> m_last_sent_rumble{};

		std::thread m_reader_thread;
		std::atomic<bool> m_reader_running{false};
	};

	void scan_thread();
	void reader_thread_for(uint32 adapter_index);
	void writer_thread();

	bool try_open_adapter(uint32 adapter_index, libusb_device* dev);
	void close_adapter(uint32 adapter_index);
	void scan_all_devices();
	void process_input_payload(uint32 adapter_index, const uint8_t* data, size_t size);
	void send_rumble_payload_locked(Adapter& adapter, const std::array<uint8_t, GameCube::kAdapterRumblePayloadSize>& payload);
	void notify_adapter_callback();

	libusb_context* m_context = nullptr;
	bool m_hotplug_enabled = false;
	int m_callback_handle = 0;

	std::atomic<bool> m_running{false};
	std::thread m_scan_thread;
	std::thread m_writer_thread;

	std::mutex m_scan_mutex;
	std::condition_variable m_scan_cond;
	bool m_scan_requested = false;

	std::mutex m_writer_mutex;
	std::condition_variable m_writer_cond;
	bool m_rumble_changed = false;

	std::array<Adapter, kMaxAdapters> m_adapters;
	std::atomic<ReportHook> m_report_hook{nullptr};

	std::mutex m_cb_mutex;
	std::function<void()> m_adapter_callback;
};

#endif
