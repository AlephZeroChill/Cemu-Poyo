#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace GameCube
{
	using Clock = std::chrono::steady_clock;

	enum class ControllerType : uint8_t
	{
		None = 0,
		Wired = 1,    // WUP-028 status bit 4 (0x10)
		Wireless = 2, // WUP-028 status bit 5 (0x20, WaveBird)
	};

	// WUP-028 raw 16-bit button bitmask (little-endian b1 | (b2 << 8)):
	// b1: bit0=A, bit1=B, bit2=X, bit3=Y, bit4=Left, bit5=Right, bit6=Down, bit7=Up
	// b2: bit0=Start, bit1=Z, bit2=R, bit3=L
	enum ButtonBits : uint16_t
	{
		BTN_A = 1u << 0,
		BTN_B = 1u << 1,
		BTN_X = 1u << 2,
		BTN_Y = 1u << 3,
		BTN_LEFT = 1u << 4,
		BTN_RIGHT = 1u << 5,
		BTN_DOWN = 1u << 6,
		BTN_UP = 1u << 7,
		BTN_START = 1u << 8,
		BTN_Z = 1u << 9,
		BTN_R = 1u << 10,
		BTN_L = 1u << 11,
		BTN_MASK = 0x0FFFu,
	};

	constexpr uint8_t kMainStickCenter = 128;
	constexpr uint8_t kCStickCenter = 128;
	constexpr uint8_t kTriggerRest = 0;

	// BrawlOnline bug #292: A stick held past this distance from 128 at connect/reconnect time
	// is clamped back to center (128) for its origin, while slight natural rest offsets stay intact.
	// Triggers keep their connect-time value so springless-trigger mods still calibrate properly.
	constexpr int kHeldStickOffCenter = 32;

	constexpr size_t kNumPorts = 4;
	constexpr size_t kAdapterInputPayloadSize = 37;
	constexpr size_t kAdapterRumblePayloadSize = 5;
	constexpr uint8_t kAdapterReportId = 0x21; // LIBUSB_DT_HID

	struct PadStatus
	{
		ControllerType type = ControllerType::None;
		bool rumblePower = false;
		bool isOrigin = false;
		uint16_t buttons = 0;
		uint8_t stickX = kMainStickCenter;
		uint8_t stickY = kMainStickCenter;
		uint8_t cStickX = kCStickCenter;
		uint8_t cStickY = kCStickCenter;
		uint8_t triggerL = kTriggerRest;
		uint8_t triggerR = kTriggerRest;

		bool IsConnected() const noexcept { return type != ControllerType::None; }

		bool operator==(const PadStatus& o) const noexcept
		{
			return type == o.type &&
			       buttons == o.buttons &&
			       stickX == o.stickX &&
			       stickY == o.stickY &&
			       cStickX == o.cStickX &&
			       cStickY == o.cStickY &&
			       triggerL == o.triggerL &&
			       triggerR == o.triggerR;
		}
		bool operator!=(const PadStatus& o) const noexcept { return !(*this == o); }

		static PadStatus Neutral(ControllerType t = ControllerType::Wired, bool rumblePwr = true) noexcept
		{
			PadStatus p{};
			p.type = t;
			p.rumblePower = rumblePwr;
			p.buttons = 0;
			p.stickX = kMainStickCenter;
			p.stickY = kMainStickCenter;
			p.cStickX = kCStickCenter;
			p.cStickY = kCStickCenter;
			p.triggerL = kTriggerRest;
			p.triggerR = kTriggerRest;
			return p;
		}
	};

	inline bool HeldSticksToRest(PadStatus& pad) noexcept
	{
		bool changed = false;
		auto clampAxis = [&changed](uint8_t& v, uint8_t center) {
			if (std::abs(static_cast<int>(v) - static_cast<int>(center)) > kHeldStickOffCenter)
			{
				v = center;
				changed = true;
			}
		};
		clampAxis(pad.stickX, kMainStickCenter);
		clampAxis(pad.stickY, kMainStickCenter);
		clampAxis(pad.cStickX, kCStickCenter);
		clampAxis(pad.cStickY, kCStickCenter);
		return changed;
	}

	inline ControllerType IdentifyControllerType(uint8_t statusByte) noexcept
	{
		if (statusByte & 0x10u)
			return ControllerType::Wired;
		if (statusByte & 0x20u)
			return ControllerType::Wireless;
		return ControllerType::None;
	}

	inline PadStatus DecodePortPayload(const uint8_t portBytes[9]) noexcept
	{
		PadStatus pad{};
		pad.type = IdentifyControllerType(portBytes[0]);
		pad.rumblePower = (portBytes[0] & 0x04u) != 0;
		if (pad.type != ControllerType::None)
		{
			pad.buttons = static_cast<uint16_t>(
				(static_cast<uint16_t>(portBytes[1]) | (static_cast<uint16_t>(portBytes[2]) << 8)) & BTN_MASK);
			pad.stickX = portBytes[3];
			pad.stickY = portBytes[4];
			pad.cStickX = portBytes[5];
			pad.cStickY = portBytes[6];
			pad.triggerL = portBytes[7];
			pad.triggerR = portBytes[8];
		}
		return pad;
	}

	inline void EncodePortPayload(const PadStatus& pad, uint8_t outPortBytes[9]) noexcept
	{
		if (pad.type == ControllerType::None)
		{
			for (int i = 0; i < 9; ++i)
				outPortBytes[i] = 0;
			return;
		}
		uint8_t status = (pad.type == ControllerType::Wireless) ? 0x20u : 0x10u;
		if (pad.rumblePower)
			status |= 0x04u;
		outPortBytes[0] = status;
		outPortBytes[1] = static_cast<uint8_t>(pad.buttons & 0xFFu);
		outPortBytes[2] = static_cast<uint8_t>((pad.buttons >> 8) & 0x0Fu);
		outPortBytes[3] = pad.stickX;
		outPortBytes[4] = pad.stickY;
		outPortBytes[5] = pad.cStickX;
		outPortBytes[6] = pad.cStickY;
		outPortBytes[7] = pad.triggerL;
		outPortBytes[8] = pad.triggerR;
	}

	inline void EncodeAdapterReport(const std::array<PadStatus, kNumPorts>& ports,
	                                uint8_t outReport[kAdapterInputPayloadSize]) noexcept
	{
		outReport[0] = kAdapterReportId;
		for (size_t i = 0; i < kNumPorts; ++i)
			EncodePortPayload(ports[i], outReport + 1 + i * 9);
	}

	// BrawlOnline TimedHistory ring buffer: stores the last N timestamped states for InputAt(t).
	template<typename T, size_t N>
	class TimedHistory
	{
	public:
		void Push(Clock::time_point at, const T& value) noexcept
		{
			m_entries[m_next] = {at, value};
			m_next = (m_next + 1) % N;
			m_size = std::min(m_size + 1, N);
		}

		void Clear() noexcept
		{
			m_size = 0;
			m_next = 0;
		}

		bool Empty() const noexcept { return m_size == 0; }

		// Returns newest value with timestamp <= t, or nullptr if none exists.
		const T* At(Clock::time_point t) const noexcept
		{
			for (size_t i = 0; i < m_size; ++i)
			{
				const Entry& e = m_entries[(m_next + N - 1 - i) % N];
				if (e.at <= t)
					return &e.value;
			}
			return nullptr;
		}

	private:
		struct Entry
		{
			Clock::time_point at{};
			T value{};
		};
		std::array<Entry, N> m_entries{};
		size_t m_next = 0;
		size_t m_size = 0;
	};
} // namespace GameCube
