#include "input/api/GameCube/GameCubeController.h"

#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)

#include <algorithm>

GameCubeController::GameCubeController(uint32 adapter, uint32 index)
	: base_type(fmt::format("{}_{}", adapter, index), fmt::format("Controller {}", index + 1)), m_adapter(adapter),
	  m_index(index)
{
	if (adapter > 0)
		m_display_name = fmt::format("Controller {} ({})", index + 1, adapter);

	m_settings.axis.range = 1.20f;
	m_settings.rotation.range = 1.25f;
	m_settings.trigger.range = 1.07f;
}

bool GameCubeController::is_connected()
{
	return m_provider->device_connected(m_adapter, m_index);
}

bool GameCubeController::has_rumble()
{
	return m_provider->has_rumble_connected(m_adapter);
}

void GameCubeController::start_rumble()
{
	if (m_settings.rumble <= 0)
		return;

	m_provider->set_rumble_state(m_adapter, m_index, true);
}

void GameCubeController::stop_rumble()
{
	m_provider->set_rumble_state(m_adapter, m_index, false);
}

std::string GameCubeController::get_button_name(uint64 button) const
{
	switch (button)
	{
	case kButton0: return "A";
	case kButton1: return "B";
	case kButton2: return "X";
	case kButton3: return "Y";

	case kButton4: return "Left";
	case kButton5: return "Right";
	case kButton6: return "Down";
	case kButton7: return "Up";

	case kButton8: return "Start";
	case kButton9: return "Z";

	case kButton10: return "Trigger R";
	case kButton11: return "Trigger L";
	}

	return base_type::get_button_name(button);
}

ControllerState GameCubeController::raw_state()
{
	ControllerState result{};
	if (!is_connected())
		return result;

	const auto state = m_provider->get_state(m_adapter, m_index);
	if (state.valid)
	{
		for (auto i = 0; i <= kButton11; ++i)
		{
			if (HAS_BIT(state.button, i))
				result.buttons.SetButtonState(i, true);
		}

		// Origin-calibrated normalization relative to the controller's rest position
		auto normStick = [](uint8_t raw, uint8_t originVal) -> float {
			const float delta = static_cast<float>(static_cast<int>(raw) - static_cast<int>(originVal));
			return std::clamp(delta / 100.0f, -1.0f, 1.0f);
		};
		auto normTrigger = [](uint8_t raw, uint8_t originVal) -> float {
			const float delta = static_cast<float>(std::max(0, static_cast<int>(raw) - static_cast<int>(originVal)));
			return std::clamp(delta / 200.0f, 0.0f, 1.0f);
		};

		result.axis.x = normStick(state.lstick_x, state.origin.stickX);
		result.axis.y = normStick(state.lstick_y, state.origin.stickY);

		result.rotation.x = normStick(state.rstick_x, state.origin.cStickX);
		result.rotation.y = normStick(state.rstick_y, state.origin.cStickY);

		result.trigger.x = normTrigger(state.lstick, state.origin.triggerL);
		result.trigger.y = normTrigger(state.rstick, state.origin.triggerR);
	}

	return result;
}

#endif
