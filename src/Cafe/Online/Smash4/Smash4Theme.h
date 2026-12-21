#pragma once

#include <imgui.h>

#include <array>
#include <cstdint>

namespace Smash4Theme
{
	struct Palette
	{
		// Core surfaces sampled from Smash 4 com_hdr.lm & popup2.lm
		ImU32 cardFill       = IM_COL32(29, 29, 32, 240);   // #1d1d20 (com_hdr charcoal)
		ImU32 cardFillSoft   = IM_COL32(26, 26, 30, 222);   // translucent HUD pill fill
		ImU32 cardHeaderFill = IM_COL32(31, 31, 35, 248);   // #1f1f23 (popup2 dark panel)
		ImU32 cardInnerFill  = IM_COL32(18, 18, 22, 246);   // recessed display/input well
		ImU32 cardRowIdle    = IM_COL32(38, 39, 44, 232);   // #26272c row card
		ImU32 cardRowSel     = IM_COL32(58, 60, 68, 248);   // #3a3c44 selected row card
		ImU32 cardBorder     = IM_COL32(223, 223, 223, 56); // #dfdfdf soft silver bevel
		ImU32 cardBevel      = IM_COL32(95, 95, 95, 160);   // #5f5f5f popup2 bevel
		ImU32 divider        = IM_COL32(238, 238, 238, 34); // #eeeeee crisp hairline

		// Typography sampled from Smash 4 com_hdr.lm & chara_base.lm
		ImU32 textPrimary   = IM_COL32(238, 238, 238, 255); // #eeeeee
		ImU32 textSecondary = IM_COL32(192, 192, 198, 255); // #c0c0c6
		ImU32 textMuted     = IM_COL32(128, 128, 134, 255); // #808086

		// Brand & mode accents sampled from wifi_serious, wifi_enjoy, chara_ready, rule, popup2
		ImU32 accentRanked   = IM_COL32(254, 30, 30, 255);  // #fe1e1e For Glory / Ranked
		ImU32 accentUnranked = IM_COL32(8, 186, 68, 255);   // #08ba44 For Fun / Unranked
		ImU32 accentGold     = IM_COL32(255, 206, 57, 255); // #ffce39 chara_ready gold
		ImU32 accentAmber    = IM_COL32(255, 149, 57, 255); // #ff9539 chara_ready amber-orange
		ImU32 accentBlue     = IM_COL32(92, 129, 224, 255); // #5c81e0 rule royal blue
		ImU32 accentRuleGold = IM_COL32(255, 204, 0, 255);  // #ffcc00 rule gold
		ImU32 accentRed      = IM_COL32(230, 0, 0, 255);    // #e60000 popup2/chara_ready crimson
		ImU32 accentCoral    = IM_COL32(255, 148, 148, 255);// #ff9494 popup2 highlight
		ImU32 accentPurple   = IM_COL32(150, 136, 232, 255);// ruleset code accent

		// P1-P4 port colors sampled from chara_base.lm
		std::array<ImU32, 4> portColors = {
			IM_COL32(223, 0, 0, 255),   // P1 #df0000
			IM_COL32(46, 97, 223, 255), // P2 #2e61df
			IM_COL32(223, 172, 15, 255),// P3 #dfac0f
			IM_COL32(8, 187, 0, 255),   // P4 #08bb00
		};

		bool extractedFromGame = false;
	};

	struct Fonts
	{
		ImFont* display = nullptr; // Folk (Smash 4 display/header font)
		ImFont* body = nullptr;    // Gothic (Smash 4 UI body font)
		ImFont* small = nullptr;   // Gothic small (pre-downsampled for crisp 11-18px UI)
		ImFont* icons = nullptr;   // lumen_extra button glyphs (A/B/X/Y/L/R/D-Pad/+/-)
		bool ready = false;
	};

	void RequestLoad() noexcept;
	const Palette& GetPalette() noexcept;
	Fonts GetFonts() noexcept;

	// Maps short badge labels ("A", "B", "X", "Y", "L", "R", "D-Pad", "+", "-") to lumen_extra PUA codepoints.
	ImWchar ButtonIconCodepoint(const char* label) noexcept;

	// ImGui atlas lifecycle callbacks (invoked on render thread inside ImGui_PrecacheFonts / ImGui_ClearFonts).
	void RegisterAtlasFonts(ImFontAtlas* atlas, void* fallbackTtfData, int fallbackTtfSize);
	void StampAtlasPixels(ImFontAtlas* atlas, unsigned char* rgbaPixels, int atlasW, int atlasH);
	void ClearAtlasRefs();
} // namespace Smash4Theme
