#pragma once

#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace WindowsPowerThrottling
{
	struct EcoQosThrottlingParams
	{
		uint32_t version = 1u;     // PROCESS_POWER_THROTTLING_CURRENT_VERSION
		uint32_t controlMask = 1u; // PROCESS_POWER_THROTTLING_EXECUTION_SPEED
		uint32_t stateMask = 0u;   // 0 = explicitly disable EcoQoS / Efficiency Mode
	};

	inline constexpr EcoQosThrottlingParams BuildDisableEcoQosParams() noexcept
	{
		return EcoQosThrottlingParams{ 1u, 1u, 0u };
	}

	template <typename ApplyFn>
	inline bool ApplyDisableWindowsEcoQos(ApplyFn&& applyFn) noexcept
	{
		const EcoQosThrottlingParams params = BuildDisableEcoQosParams();
		return static_cast<bool>(applyFn(params));
	}

	// Explicitly clears Windows 11 EcoQoS / Efficiency Mode (PROCESS_POWER_THROTTLING_EXECUTION_SPEED)
	// so Cemu never inherits parent launcher Efficiency Mode throttling onto hybrid P/E-core CPUs.
	// Safe no-op on non-Windows platforms.
	inline bool DisableWindowsEcoQos() noexcept
	{
#if defined(_WIN32)
		return ApplyDisableWindowsEcoQos([](const EcoQosThrottlingParams& params) noexcept -> bool {
			PROCESS_POWER_THROTTLING_STATE state{};
			static_assert(PROCESS_POWER_THROTTLING_CURRENT_VERSION == 1u);
			static_assert(PROCESS_POWER_THROTTLING_EXECUTION_SPEED == 1u);
			state.Version = params.version;
			state.ControlMask = params.controlMask;
			state.StateMask = params.stateMask;
			return SetProcessInformation(
				       GetCurrentProcess(),
				       ProcessPowerThrottling,
				       &state,
				       sizeof(state)) != FALSE;
		});
#else
		return true;
#endif
	}
} // namespace WindowsPowerThrottling
