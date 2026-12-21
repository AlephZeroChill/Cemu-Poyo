#pragma once

#include "Cafe/Online/Smash4/Smash4Online.h"
#include "util/math/vector2.h"

namespace Smash4OverlayUi
{
	void Render(const Smash4Online::OverlayHudState& s4, const Vector2f& windowSize, float fontSize);
}
