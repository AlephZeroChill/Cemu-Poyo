#pragma once

#include "Cafe/OS/RPL/COSModule.h"

#include <cstdint>
#include <vector>

namespace nn::hpad
{
	inline constexpr sint32 kMaxAdapters = 2;
	inline constexpr sint32 kPortsPerAdapter = 4;
	inline constexpr sint32 kMaxChannels = kMaxAdapters * kPortsPerAdapter; // 8

	inline constexpr sint32 kStickAxisMin = -56;
	inline constexpr sint32 kStickAxisMax = 56;
	inline constexpr sint32 kSubstickAxisMin = -44;
	inline constexpr sint32 kSubstickAxisMax = 44;
	inline constexpr sint32 kTriggerMin = 0;
	inline constexpr sint32 kTriggerMax = 150;

	enum HPADButtons : uint32
	{
		HPAD_BUTTON_A = 0x0001,
		HPAD_BUTTON_B = 0x0002,
		HPAD_BUTTON_X = 0x0004,
		HPAD_BUTTON_Y = 0x0008,
		HPAD_BUTTON_LEFT = 0x0010,
		HPAD_BUTTON_RIGHT = 0x0020,
		HPAD_BUTTON_DOWN = 0x0040,
		HPAD_BUTTON_UP = 0x0080,
		HPAD_BUTTON_START = 0x0100,
		HPAD_TRIGGER_Z = 0x0200,
		HPAD_TRIGGER_R = 0x0400,
		HPAD_TRIGGER_L = 0x0800,

		HPAD_STICK_EMULATION_LEFT = 0x00001000,
		HPAD_STICK_EMULATION_RIGHT = 0x00002000,
		HPAD_STICK_EMULATION_DOWN = 0x00004000,
		HPAD_STICK_EMULATION_UP = 0x00008000,
		HPAD_SUBSTICK_EMULATION_LEFT = 0x00010000,
		HPAD_SUBSTICK_EMULATION_RIGHT = 0x00020000,
		HPAD_SUBSTICK_EMULATION_DOWN = 0x00040000,
		HPAD_SUBSTICK_EMULATION_UP = 0x00080000,
	};

	enum HPADMotorCommand : sint32
	{
		HPAD_MOTOR_COMMAND_STOP = 0,
		HPAD_MOTOR_COMMAND_RUMBLE = 1,
		HPAD_MOTOR_COMMAND_STOP_HARD = 2,
	};

	struct HPADStatus
	{
		/* +0x00 */ sint32be hold;
		/* +0x04 */ sint32be trigger;
		/* +0x08 */ sint32be release;
		/* +0x0C */ sint8 stickX;
		/* +0x0D */ sint8 stickY;
		/* +0x0E */ sint8 substickX;
		/* +0x0F */ sint8 substickY;
		/* +0x10 */ uint8 triggerL;
		/* +0x11 */ uint8 triggerR;
		/* +0x12 */ uint8 status;
		/* +0x13 */ uint8 pad;
		/* +0x14 */ sint32be error;
	};
	static_assert(sizeof(HPADStatus) == 0x18);

	struct HPADGGGGStatus
	{
		/* +0x00 */ uint32be connected;
		/* +0x04 */ uint32be powerSupplyConnected;
		/* +0x08 */ uint32be active;
	};
	static_assert(sizeof(HPADGGGGStatus) == 0x0C);

	void Rollback_CaptureState(std::vector<uint8_t>& out);
	void Rollback_RestoreState(const std::vector<uint8_t>& in);

	COSModule* GetModule();
} // namespace nn::hpad
