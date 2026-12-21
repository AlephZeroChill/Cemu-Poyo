#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"

#include "imgui/imgui_extension.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Smash4OverlayUi
{
namespace
{
	// ---- Constants ----
	constexpr int kKeypadRows = 4;
	constexpr int kKeypadCols = 10;
	constexpr char kKeypadGrid[kKeypadRows][kKeypadCols] = {
		{ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P' },
		{ 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', '#' },
		{ 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '1', '2', '3' },
		{ '4', '5', '6', '7', '8', '9', '0', '<', '!', '+' },
	};

	// QuickChat compass sizing (ported from brawlonline.net/core/ui/src/QuickChatUI.cpp)
	constexpr float kQcTextScale = 1.35f;
	constexpr float kQcArm = 1.05f;
	constexpr float kQcPad = 1.0f;
	constexpr float kQcGap = 0.8f;
	constexpr float kQcSideMax = 10.5f;
	constexpr float kQcUpDownMin = 20.0f;
	constexpr float kQcMaxWidth = 40.0f;
	constexpr uint64_t kQcAppearMs = 120;

	// Active Smash 4 palette (extracted from mounted game files when available, with Smash 4 sampled defaults)
	const Smash4Theme::Palette& Pal() noexcept { return Smash4Theme::GetPalette(); }

	bool IsConsonantCodeCharAllowed(char c) noexcept
	{
		switch (c)
		{
		case 'B': case 'C': case 'D': case 'F': case 'G':
		case 'H': case 'J': case 'K': case 'L': case 'M':
		case 'N': case 'P': case 'Q': case 'R': case 'S':
		case 'T': case 'V': case 'W': case 'X': case 'Z':
			return true;
		default:
			return false;
		}
	}

	ImU32 PortColorU32(int slot, uint8_t alpha = 255) noexcept
	{
		const auto& pal = Pal();
		ImU32 c = (slot >= 0 && slot < 4) ? pal.portColors[static_cast<size_t>(slot)] : IM_COL32(206, 212, 224, 255);
		return (c & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
	}

	ImU32 MixColor(ImU32 a, ImU32 b, float t) noexcept
	{
		const float k = std::clamp(t, 0.0f, 1.0f);
		const auto ch = [&](int shift) -> ImU32 {
			const float ca = static_cast<float>((a >> shift) & 0xFF);
			const float cb = static_cast<float>((b >> shift) & 0xFF);
			return static_cast<ImU32>(std::clamp(ca + (cb - ca) * k + 0.5f, 0.0f, 255.0f));
		};
		return (ch(IM_COL32_R_SHIFT) << IM_COL32_R_SHIFT) |
		       (ch(IM_COL32_G_SHIFT) << IM_COL32_G_SHIFT) |
		       (ch(IM_COL32_B_SHIFT) << IM_COL32_B_SHIFT) |
		       (ch(IM_COL32_A_SHIFT) << IM_COL32_A_SHIFT);
	}

	ImU32 FadeColor(ImU32 color, float alpha) noexcept
	{
		const float a = static_cast<float>((color >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(alpha, 0.0f, 1.0f);
		return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a + 0.5f) << IM_COL32_A_SHIFT);
	}

	void AddSoftShadowRect(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1, float radius, float sc, float alpha = 1.0f)
	{
		for (int i = 3; i >= 1; --i)
		{
			const float grow = static_cast<float>(i) * 2.0f * sc;
			dl->AddRectFilled(
				ImVec2(p0.x - grow, p0.y - grow + 2.0f * sc),
				ImVec2(p1.x + grow, p1.y + grow + 2.0f * sc),
				FadeColor(IM_COL32(0, 0, 0, 42), alpha),
				radius + grow);
		}
	}

	void AddTranslucentCard(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1, float radius, float sc,
	                        ImU32 fillCol, ImU32 borderCol, float borderW = 1.0f, float shadowAlpha = 1.0f)
	{
		if (shadowAlpha > 0.0f)
			AddSoftShadowRect(dl, p0, p1, radius, sc, shadowAlpha);
		dl->AddRectFilled(p0, p1, fillCol, radius);
		// Subtle Smash 4 inner bevel sheen along upper edge
		if (p1.y - p0.y > 18.0f * sc)
		{
			const float sheenH = std::min(p1.y - p0.y - 2.0f, 18.0f * sc);
			dl->AddRectFilledMultiColor(
				ImVec2(p0.x + 1.0f, p0.y + 1.0f),
				ImVec2(p1.x - 1.0f, p0.y + sheenH),
				IM_COL32(255, 255, 255, 16), IM_COL32(255, 255, 255, 16),
				IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 0));
		}
		if (borderW > 0.0f && (borderCol & IM_COL32_A_MASK) != 0)
			dl->AddRect(p0, p1, borderCol, radius, 0, borderW);
	}

	void AddShadowText(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 col,
	                   const char* text, const char* end = nullptr, uint8_t shadowAlpha = 180)
	{
		if (!text || text == end || !*text)
			return;
		const float colAlpha = static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
		const uint8_t sa = static_cast<uint8_t>(static_cast<float>(shadowAlpha) * colAlpha + 0.5f);
		const float off = std::max(1.0f, std::round(size * 0.075f));
		dl->AddText(font, size, ImVec2(std::round(pos.x + off), std::round(pos.y + off)),
			IM_COL32(0, 0, 0, sa), text, end);
		dl->AddText(font, size, ImVec2(std::round(pos.x), std::round(pos.y)),
			col, text, end);
	}

	float CalcButtonBadgeWidth(ImFont* font, ImFont* iconFont, float badgeFontSize, const char* label)
	{
		if (!label || !*label)
			return 0.0f;
		const float h = std::ceil(badgeFontSize * 1.32f);
		if (iconFont && Smash4Theme::ButtonIconCodepoint(label) != 0)
			return std::ceil(h * 1.04f);
		if (std::strlen(label) == 1)
			return h;
		const float tw = font->CalcTextSizeA(badgeFontSize, FLT_MAX, 0.0f, label).x;
		return std::max(h, tw + badgeFontSize * 0.78f);
	}

	float DrawButtonBadge(ImDrawList* dl, ImFont* font, ImFont* iconFont, float size, const ImVec2& pos,
	                      const char* label, ImU32 bgCol, ImU32 textCol)
	{
		if (!label || !*label)
			return 0.0f;
		const float h = std::ceil(size * 1.32f);
		if (iconFont)
		{
			const ImWchar iconCp = Smash4Theme::ButtonIconCodepoint(label);
			if (iconCp != 0)
			{
				const ImFontGlyph* g = iconFont->FindGlyphNoFallback(iconCp);
				if (g)
				{
					const float iconSz = std::ceil(h * 1.08f);
					const float w = std::ceil(h * 1.04f);
					const float scale = iconSz / std::max(1.0f, iconFont->FontSize);
					const float gw = (g->X1 - g->X0) * scale;
					const float gh = (g->Y1 - g->Y0) * scale;
					const float ix = std::round(pos.x + (w - gw) * 0.5f);
					const float iy = std::round(pos.y + (h - gh) * 0.5f);
					ImU32 tint = IM_COL32(255, 255, 255, 255);
					if (std::strcmp(label, "A") == 0) tint = IM_COL32(180, 255, 200, 255);
					else if (std::strcmp(label, "B") == 0) tint = IM_COL32(255, 196, 196, 255);
					else if (std::strcmp(label, "+") == 0) tint = IM_COL32(255, 232, 186, 255);
					dl->AddImage(iconFont->ContainerAtlas->TexID,
						ImVec2(ix, iy), ImVec2(ix + gw, iy + gh),
						ImVec2(g->U0, g->V0), ImVec2(g->U1, g->V1), tint);
					return w;
				}
			}
		}

		const ImVec2 tsz = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
		const float w = CalcButtonBadgeWidth(font, nullptr, size, label);
		const float rad = h * 0.5f;

		dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bgCol, rad);
		dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), IM_COL32(238, 238, 242, 72), rad, 0, 1.0f);

		const ImVec2 tp(std::round(pos.x + (w - tsz.x) * 0.5f), std::round(pos.y + (h - tsz.y) * 0.5f));
		dl->AddText(font, size, tp, textCol, label);
		return w;
	}

	struct WrappedText
	{
		std::vector<std::pair<const char*, const char*>> lines;
		float w = 0.0f;
		float h = 0.0f;
	};

	size_t Utf8Step(const char* s, const char* end) noexcept
	{
		if (s >= end) return 0;
		const unsigned char b = static_cast<unsigned char>(*s);
		size_t n = 1;
		if ((b & 0xE0u) == 0xC0u) n = 2;
		else if ((b & 0xF0u) == 0xE0u) n = 3;
		else if ((b & 0xF8u) == 0xF0u) n = 4;
		return std::min(n, static_cast<size_t>(end - s));
	}

	WrappedText WrapText(ImFont* font, float size, const std::string& text, float maxW, float lineH)
	{
		WrappedText out;
		if (text.empty())
			return out;
		const float fontScale = (font->FontSize > 0.0f) ? (size / font->FontSize) : 1.0f;
		const char* s = text.data();
		const char* const end = s + text.size();
		while (s < end)
		{
			const char* hardNl = static_cast<const char*>(std::memchr(s, '\n', static_cast<size_t>(end - s)));
			const char* segEnd = hardNl ? hardNl : end;
			if (s == segEnd)
			{
				out.lines.emplace_back(s, s);
				s = hardNl + 1;
				continue;
			}
			const char* e = font->CalcWordWrapPositionA(fontScale, s, segEnd, std::max(8.0f, maxW));
			if (e <= s)
				e = s + std::max<size_t>(1, Utf8Step(s, segEnd));
			const char* lineEnd = e;
			while (lineEnd > s && lineEnd[-1] == ' ')
				--lineEnd;
			out.w = std::max(out.w, font->CalcTextSizeA(size, FLT_MAX, 0.0f, s, lineEnd).x);
			out.lines.emplace_back(s, lineEnd);
			s = e;
			while (s < segEnd && *s == ' ')
				++s;
			if (hardNl && s == hardNl)
				s = hardNl + 1;
		}
		out.h = static_cast<float>(out.lines.size()) * lineH;
		return out;
	}

	enum class TextAlign : uint8_t { Left, Center, Right };

	void DrawWrappedLines(ImDrawList* dl, ImFont* font, float size, const WrappedText& wt,
	                      float x, float top, float lineH, TextAlign align, ImU32 color)
	{
		float y = top;
		for (const auto& [b, e] : wt.lines)
		{
			const float lw = font->CalcTextSizeA(size, FLT_MAX, 0.0f, b, e).x;
			const float lx = (align == TextAlign::Left) ? x
				: (align == TextAlign::Center ? x - lw * 0.5f : x - lw);
			dl->AddText(font, size, ImVec2(std::round(lx), std::round(y)), color, b, e);
			y += lineH;
		}
	}

	struct ViewportCtx
	{
		ImDrawList* dl = nullptr;
		ImFont* tiny = nullptr;
		ImFont* small = nullptr;
		ImFont* med = nullptr;
		ImFont* big = nullptr;
		ImFont* title = nullptr;
		ImFont* icons = nullptr;
		float tinySz = 12.6f;
		float smallSz = 15.1f;
		float medSz = 18.4f;
		float bigSz = 24.5f;
		float titleSz = 31.7f;
		float gx = 0.0f, gy = 0.0f, gw = 1280.0f, gh = 720.0f;
		float winW = 1280.0f, winH = 720.0f;
		float sc = 1.0f;
		float px(float nx) const noexcept { return gx + nx * gw; }
		float py(float ny) const noexcept { return gy + ny * gh; }
	};

	float DrawHintToken(const ViewportCtx& v, float x, float y, const char* btnLabel,
	                    ImU32 btnBg, const char* desc, ImU32 descCol, float fontSz)
	{
		const float bSz = fontSz * 0.90f;
		const float bw = DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(x, y), btnLabel, btnBg, Pal().textPrimary);
		float cur = x + bw + 5.0f * v.sc;
		if (desc && *desc)
		{
			const float badgeH = std::ceil(bSz * 1.32f);
			const ImVec2 dsz = v.tiny->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, desc);
			v.dl->AddText(v.tiny, fontSz, ImVec2(std::round(cur), std::round(y + (badgeH - dsz.y) * 0.5f)), descCol, desc);
			cur += dsz.x + 14.0f * v.sc;
		}
		return cur;
	}

	// ---- Shared Understated BrawlOnline Modal Card Shell ----
	void RenderModalCardShell(const ViewportCtx& v, float cx, float cy, float w, float h,
	                          const std::string& title, const std::string& subtitle,
	                          ImU32 accentCol, ImU32 borderCol,
	                          float& contentX0, float& contentY0, float& innerW)
	{
		const float x0 = std::round(cx - w * 0.5f);
		const float y0 = std::round(cy - h * 0.5f);
		const float x1 = x0 + w;
		const float y1 = y0 + h;
		const float pad = 22.0f * v.sc;
		const float radius = std::round(12.0f * v.sc);

		// Subtle full-viewport dim backdrop
		v.dl->AddRectFilled(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), IM_COL32(6, 7, 11, 138));

		const auto& pal = Pal();
		AddTranslucentCard(v.dl, ImVec2(x0, y0), ImVec2(x1, y1), radius, v.sc,
			pal.cardFill, borderCol, std::max(1.0f, v.sc));

		// Subtle Smash 4 inner bevel rim
		v.dl->AddRect(ImVec2(x0 + 1.0f, y0 + 1.0f), ImVec2(x1 - 1.0f, y1 - 1.0f),
			FadeColor(pal.cardBevel, 0.30f), std::max(0.0f, radius - 1.0f), 0, 1.0f);

		// Understated thin accent strip inset along top edge
		const float accentH = std::max(2.0f, std::round(2.5f * v.sc));
		v.dl->AddRectFilled(
			ImVec2(x0 + radius, y0 + 1.0f),
			ImVec2(x1 - radius, y0 + 1.0f + accentH),
			FadeColor(accentCol, 0.90f), accentH * 0.5f);

		const float titleSz = v.bigSz * 0.88f;
		const float titleY = y0 + 18.0f * v.sc;
		AddShadowText(v.dl, v.big, titleSz, ImVec2(x0 + pad, titleY), pal.textPrimary, title.c_str());

		float headerBottom = titleY + titleSz;
		if (!subtitle.empty())
		{
			const float subSz = v.tinySz * 0.96f;
			const float subY = headerBottom + 4.0f * v.sc;
			v.dl->AddText(v.tiny, subSz, ImVec2(std::round(x0 + pad), std::round(subY)), pal.textSecondary, subtitle.c_str());
			headerBottom = subY + subSz;
		}

		const float divY = headerBottom + 12.0f * v.sc;
		v.dl->AddLine(ImVec2(x0 + pad, divY), ImVec2(x1 - pad, divY), pal.divider, 1.0f);

		contentX0 = x0 + pad;
		contentY0 = divY + 14.0f * v.sc;
		innerW = w - pad * 2.0f;
	}

	// ---- 1. Room Selection & Code Entry Modals ----
	void RenderWithFriendsModal(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const std::string title = s4.codePromptTitle.empty() ? "With Friends" : s4.codePromptTitle;
		const std::string subtitle = s4.codePromptHint.empty() ? "Choose how to play with friends" : s4.codePromptHint;

		const auto& pal = Pal();
		const float modalW = std::clamp(v.gw * 0.36f, 380.0f, 560.0f);
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float hdrH = 18.0f * v.sc + titleSz + 4.0f * v.sc + subSz + 12.0f * v.sc + 14.0f * v.sc;
		const float rowH = std::clamp(v.gh * 0.088f, 52.0f, 76.0f);
		const float rowGap = 10.0f * v.sc;
		const float footerH = 38.0f * v.sc;
		const float modalH = hdrH + 3.0f * rowH + 2.0f * rowGap + 14.0f * v.sc + footerH;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			title, subtitle, pal.accentBlue, pal.cardBorder, cx0, cy0, innerW);

		// Keep indices aligned with Smash4Online.h: 0=Direct 1v1, 1=Create Room, 2=Join Room
		const char* titles[3] = { "Direct 1v1", "Create Room (2-4P)", "Join Room" };
		const char* descs[3] = {
			"Connect to a friend using their connect code",
			"Host a 2-4 player rollback room",
			"Enter a 4-letter code to join a friend's room",
		};
		const ImU32 accents[3] = { pal.accentUnranked, pal.accentAmber, pal.accentBlue };

		int hovered = -1;
		ImGui::SetNextWindowPos(ImVec2(cx0, cy0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(innerW, 3.0f * rowH + 2.0f * rowGap + 2.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4WithFriendsModal", nullptr, flags))
		{
			for (int i = 0; i < 3; ++i)
			{
				ImGui::SetCursorPos(ImVec2(0.0f, static_cast<float>(i) * (rowH + rowGap)));
				ImGui::PushID(400 + i);
				if (ImGui::InvisibleButton("wf", ImVec2(innerW, rowH)))
					Smash4Online::ChooseWithFriendsOption(i);
				if (ImGui::IsItemHovered())
					hovered = i;
				ImGui::PopID();
			}
			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
				Smash4Online::CancelCodePrompt();
		}
		ImGui::End();
		ImGui::PopStyleVar();

		const float rowRad = std::round(8.0f * v.sc);
		const float rowTitleSz = v.medSz * 0.94f;
		const float rowDescSz = v.tinySz * 0.94f;
		for (int i = 0; i < 3; ++i)
		{
			const bool sel = (s4.withFriendsCursor == i) || (hovered == i);
			const float y = cy0 + static_cast<float>(i) * (rowH + rowGap);
			const ImU32 fill = sel ? pal.cardRowSel : pal.cardRowIdle;
			const ImU32 brd = sel ? FadeColor(accents[i], 0.80f) : FadeColor(pal.cardBorder, 0.42f);
			v.dl->AddRectFilled(ImVec2(cx0, y), ImVec2(cx0 + innerW, y + rowH), fill, rowRad);
			v.dl->AddRect(ImVec2(cx0, y), ImVec2(cx0 + innerW, y + rowH), brd, rowRad, 0, sel ? 1.6f : 1.0f);

			const float barW = 3.5f * v.sc;
			v.dl->AddRectFilled(
				ImVec2(cx0 + 1.0f, y + 10.0f * v.sc),
				ImVec2(cx0 + 1.0f + barW, y + rowH - 10.0f * v.sc),
				FadeColor(accents[i], sel ? 0.95f : 0.50f), barW * 0.5f);

			const float textX = cx0 + 18.0f * v.sc;
			const float textBlockH = rowTitleSz + 4.0f * v.sc + rowDescSz;
			const float textTop = y + (rowH - textBlockH) * 0.5f;
			AddShadowText(v.dl, v.big, rowTitleSz, ImVec2(textX, textTop),
				sel ? IM_COL32(255, 255, 255, 255) : pal.textPrimary, titles[i]);
			v.dl->AddText(v.tiny, rowDescSz, ImVec2(std::round(textX), std::round(textTop + rowTitleSz + 4.0f * v.sc)),
				sel ? pal.textPrimary : pal.textSecondary, descs[i]);
		}

		// Subtle controller hints footer
		const float fy = cy0 + 3.0f * rowH + 2.0f * rowGap + 14.0f * v.sc;
		const float fSz = v.tinySz * 0.90f;
		float fx = cx0;
		fx = DrawHintToken(v, fx, fy, "D-Pad", pal.cardRowSel, "Move", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "A", pal.accentUnranked, "Confirm", pal.textSecondary, fSz);
		DrawHintToken(v, fx, fy, "B", pal.accentRed, "Back", pal.textSecondary, fSz);
	}

	void RenderKeypadModal(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool isRoomJoin = (s4.codePrompt == Smash4Online::CodePromptKind::JoinRoomCode);
		const bool isRulesetCode = (s4.codePrompt == Smash4Online::CodePromptKind::RulesetCode);
		const bool isConsonantOnly = isRoomJoin || isRulesetCode;

		const auto& pal = Pal();
		const float keySize = std::clamp(v.gw * 0.040f, 38.0f, 62.0f);
		const float keyGap = 6.0f * v.sc;
		const float gridW = static_cast<float>(kKeypadCols) * keySize + static_cast<float>(kKeypadCols - 1) * keyGap;
		const float gridH = static_cast<float>(kKeypadRows) * keySize + static_cast<float>(kKeypadRows - 1) * keyGap;
		const float dispH = std::clamp(v.gh * 0.074f, 44.0f, 68.0f);
		const bool showRecent = !isConsonantOnly && !s4.recentCodes.empty();
		const float recentH = showRecent ? (30.0f * v.sc) : 0.0f;
		const float errH = !s4.codePromptError.empty() ? (22.0f * v.sc) : 0.0f;
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float hdrH = 18.0f * v.sc + titleSz + (s4.codePromptHint.empty() ? 0.0f : (4.0f * v.sc + subSz)) + 12.0f * v.sc + 14.0f * v.sc;
		const float footerH = 42.0f * v.sc;
		const float modalW = gridW + 44.0f * v.sc;
		const float modalH = hdrH + dispH + 8.0f * v.sc + errH + recentH + gridH + footerH + 14.0f * v.sc;

		const ImU32 accentCol = isRoomJoin ? pal.accentAmber : (isRulesetCode ? pal.accentPurple : pal.accentUnranked);
		const std::string fallbackTitle = isRoomJoin ? "Join Room"
			: (isRulesetCode ? "Ruleset Code" : "Direct Connect");
		const ImU32 borderCol = !s4.codePromptError.empty() ? FadeColor(pal.accentRed, 0.78f) : pal.cardBorder;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			s4.codePromptTitle.empty() ? fallbackTitle : s4.codePromptTitle,
			s4.codePromptHint, accentCol, borderCol, cx0, cy0, innerW);
		(void)innerW;

		// Display box with typed text, blinking cursor, and inline grey ghost autocomplete
		const float dispY0 = cy0;
		const float dispY1 = dispY0 + dispH;
		const float dispRad = std::round(8.0f * v.sc);
		v.dl->AddRectFilled(ImVec2(cx0, dispY0), ImVec2(cx0 + gridW, dispY1), pal.cardInnerFill, dispRad);
		v.dl->AddRect(ImVec2(cx0, dispY0), ImVec2(cx0 + gridW, dispY1),
			!s4.codePromptError.empty() ? FadeColor(pal.accentRed, 0.80f) : FadeColor(pal.cardBorder, 0.65f),
			dispRad, 0, 1.2f);

		const float dispSz = v.titleSz * 0.86f;
		const bool empty = s4.keypadText.empty();
		const bool blink = (static_cast<int>(ImGui::GetTime() * 2.0) % 2) == 0;
		if (empty)
		{
			const char* placeholder = isRulesetCode ? "NQRBTW" : (isRoomJoin ? "KFQB" : "ABCD#123");
			const ImVec2 psz = v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, placeholder);
			v.dl->AddText(v.title, dispSz,
				ImVec2(std::round(cx0 + (gridW - psz.x) * 0.5f), std::round(dispY0 + (dispH - psz.y) * 0.5f)),
				pal.textMuted, placeholder);
		}
		else
		{
			const ImVec2 msz = v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, s4.keypadText.c_str());
			const ImVec2 gsz = s4.keypadGhostSuffix.empty() ? ImVec2(0.0f, 0.0f)
				: v.title->CalcTextSizeA(dispSz, FLT_MAX, 0.0f, s4.keypadGhostSuffix.c_str());
			const float totalW = msz.x + gsz.x;
			const float tx = std::round(cx0 + (gridW - totalW) * 0.5f);
			const float ty = std::round(dispY0 + (dispH - msz.y) * 0.5f);
			AddShadowText(v.dl, v.title, dispSz, ImVec2(tx, ty), pal.textPrimary, s4.keypadText.c_str());
			if (!s4.keypadGhostSuffix.empty())
				v.dl->AddText(v.title, dispSz, ImVec2(tx + msz.x, ty), pal.textMuted, s4.keypadGhostSuffix.c_str());
			if (blink)
			{
				const float curX = tx + msz.x + 1.0f;
				v.dl->AddRectFilled(
					ImVec2(curX, ty + 4.0f * v.sc),
					ImVec2(curX + std::max(2.0f, 2.5f * v.sc), ty + msz.y - 4.0f * v.sc),
					FadeColor(accentCol, 0.90f), 1.0f);
			}
		}

		float nextY = dispY1 + 8.0f * v.sc;
		if (!s4.codePromptError.empty())
		{
			v.dl->AddText(v.small, v.smallSz * 0.90f,
				ImVec2(std::round(cx0 + 2.0f * v.sc), std::round(nextY)),
				pal.accentCoral, s4.codePromptError.c_str());
			nextY += errH;
		}

		// Interactive ImGui window covering recent code chips + keypad grid + physical keyboard input
		int hoveredKey = -1;
		const float recentY0 = nextY;
		if (showRecent)
			nextY += recentH;
		const float gridY0 = nextY;

		ImGui::SetNextWindowPos(ImVec2(cx0, recentY0), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(gridW + 4.0f, (gridY0 + gridH) - recentY0 + 4.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4KeypadModal", nullptr, flags))
		{
			// Physical keyboard support
			ImGuiIO& io = ImGui::GetIO();
			for (int n = 0; n < io.InputQueueCharacters.Size; ++n)
			{
				const unsigned int ch = io.InputQueueCharacters[n];
				if (ch >= 0x20u && ch < 0x7Fu)
					Smash4Online::KeypadAppendChar(static_cast<char>(ch));
			}
			if (ImGui::IsKeyPressed(ImGuiKey_Backspace))
				Smash4Online::KeypadBackspace();
			if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))
				Smash4Online::SubmitCodePrompt(s4.keypadText);
			if (ImGui::IsKeyPressed(ImGuiKey_Tab))
				Smash4Online::AcceptKeypadSuggestion();
			if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
				Smash4Online::CycleKeypadSuggestion(-1);
			if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
				Smash4Online::CycleKeypadSuggestion(1);
			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				if (s4.onOnlineCss || isRulesetCode)
					Smash4Online::CancelCodePrompt();
				else
					Smash4Online::OpenCodePrompt(Smash4Online::CodePromptKind::WithFriendsMenu);
			}

			// Direct mode recent codes chips
			if (showRecent)
			{
				const char* rLbl = "Recent [L/R cycle, Z accept]:";
				const float rSz = v.tinySz * 0.88f;
				const float chipH = 22.0f * v.sc;
				const float rLblH = v.tiny->CalcTextSizeA(rSz, FLT_MAX, 0.0f, rLbl).y;
				v.dl->AddText(v.tiny, rSz,
					ImVec2(std::round(cx0 + 2.0f * v.sc), std::round(recentY0 + (chipH - rLblH) * 0.5f)),
					pal.textSecondary, rLbl);
				float rx = cx0 + v.tiny->CalcTextSizeA(rSz, FLT_MAX, 0.0f, rLbl).x + 10.0f * v.sc;
				const int maxShow = std::min<int>(5, static_cast<int>(s4.recentCodes.size()));
				for (int ri = 0; ri < maxShow; ++ri)
				{
					const ImVec2 ctxtSz = v.tiny->CalcTextSizeA(rSz, FLT_MAX, 0.0f, s4.recentCodes[ri].c_str());
					const float cw = ctxtSz.x + 16.0f * v.sc;
					if (rx + cw > cx0 + gridW)
						break;
					const bool rsel = (ri == s4.recentCodeIdx);
					ImGui::SetCursorPos(ImVec2(rx - cx0, 0.0f));
					ImGui::PushID(500 + ri);
					const bool clicked = ImGui::InvisibleButton("rc", ImVec2(cw, chipH));
					const bool rhov = ImGui::IsItemHovered();
					ImGui::PopID();
					if (clicked)
						Smash4Online::SetKeypadText(s4.recentCodes[ri]);
					const float rad = std::round(6.0f * v.sc);
					v.dl->AddRectFilled(ImVec2(rx, recentY0), ImVec2(rx + cw, recentY0 + chipH),
						(rsel || rhov) ? IM_COL32(42, 62, 54, 245) : IM_COL32(28, 31, 40, 232), rad);
					v.dl->AddRect(ImVec2(rx, recentY0), ImVec2(rx + cw, recentY0 + chipH),
						rsel ? FadeColor(accentCol, 0.85f) : (rhov ? IM_COL32(255, 255, 255, 70) : IM_COL32(255, 255, 255, 26)),
						rad, 0, rsel ? 1.4f : 1.0f);
					v.dl->AddText(v.tiny, rSz,
						ImVec2(std::round(rx + (cw - ctxtSz.x) * 0.5f), std::round(recentY0 + (chipH - ctxtSz.y) * 0.5f)),
						pal.textPrimary, s4.recentCodes[ri].c_str());
					rx += cw + 6.0f * v.sc;
				}
			}

			// 4x10 Keycap hit targets
			const float gridOffY = gridY0 - recentY0;
			for (int r = 0; r < kKeypadRows; ++r)
			{
				for (int c = 0; c < kKeypadCols; ++c)
				{
					const char raw = kKeypadGrid[r][c];
					const bool isSpecial = (raw == '<' || raw == '!' || raw == '+');
					const bool enabled = isSpecial || (!isConsonantOnly || IsConsonantCodeCharAllowed(raw));
					const float kx = static_cast<float>(c) * (keySize + keyGap);
					const float ky = gridOffY + static_cast<float>(r) * (keySize + keyGap);
					ImGui::SetCursorPos(ImVec2(kx, ky));
					ImGui::PushID(600 + r * kKeypadCols + c);
					if (ImGui::InvisibleButton("kp", ImVec2(keySize, keySize)) && enabled)
					{
						if (raw == '<') Smash4Online::KeypadBackspace();
						else if (raw == '!') Smash4Online::KeypadClear();
						else if (raw == '+') Smash4Online::SubmitCodePrompt(s4.keypadText);
						else Smash4Online::KeypadAppendChar(raw);
					}
					if (ImGui::IsItemHovered() && enabled)
						hoveredKey = r * kKeypadCols + c;
					ImGui::PopID();
				}
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();

		// Draw clean rounded 4x10 keycaps
		const float kRad = std::round(7.0f * v.sc);
		const float kSz = v.medSz * 0.92f;
		const float kSmallSz = v.tinySz * 0.92f;
		for (int r = 0; r < kKeypadRows; ++r)
		{
			for (int c = 0; c < kKeypadCols; ++c)
			{
				const char raw = kKeypadGrid[r][c];
				const bool isSpecial = (raw == '<' || raw == '!' || raw == '+');
				const bool enabled = isSpecial || (!isConsonantOnly || IsConsonantCodeCharAllowed(raw));
				const bool sel = (r == s4.keypadCursorRow && c == s4.keypadCursorCol) ||
				                 (hoveredKey == r * kKeypadCols + c);
				const float kx = cx0 + static_cast<float>(c) * (keySize + keyGap);
				const float ky = gridY0 + static_cast<float>(r) * (keySize + keyGap);

				ImU32 fill = pal.cardRowIdle;
				ImU32 brd = FadeColor(pal.cardBorder, 0.45f);
				ImU32 txtC = pal.textPrimary;
				if (!enabled)
				{
					fill = FadeColor(pal.cardInnerFill, 0.55f);
					brd = IM_COL32(255, 255, 255, 10);
					txtC = FadeColor(pal.textMuted, 0.55f);
				}
				else if (raw == '+')
				{
					fill = sel ? FadeColor(pal.accentUnranked, 0.95f) : FadeColor(pal.accentUnranked, 0.65f);
					brd = sel ? pal.textPrimary : FadeColor(pal.accentUnranked, 0.75f);
				}
				else if (raw == '<' || raw == '!')
				{
					fill = sel ? FadeColor(pal.accentRed, 0.85f) : FadeColor(pal.accentRed, 0.52f);
					brd = sel ? pal.accentCoral : FadeColor(pal.accentRed, 0.55f);
				}
				else if (sel)
				{
					fill = pal.cardRowSel;
					brd = FadeColor(accentCol, 0.92f);
				}

				v.dl->AddRectFilled(ImVec2(kx, ky), ImVec2(kx + keySize, ky + keySize), fill, kRad);
				v.dl->AddRect(ImVec2(kx, ky), ImVec2(kx + keySize, ky + keySize), brd, kRad, 0, (sel && enabled) ? 1.8f : 1.0f);

				char one[2] = { raw, '\0' };
				const char* lbl = (raw == '<') ? "DEL" : (raw == '!' ? "CLR" : (raw == '+' ? "OK" : one));
				ImFont* kf = isSpecial ? v.tiny : v.med;
				const float useSz = isSpecial ? kSmallSz : kSz;
				const ImVec2 lsz = kf->CalcTextSizeA(useSz, FLT_MAX, 0.0f, lbl);
				v.dl->AddText(kf, useSz,
					ImVec2(std::round(kx + (keySize - lsz.x) * 0.5f), std::round(ky + (keySize - lsz.y) * 0.5f)),
					txtC, lbl);
			}
		}

		// Footer hint strip
		const float fy = gridY0 + gridH + 12.0f * v.sc;
		const float fSz = v.tinySz * 0.88f;
		float fx = cx0;
		fx = DrawHintToken(v, fx, fy, "D-Pad", pal.cardRowSel, "Move", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "A", pal.accentUnranked, "Type", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "B", pal.accentRed, "Del/Back", pal.textSecondary, fSz);
		fx = DrawHintToken(v, fx, fy, "X", pal.cardRowSel, "Clear", pal.textSecondary, fSz);
		if (!isConsonantOnly && !s4.keypadGhostSuffix.empty())
			fx = DrawHintToken(v, fx, fy, "Z", pal.accentPurple, "Accept", pal.textSecondary, fSz);
		DrawHintToken(v, fx, fy, "START", pal.accentUnranked,
			isRoomJoin ? "Join" : (isRulesetCode ? "Apply" : "Search"), pal.textPrimary, fSz);
	}

	// Minimal fallback ping confirmation card (only when native PopupManager is not handling it)
	void RenderRankedPingPopup(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const auto& pal = Pal();
		char titleBuf[64]{};
		std::snprintf(titleBuf, sizeof(titleBuf), "High Ping: %u ms", static_cast<unsigned>(s4.pingCheckRttMs));

		const float modalW = std::clamp(v.gw * 0.34f, 340.0f, 490.0f);
		const float titleSz = v.bigSz * 0.88f;
		const float subSz = v.tinySz * 0.96f;
		const float hdrH = 18.0f * v.sc + titleSz + 4.0f * v.sc + subSz + 12.0f * v.sc + 14.0f * v.sc;
		const float askSz = v.medSz * 0.96f;
		const float btnH = 40.0f * v.sc;
		const float modalH = hdrH + askSz + 18.0f * v.sc + btnH + 22.0f * v.sc;

		float cx0 = 0.0f, cy0 = 0.0f, innerW = 0.0f;
		RenderModalCardShell(v, v.px(0.50f), v.py(0.50f), modalW, modalH,
			titleBuf, "Connection exceeds preferred ranked threshold",
			pal.accentRanked, FadeColor(pal.accentRanked, 0.60f), cx0, cy0, innerW);

		char askBuf[64]{};
		std::snprintf(askBuf, sizeof(askBuf), "Play anyway? (%ds)", std::max(0, s4.pingCheckSecondsLeft));
		const ImVec2 asz = v.med->CalcTextSizeA(askSz, FLT_MAX, 0.0f, askBuf);
		v.dl->AddText(v.med, askSz,
			ImVec2(std::round(cx0 + (innerW - asz.x) * 0.5f), std::round(cy0)),
			pal.accentGold, askBuf);

		const float rowY = cy0 + askSz + 18.0f * v.sc;
		const float rad = std::round(8.0f * v.sc);
		if (s4.pingCheckWaitingPeer)
		{
			const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(ImGui::GetTime() * 6.0));
			v.dl->AddRectFilled(ImVec2(cx0, rowY), ImVec2(cx0 + innerW, rowY + btnH), pal.cardRowIdle, rad);
			v.dl->AddRect(ImVec2(cx0, rowY), ImVec2(cx0 + innerW, rowY + btnH), FadeColor(pal.accentAmber, 0.65f * pulse), rad, 0, 1.2f);
			const char* wTxt = "Waiting for opponent...";
			const float wSz = v.smallSz * 0.94f;
			const ImVec2 wsz = v.small->CalcTextSizeA(wSz, FLT_MAX, 0.0f, wTxt);
			v.dl->AddCircleFilled(ImVec2(cx0 + (innerW - wsz.x) * 0.5f - 14.0f * v.sc, rowY + btnH * 0.5f),
				4.0f * v.sc, FadeColor(pal.accentAmber, pulse));
			v.dl->AddText(v.small, wSz,
				ImVec2(std::round(cx0 + (innerW - wsz.x) * 0.5f), std::round(rowY + (btnH - wsz.y) * 0.5f)),
				pal.textPrimary, wTxt);
			return;
		}

		const float gap = 14.0f * v.sc;
		const float bw = (innerW - gap) * 0.5f;
		int hovered = -1;
		ImGui::SetNextWindowPos(ImVec2(cx0, rowY), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(innerW, btnH + 2.0f), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		constexpr ImGuiWindowFlags flags =
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoDecoration |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
		if (ImGui::Begin("##Smash4PingPopup", nullptr, flags))
		{
			for (int i = 0; i < 2; ++i)
			{
				ImGui::SetCursorPos(ImVec2(static_cast<float>(i) * (bw + gap), 0.0f));
				ImGui::PushID(960 + i);
				if (ImGui::InvisibleButton("pg", ImVec2(bw, btnH)))
					Smash4Online::RespondRankedPingCheck(i == 0);
				if (ImGui::IsItemHovered())
					hovered = i;
				ImGui::PopID();
			}
		}
		ImGui::End();
		ImGui::PopStyleVar();

		const char* labels[2] = { "PLAY", "CANCEL" };
		for (int i = 0; i < 2; ++i)
		{
			const bool sel = (s4.pingPopupCursor == i) || (hovered == i);
			const float bx = cx0 + static_cast<float>(i) * (bw + gap);
			const ImU32 baseCol = (i == 0) ? pal.accentUnranked : pal.accentRed;
			const ImU32 fill = FadeColor(baseCol, sel ? 0.92f : 0.62f);
			const ImU32 brd = sel ? pal.textPrimary : FadeColor(baseCol, 0.60f);
			v.dl->AddRectFilled(ImVec2(bx, rowY), ImVec2(bx + bw, rowY + btnH), fill, rad);
			v.dl->AddRect(ImVec2(bx, rowY), ImVec2(bx + bw, rowY + btnH), brd, rad, 0, sel ? 1.8f : 1.0f);
			const float bSz = v.medSz * 0.92f;
			const ImVec2 lsz = v.big->CalcTextSizeA(bSz, FLT_MAX, 0.0f, labels[i]);
			AddShadowText(v.dl, v.big, bSz,
				ImVec2(bx + (bw - lsz.x) * 0.5f, rowY + (btnH - lsz.y) * 0.5f),
				pal.textPrimary, labels[i]);
		}
	}

	// ---- 2. Social / Chat Overlay ----
	// Exact QuickChatUI.cpp port (brawlonline.net/core/ui/src/QuickChatUI.cpp)
	void RenderQuickChatCompass(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.quickChatOpen)
			return;

		const uint64_t nowMs = s4.quickChatNowMs;
		const float alpha = (nowMs > 0 && nowMs >= s4.quickChatSinceMs)
			? std::min(1.0f, static_cast<float>(nowMs - s4.quickChatSinceMs) / static_cast<float>(kQcAppearMs))
			: 1.0f;

		const ImU32 accent = PortColorU32(static_cast<int>(s4.quickChatPortSlot), 255);
		ImFont* const font = v.med;
		const float t = std::round(std::clamp(v.gh * 0.022f, 13.0f, 28.0f) * kQcTextScale);
		const float lineH = std::ceil(font->CalcTextSizeA(t, FLT_MAX, 0.0f, "Ag").y);
		const float arm = std::round(kQcArm * t);
		const float dpad = 3.0f * arm;
		const float pad = kQcPad * t;
		const float gap = kQcGap * t;
		const float maxW = std::min(v.gw * 0.78f, kQcMaxWidth * t);
		const float sideMax = std::max(4.0f * t, std::min(kQcSideMax * t, (maxW - 2.0f * pad - dpad - 2.0f * gap) * 0.5f));

		// Directions: 0=Up, 1=Right, 2=Down, 3=Left
		std::array<WrappedText, 4> w;
		w[3] = WrapText(font, t, s4.quickChatGroupPhrases[3], sideMax, lineH);
		w[1] = WrapText(font, t, s4.quickChatGroupPhrases[1], sideMax, lineH);
		const float dash = 1.2f * t;
		const float sideW = std::max({ w[3].w, w[1].w, dash });
		const float middleW = 2.0f * sideW + 2.0f * gap + dpad;
		const float upDownMax = std::max(middleW, std::min(maxW - 2.0f * pad, kQcUpDownMin * t));
		w[0] = WrapText(font, t, s4.quickChatGroupPhrases[0], upDownMax, lineH);
		w[2] = WrapText(font, t, s4.quickChatGroupPhrases[2], upDownMax, lineH);

		const float noticeT = std::round(t * 0.85f);
		const float noticeLineH = std::ceil(font->CalcTextSizeA(noticeT, FLT_MAX, 0.0f, "Ag").y);
		const float innerW = std::max({ middleW, w[0].w, w[2].w });
		const WrappedText noticeW = WrapText(font, noticeT, s4.quickChatErrorNotice, innerW, noticeLineH);

		const float upH = std::max(w[0].h, lineH);
		const float downH = std::max(w[2].h, lineH);
		const float middleH = std::max({ dpad, w[3].h, w[1].h });
		const float timerH = std::max(2.0f * v.sc, std::round(0.12f * t));
		float innerH = upH + gap + middleH + gap + downH;
		if (!s4.quickChatErrorNotice.empty())
			innerH += gap * 0.8f + noticeW.h;

		const float panelW = std::ceil(innerW + 2.0f * pad);
		const float panelH = std::ceil(innerH + 2.0f * pad);
		float x0 = std::round(v.px(0.50f) - panelW * 0.5f);
		float y0 = std::round(v.py(0.50f) - panelH * 0.5f);
		x0 = std::clamp(x0, 0.0f, std::max(0.0f, v.winW - panelW));
		y0 = std::clamp(y0, 0.0f, std::max(0.0f, v.winH - panelH));
		const float x1 = x0 + panelW;
		const float y1 = y0 + panelH;
		const float radius = std::round(0.55f * t);

		const auto& pal = Pal();
		AddTranslucentCard(v.dl, ImVec2(x0, y0), ImVec2(x1, y1), radius, v.sc,
			FadeColor(pal.cardFill, alpha), FadeColor(pal.cardBorder, alpha), std::max(1.0f, v.sc), alpha);

		// 4-arm D-pad
		const float cx = std::round(x0 + pad + innerW * 0.5f);
		const float cy = std::round(y0 + pad + upH + gap + middleH * 0.5f);
		const float h = arm * 0.5f;
		const float big = arm * 1.5f;
		const float round = std::round(0.22f * arm);
		const ImU32 armCol = FadeColor(IM_COL32(64, 68, 80, 255), alpha);
		v.dl->AddRectFilled(ImVec2(cx - h, cy - big), ImVec2(cx + h, cy + big), armCol, round);
		v.dl->AddRectFilled(ImVec2(cx - big, cy - h), ImVec2(cx + big, cy + h), armCol, round);

		struct ArmDesc
		{
			ImVec2 a, b;
			ImDrawFlags corners;
			ImVec2 dir;
		};
		const std::array<ArmDesc, 4> arms = {{
			{ ImVec2(cx - h, cy - big), ImVec2(cx + h, cy - h), ImDrawFlags_RoundCornersTop, ImVec2(0.0f, -1.0f) },
			{ ImVec2(cx + h, cy - h), ImVec2(cx + big, cy + h), ImDrawFlags_RoundCornersRight, ImVec2(1.0f, 0.0f) },
			{ ImVec2(cx - h, cy + h), ImVec2(cx + h, cy + big), ImDrawFlags_RoundCornersBottom, ImVec2(0.0f, 1.0f) },
			{ ImVec2(cx - big, cy - h), ImVec2(cx - h, cy + h), ImDrawFlags_RoundCornersLeft, ImVec2(-1.0f, 0.0f) },
		}};
		const int activeGrp = std::clamp(s4.quickChatGroup, 0, 3);
		const float notch = 0.3f * arm;
		for (int d = 0; d < 4; ++d)
		{
			const ArmDesc& a = arms[d];
			const bool lit = (d == activeGrp);
			if (lit)
				v.dl->AddRectFilled(a.a, a.b, FadeColor(accent, alpha), round, a.corners);
			const ImVec2 nc((a.a.x + a.b.x) * 0.5f + a.dir.x * 0.08f * arm,
			                (a.a.y + a.b.y) * 0.5f + a.dir.y * 0.08f * arm);
			const ImVec2 tip(nc.x + a.dir.x * notch * 0.6f, nc.y + a.dir.y * notch * 0.6f);
			const ImVec2 side(-a.dir.y * notch * 0.7f, a.dir.x * notch * 0.7f);
			const ImVec2 base(nc.x - a.dir.x * notch * 0.4f, nc.y - a.dir.y * notch * 0.4f);
			v.dl->AddTriangleFilled(
				tip,
				ImVec2(base.x + side.x, base.y + side.y),
				ImVec2(base.x - side.x, base.y - side.y),
				FadeColor(lit ? IM_COL32(17, 18, 23, 220) : IM_COL32(150, 155, 172, 255), alpha));
		}
		v.dl->AddCircleFilled(ImVec2(cx, cy), 0.2f * arm, FadeColor(IM_COL32(44, 47, 56, 255), alpha));

		// Phrases (or short dash if empty)
		const ImU32 dashCol = IM_COL32(86, 90, 104, 255);
		struct Place
		{
			float x, top;
			TextAlign align;
		};
		std::array<Place, 4> places{};
		places[0] = { cx, y0 + pad + upH - std::max(w[0].h, lineH), TextAlign::Center };
		places[2] = { cx, y0 + pad + upH + gap + middleH + gap, TextAlign::Center };
		places[3] = { cx - big - gap, cy - std::max(w[3].h, lineH) * 0.5f, TextAlign::Right };
		places[1] = { cx + big + gap, cy - std::max(w[1].h, lineH) * 0.5f, TextAlign::Left };

		for (int d = 0; d < 4; ++d)
		{
			const Place& p = places[d];
			const WrappedText& m = w[d];
			if (m.lines.empty())
			{
				const float dx = (p.align == TextAlign::Left) ? p.x
					: (p.align == TextAlign::Center ? p.x - dash * 0.5f : p.x - dash);
				const float dy = std::round(p.top + lineH * 0.5f);
				const float thick = std::max(2.0f * v.sc, std::round(0.1f * t));
				v.dl->AddRectFilled(ImVec2(dx, dy - thick * 0.5f), ImVec2(dx + dash, dy + thick * 0.5f),
					FadeColor(dashCol, alpha), thick * 0.5f);
				continue;
			}
			DrawWrappedLines(v.dl, font, t, m, p.x, p.top, lineH, p.align, FadeColor(pal.textPrimary, alpha));
		}

		if (!s4.quickChatErrorNotice.empty())
		{
			const float top = y0 + pad + upH + gap + middleH + gap + downH + gap * 0.8f;
			DrawWrappedLines(v.dl, font, noticeT, noticeW, cx, top, noticeLineH,
				TextAlign::Center, FadeColor(pal.accentAmber, alpha));
		}

		// Centered shrinking decay bar along bottom edge
		const float left = x0 + radius;
		const float right = x1 - radius;
		const float ty = y1 - std::round(pad * 0.42f);
		float fill = 1.0f;
		if (s4.quickChatOpenMs > 0 && nowMs > 0 && s4.quickChatLastPressMs > 0)
		{
			const uint64_t elapsed = (nowMs >= s4.quickChatLastPressMs) ? (nowMs - s4.quickChatLastPressMs) : 0;
			const uint64_t remain = (s4.quickChatOpenMs > elapsed) ? (s4.quickChatOpenMs - elapsed) : 0;
			fill = static_cast<float>(remain) / static_cast<float>(s4.quickChatOpenMs);
		}
		v.dl->AddRectFilled(ImVec2(left, ty - timerH * 0.5f), ImVec2(right, ty + timerH * 0.5f),
			FadeColor(IM_COL32(255, 255, 255, 18), alpha), timerH * 0.5f);
		const float mid = (left + right) * 0.5f;
		const float half = (right - left) * 0.5f * fill;
		v.dl->AddRectFilled(ImVec2(mid - half, ty - timerH * 0.5f), ImVec2(mid + half, ty + timerH * 0.5f),
			FadeColor(accent, alpha * 0.85f), timerH * 0.5f);
	}

	void RenderChatFeed(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.recentChatLines.empty() && s4.quickChatBanner.empty())
			return;
		if (s4.codePrompt != Smash4Online::CodePromptKind::None)
			return;

		// Top-left during matches; bottom-left above character portraits/nameplates otherwise
		const bool growDown = (s4.state == Smash4Online::State::InMatchRollback && s4.inMatchNet);
		const float anchorX = v.px(0.020f);
		const float anchorY = growDown ? v.py(0.032f) : v.py(0.594f);

		const auto& pal = Pal();
		const float fontSz = v.smallSz * 0.90f;
		const float padX = 11.0f * v.sc;
		const float padY = 5.0f * v.sc;
		const float gap = 4.0f * v.sc;
		const float maxW = v.gw * 0.40f;
		const float rad = std::round(6.0f * v.sc);

		struct FeedEntry
		{
			std::string prefix;
			std::string text;
			ImU32 senderCol = 0;
			ImU32 bodyCol = 0;
		};
		std::vector<FeedEntry> entries;
		if (!s4.recentChatLines.empty())
		{
			const size_t start = s4.recentChatLines.size() > 3 ? (s4.recentChatLines.size() - 3) : 0;
			for (size_t i = start; i < s4.recentChatLines.size(); ++i)
			{
				const auto& msg = s4.recentChatLines[i];
				FeedEntry fe;
				fe.senderCol = pal.textPrimary;
				fe.bodyCol = pal.textPrimary;
				if (msg.kind == 2) // System
				{
					fe.senderCol = pal.accentGold;
					fe.bodyCol = IM_COL32(252, 236, 188, 255);
				}
				else if (msg.kind == 1) // Own
				{
					fe.senderCol = pal.accentBlue;
					fe.prefix = msg.sender.empty() ? "You: " : (msg.sender + ": ");
				}
				else // Peer
				{
					fe.senderCol = (msg.color > 0) ? PortColorU32(msg.color - 1, 255) : pal.textPrimary;
					fe.prefix = msg.sender.empty() ? "" : (msg.sender + ": ");
				}
				fe.text = msg.text;
				entries.push_back(std::move(fe));
			}
		}
		else
		{
			FeedEntry fe;
			fe.senderCol = pal.accentUnranked;
			fe.bodyCol = IM_COL32(210, 248, 222, 255);
			fe.text = s4.quickChatBanner;
			entries.push_back(std::move(fe));
		}

		float curY = anchorY;
		const int count = static_cast<int>(entries.size());
		for (int k = 0; k < count; ++k)
		{
			const FeedEntry& e = growDown ? entries[static_cast<size_t>(k)]
			                              : entries[static_cast<size_t>(count - 1 - k)];
			const float prefW = e.prefix.empty() ? 0.0f : v.small->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, e.prefix.c_str()).x;
			const float bodyW = v.small->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, e.text.c_str()).x;
			const float boxW = std::min(maxW, prefW + bodyW + padX * 2.0f + 3.0f * v.sc);
			const float boxH = fontSz + padY * 2.0f;
			const float by0 = growDown ? curY : (curY - boxH);

			v.dl->AddRectFilled(ImVec2(anchorX, by0), ImVec2(anchorX + boxW, by0 + boxH), IM_COL32(17, 18, 23, 212), rad);
			v.dl->AddRectFilled(ImVec2(anchorX, by0 + 4.0f * v.sc), ImVec2(anchorX + 2.5f * v.sc, by0 + boxH - 4.0f * v.sc),
				FadeColor(e.senderCol, 0.85f), 1.5f * v.sc);
			v.dl->AddRect(ImVec2(anchorX, by0), ImVec2(anchorX + boxW, by0 + boxH), IM_COL32(255, 255, 255, 24), rad, 0, 1.0f);

			const float ty = by0 + padY;
			const float textX = anchorX + padX;
			if (!e.prefix.empty())
				AddShadowText(v.dl, v.small, fontSz, ImVec2(textX, ty), e.senderCol, e.prefix.c_str());
			v.dl->PushClipRect(ImVec2(textX + prefW, by0), ImVec2(anchorX + boxW - padX * 0.6f, by0 + boxH), true);
			AddShadowText(v.dl, v.small, fontSz, ImVec2(textX + prefW, ty), e.bodyCol, e.text.c_str());
			v.dl->PopClipRect();

			curY = growDown ? (by0 + boxH + gap) : (by0 - gap);
		}
	}

	// ---- 3. Network / Ping Telemetry Overlays ----
	void RenderPracticeQueuePill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.inPracticeQueue)
			return;

		const auto& pal = Pal();
		const std::string modeLbl = s4.modeLabel.empty() ? "ONLINE" : s4.modeLabel;
		const std::string statusLbl = s4.statusLine.empty() ? "Searching for opponent" : s4.statusLine;
		const bool isUnranked = modeLbl.find("UNRANKED") != std::string::npos || modeLbl.find("Unranked") != std::string::npos;
		const bool isRanked = !isUnranked && (modeLbl.find("RANKED") != std::string::npos || modeLbl.find("Ranked") != std::string::npos);
		const ImU32 modeAccent = isRanked ? pal.accentRanked : (isUnranked ? pal.accentUnranked : pal.accentGold);
		// Pure Wii U red has lower perceived luminance on dark charcoal than emerald; lift text slightly while keeping the pill border pure For Glory red.
		const ImU32 modeTextCol = isRanked ? MixColor(pal.accentRanked, IM_COL32(255, 196, 196, 255), 0.34f) : modeAccent;
		const char* cancelBtn = s4.localPadIsGc ? "START" : "+";
		const float sz = v.smallSz * 0.90f;
		const float modeSz = v.smallSz * 0.92f;
		const float bSz = sz * 0.92f;
		const float sepW = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, "  |  ").x;
		const float wMode = v.big->CalcTextSizeA(modeSz, FLT_MAX, 0.0f, modeLbl.c_str()).x;
		const float wStatus = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, statusLbl.c_str()).x;
		const float wHold = v.tiny->CalcTextSizeA(sz, FLT_MAX, 0.0f, "Hold ").x;
		const float wBtn = CalcButtonBadgeWidth(v.tiny, v.icons, bSz, cancelBtn);
		const float wTail = v.tiny->CalcTextSizeA(sz, FLT_MAX, 0.0f, " to cancel").x;
		const float padX = 16.0f * v.sc;
		const float pillW = wMode + sepW + wStatus + sepW + wHold + wBtn + wTail + padX * 2.0f;
		const float badgeH = std::ceil(bSz * 1.32f);
		const float pillH = badgeH + 14.0f * v.sc;
		const float px0 = std::round(v.px(0.50f) - pillW * 0.5f);
		const float py0 = std::round(v.py(0.032f));

		AddTranslucentCard(v.dl, ImVec2(px0, py0), ImVec2(px0 + pillW, py0 + pillH), pillH * 0.5f, v.sc,
			pal.cardFillSoft, FadeColor(modeAccent, 0.72f), 1.3f, 0.75f);

		float tx = px0 + padX;
		const float ty = py0 + (pillH - sz) * 0.5f;
		const float mty = py0 + (pillH - modeSz) * 0.5f;
		AddShadowText(v.dl, v.big, modeSz, ImVec2(tx, mty), modeTextCol, modeLbl.c_str(), nullptr, 220);
		tx += wMode;
		v.dl->AddText(v.small, sz, ImVec2(std::round(tx), std::round(ty)), pal.textMuted, "  |  ");
		tx += sepW;
		AddShadowText(v.dl, v.small, sz, ImVec2(tx, ty), pal.textPrimary, statusLbl.c_str());
		tx += wStatus;
		v.dl->AddText(v.small, sz, ImVec2(std::round(tx), std::round(ty)), pal.textMuted, "  |  ");
		tx += sepW;
		v.dl->AddText(v.tiny, sz, ImVec2(std::round(tx), std::round(ty)), pal.textSecondary, "Hold ");
		tx += wHold;
		tx += DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(tx, py0 + (pillH - badgeH) * 0.5f), cancelBtn, pal.accentRed, pal.textPrimary);
		v.dl->AddText(v.tiny, sz, ImVec2(std::round(tx), std::round(ty)), pal.textSecondary, " to cancel");
	}

	void RenderInMatchNetPill(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.state != Smash4Online::State::InMatchRollback || !s4.inMatchNet)
			return;

		const auto& pal = Pal();
		const std::string oppName = !s4.opponentName.empty() ? s4.opponentName : "Opponent";
		const std::string pingText = (s4.opponentPingMs >= 0) ? (std::to_string(s4.opponentPingMs) + " ms") : "-- ms";
		const ImU32 pingCol = (s4.opponentPingMs < 0) ? pal.textSecondary
			: (s4.opponentPingMs < 45 ? pal.accentUnranked
			: (s4.opponentPingMs < 90 ? pal.accentGold : pal.accentRanked));
		const uint32_t gameNum = std::max<uint32_t>(1u, s4.setGameNumber);
		const std::string rbText = "RB " + std::to_string(s4.rollbackDepth) + "f";
		const std::string setText = "G" + std::to_string(gameNum) + " (" +
			std::to_string(s4.setWinsP1) + "-" + std::to_string(s4.setWinsP2) + ")";
		const std::string sep = "  |  ";

		const float sz = v.smallSz * 0.88f;
		const float wOpp = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, oppName.c_str()).x;
		const float wSep = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, sep.c_str()).x;
		const float dotArea = 12.0f * v.sc;
		const float wPing = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, pingText.c_str()).x;
		const float wRb = v.small->CalcTextSizeA(sz, FLT_MAX, 0.0f, rbText.c_str()).x;
		const float wSet = v.big->CalcTextSizeA(sz, FLT_MAX, 0.0f, setText.c_str()).x;
		const float padX = 12.0f * v.sc;
		const float pillW = wOpp + wSep + dotArea + wPing + wSep + wRb + wSep + wSet + padX * 2.0f;
		const float pillH = sz + 11.0f * v.sc;
		const float x1 = std::round(v.px(0.980f));
		const float x0 = x1 - pillW;
		const float y0 = std::round(v.py(0.088f)); // Just below Smash 4's top-right match timer
		const float rad = pillH * 0.5f;

		AddTranslucentCard(v.dl, ImVec2(x0, y0), ImVec2(x1, y0 + pillH), rad, v.sc,
			pal.cardFillSoft, FadeColor(pal.cardBorder, 0.55f), 1.0f, 0.65f);

		float tx = x0 + padX;
		const float ty = y0 + (pillH - sz) * 0.5f;
		AddShadowText(v.dl, v.small, sz, ImVec2(tx, ty), pal.textPrimary, oppName.c_str());
		tx += wOpp;
		v.dl->AddText(v.small, sz, ImVec2(std::round(tx), std::round(ty)), pal.textMuted, sep.c_str());
		tx += wSep;
		v.dl->AddCircleFilled(ImVec2(tx + 3.5f * v.sc, y0 + pillH * 0.5f), 3.4f * v.sc, pingCol);
		tx += dotArea;
		AddShadowText(v.dl, v.small, sz, ImVec2(tx, ty), pingCol, pingText.c_str());
		tx += wPing;
		v.dl->AddText(v.small, sz, ImVec2(std::round(tx), std::round(ty)), pal.textMuted, sep.c_str());
		tx += wSep;
		AddShadowText(v.dl, v.small, sz, ImVec2(tx, ty), pal.textSecondary, rbText.c_str());
		tx += wRb;
		v.dl->AddText(v.small, sz, ImVec2(std::round(tx), std::round(ty)), pal.textMuted, sep.c_str());
		tx += wSep;
		AddShadowText(v.dl, v.big, sz, ImVec2(tx, ty), pal.accentGold, setText.c_str());
	}

	void RenderNetworkNotices(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		const bool isDesync = s4.desyncDetectedInGame;
		const bool isDisc = !isDesync && s4.state == Smash4Online::State::InMatchRollback && s4.inMatchNet && s4.peerDisconnected;
		if (!isDesync && !isDisc)
			return;

		v.dl->AddRectFilled(ImVec2(v.gx, v.gy), ImVec2(v.gx + v.gw, v.gy + v.gh), IM_COL32(6, 7, 11, 130));

		const auto& pal = Pal();
		const float bw = std::clamp(v.gw * 0.38f, 360.0f, 540.0f);
		const float bh = 104.0f * v.sc;
		const float bx0 = std::round(v.px(0.50f) - bw * 0.5f);
		const float by0 = std::round(v.py(0.50f) - bh * 0.5f);
		const float rad = std::round(12.0f * v.sc);
		const ImU32 accent = isDesync ? pal.accentAmber : pal.accentRed;

		AddTranslucentCard(v.dl, ImVec2(bx0, by0), ImVec2(bx0 + bw, by0 + bh), rad, v.sc,
			pal.cardFill, FadeColor(accent, 0.65f), std::max(1.0f, v.sc));
		const float accentH = std::max(2.0f, std::round(2.5f * v.sc));
		v.dl->AddRectFilled(
			ImVec2(bx0 + rad, by0 + 1.0f),
			ImVec2(bx0 + bw - rad, by0 + 1.0f + accentH),
			FadeColor(accent, 0.90f), accentH * 0.5f);

		const char* bTitle = isDesync ? "DESYNC DETECTED" : "OPPONENT DISCONNECTED";
		const float btSz = v.bigSz * 0.92f;
		const ImVec2 btsz = v.big->CalcTextSizeA(btSz, FLT_MAX, 0.0f, bTitle);
		AddShadowText(v.dl, v.big, btSz,
			ImVec2(bx0 + (bw - btsz.x) * 0.5f, by0 + 24.0f * v.sc),
			accent, bTitle);

		char subBuf[96]{};
		if (isDesync)
		{
			const float secsLeft = std::max(0.0f, static_cast<float>(s4.desyncCountdownFrames) / 60.0f);
			std::snprintf(subBuf, sizeof(subBuf),
				(s4.desyncRecoveryCount < 3u) ? "Replaying game in %.1fs..." : "Match cancelled — returning in %.1fs...",
				secsLeft);
		}
		else
		{
			const float secsLeft = std::max(0.0f, static_cast<float>(s4.disconnectCountdownFrames) / 60.0f);
			std::snprintf(subBuf, sizeof(subBuf), "Returning to CSS in %.1fs...", secsLeft);
		}
		const float subSz = v.smallSz * 0.94f;
		const ImVec2 ssz = v.small->CalcTextSizeA(subSz, FLT_MAX, 0.0f, subBuf);
		v.dl->AddText(v.small, subSz,
			ImVec2(std::round(bx0 + (bw - ssz.x) * 0.5f), std::round(by0 + 62.0f * v.sc)),
			pal.textSecondary, subBuf);
	}

	void RenderPauseQuitHint(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.pauseQuitHintFrames <= 0)
			return;

		const auto& pal = Pal();
		const float hSz = v.smallSz * 0.88f;
		const float bSz = hSz * 0.92f;
		const float badgeH = std::ceil(bSz * 1.32f);
		const char* lead = "Hold ";
		const char* lastBtn = s4.localPadIsGc ? "START" : "+";
		const char* tail = "to quit";
		const ImVec2 lsz = v.small->CalcTextSizeA(hSz, FLT_MAX, 0.0f, lead);
		const ImVec2 tsz = v.tiny->CalcTextSizeA(hSz, FLT_MAX, 0.0f, tail);
		const float wL = CalcButtonBadgeWidth(v.tiny, v.icons, bSz, "L");
		const float wR = CalcButtonBadgeWidth(v.tiny, v.icons, bSz, "R");
		const float wA = CalcButtonBadgeWidth(v.tiny, v.icons, bSz, "A");
		const float wLast = CalcButtonBadgeWidth(v.tiny, v.icons, bSz, lastBtn);
		const float bGap = 5.0f * v.sc;
		const float innerW = lsz.x + wL + bGap + wR + bGap + wA + bGap + wLast + bGap + tsz.x;
		const float pw = innerW + 28.0f * v.sc;
		const float ph = badgeH + 14.0f * v.sc;
		const float px0 = std::round(v.px(0.50f) - pw * 0.5f);
		const float py0 = std::round(v.py(0.895f) - ph);

		AddTranslucentCard(v.dl, ImVec2(px0, py0), ImVec2(px0 + pw, py0 + ph), ph * 0.5f, v.sc,
			pal.cardFillSoft, pal.cardBorder, 1.0f, 0.70f);

		float cx = px0 + (pw - innerW) * 0.5f;
		const float cy = py0 + (ph - badgeH) * 0.5f;
		v.dl->AddText(v.small, hSz, ImVec2(std::round(cx), std::round(py0 + (ph - lsz.y) * 0.5f)), pal.textPrimary, lead);
		cx += lsz.x;
		cx += DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(cx, cy), "L", pal.cardRowSel, pal.textPrimary) + bGap;
		cx += DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(cx, cy), "R", pal.cardRowSel, pal.textPrimary) + bGap;
		cx += DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(cx, cy), "A", pal.accentUnranked, pal.textPrimary) + bGap;
		cx += DrawButtonBadge(v.dl, v.tiny, v.icons, bSz, ImVec2(cx, cy), lastBtn, pal.accentRed, pal.textPrimary) + bGap;
		v.dl->AddText(v.tiny, hSz, ImVec2(std::round(cx), std::round(py0 + (ph - tsz.y) * 0.5f)), pal.textSecondary, tail);
	}

	void RenderRoomRulesToast(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (s4.roomRulesToast.empty())
			return;

		const auto& pal = Pal();
		const float toastSz = v.smallSz * 0.92f;
		const ImVec2 tsz = v.small->CalcTextSizeA(toastSz, FLT_MAX, 0.0f, s4.roomRulesToast.c_str());
		const float padX = 16.0f * v.sc;
		const float tw = std::min(v.gw * 0.56f, tsz.x + padX * 2.0f + 4.0f * v.sc);
		const float th = toastSz + 14.0f * v.sc;
		const float tx0 = std::round(v.px(0.50f) - tw * 0.5f);
		const float ty0 = std::round(v.py(0.032f));
		const float rad = th * 0.5f;

		AddTranslucentCard(v.dl, ImVec2(tx0, ty0), ImVec2(tx0 + tw, ty0 + th), rad, v.sc,
			pal.cardFillSoft, FadeColor(pal.accentGold, 0.55f), 1.0f, 0.70f);
		v.dl->AddCircleFilled(ImVec2(tx0 + padX * 0.72f, ty0 + th * 0.5f), 3.0f * v.sc, pal.accentGold);

		v.dl->PushClipRect(ImVec2(tx0 + padX + 2.0f * v.sc, ty0), ImVec2(tx0 + tw - padX * 0.6f, ty0 + th), true);
		AddShadowText(v.dl, v.small, toastSz,
			ImVec2(tx0 + padX + 2.0f * v.sc, ty0 + (th - tsz.y) * 0.5f),
			pal.textPrimary, s4.roomRulesToast.c_str());
		v.dl->PopClipRect();
	}

	void RenderRoomKickBar(const ViewportCtx& v, const Smash4Online::OverlayHudState& s4)
	{
		if (!s4.onOnlineCss || !s4.inRoomMode)
			return;
		if (s4.roomKickHoldSlot < 0 || s4.roomKickHoldSlot >= 4 || s4.roomKickHoldProgress <= 0.01f)
			return;

		const int s = s4.roomKickHoldSlot;
		const float prog = std::clamp(s4.roomKickHoldProgress, 0.0f, 1.0f);
		const float cardX0 = v.px(0.022f + static_cast<float>(s) * 0.2405f);
		const float cardX1 = cardX0 + v.gw * 0.2345f;
		const float kx0 = std::round(cardX0 + 14.0f * v.sc);
		const float kx1 = std::round(cardX1 - 14.0f * v.sc);
		const float ky0 = std::round(v.py(0.908f));
		const float ky1 = ky0 + std::max(6.0f, std::round(8.0f * v.sc));
		const float kw = kx1 - kx0;
		const float rad = (ky1 - ky0) * 0.5f;

		const auto& pal = Pal();
		const char* kLbl = "Hold A to kick";
		const float kSz = v.tinySz * 0.82f;
		const ImVec2 ksz = v.tiny->CalcTextSizeA(kSz, FLT_MAX, 0.0f, kLbl);
		AddShadowText(v.dl, v.tiny, kSz,
			ImVec2(kx0 + (kw - ksz.x) * 0.5f, ky0 - ksz.y - 3.0f * v.sc),
			pal.accentCoral, kLbl);

		v.dl->AddRectFilled(ImVec2(kx0, ky0), ImVec2(kx1, ky1), pal.cardInnerFill, rad);
		v.dl->AddRectFilled(ImVec2(kx0, ky0), ImVec2(kx0 + kw * prog, ky1), pal.accentRed, rad);
		v.dl->AddRect(ImVec2(kx0, ky0), ImVec2(kx1, ky1), FadeColor(pal.cardBorder, 0.60f), rad, 0, 1.0f);
	}
} // namespace

void Render(const Smash4Online::OverlayHudState& s4, const Vector2f& windowSize, float fontSize)
{
	Smash4Theme::RequestLoad();
	ImFont* baseFont = ImGui_GetFont(fontSize);
	if (!baseFont)
		return;

	ViewportCtx v;
	v.dl = ImGui::GetForegroundDrawList();
	v.winW = windowSize.x;
	v.winH = windowSize.y;
	v.gw = v.winW;
	v.gh = v.winW * (9.0f / 16.0f);
	if (v.gh > v.winH)
	{
		v.gh = v.winH;
		v.gw = v.winH * (16.0f / 9.0f);
	}
	v.gx = (v.winW - v.gw) * 0.5f;
	v.gy = (v.winH - v.gh) * 0.5f;
	v.sc = std::clamp(v.gh / 720.0f, 0.55f, 3.0f);

	v.tinySz  = std::clamp(v.gh * 0.0175f, 11.0f, 22.0f);
	v.smallSz = std::clamp(v.gh * 0.0210f, 12.0f, 26.0f);
	v.medSz   = std::clamp(v.gh * 0.0255f, 14.0f, 32.0f);
	v.bigSz   = std::clamp(v.gh * 0.0340f, 18.0f, 44.0f);
	v.titleSz = std::clamp(v.gh * 0.0440f, 22.0f, 56.0f);

	const auto s4f = Smash4Theme::GetFonts();
	v.tiny  = s4f.small   ? s4f.small   : ImGui_GetFont(v.tinySz);
	v.small = s4f.body    ? s4f.body    : ImGui_GetFont(v.smallSz);
	v.med   = s4f.body    ? s4f.body    : ImGui_GetFont(v.medSz);
	v.big   = s4f.display ? s4f.display : ImGui_GetFont(v.bigSz);
	v.title = s4f.display ? s4f.display : ImGui_GetFont(v.titleSz);
	v.icons = s4f.icons;
	if (!v.tiny)  v.tiny  = baseFont;
	if (!v.small) v.small = baseFont;
	if (!v.med)   v.med   = baseFont;
	if (!v.big)   v.big   = baseFont;
	if (!v.title) v.title = v.big;

	ImGui::PushFont(v.med);

	// 1. Minimal transient room network feedback
	RenderRoomRulesToast(v, s4);
	RenderRoomKickBar(v, s4);

	// 2. Network / ping telemetry overlays
	RenderPracticeQueuePill(v, s4);
	RenderInMatchNetPill(v, s4);
	RenderNetworkNotices(v, s4);
	RenderPauseQuitHint(v, s4);

	// 3. Social / chat overlay (feed stack & QuickChat 4-way D-pad compass)
	RenderChatFeed(v, s4);
	RenderQuickChatCompass(v, s4);

	// 4. Room selection, code entry & minimal Ranked high-ping fallback
	switch (s4.codePrompt)
	{
	case Smash4Online::CodePromptKind::WithFriendsMenu:
		RenderWithFriendsModal(v, s4);
		break;
	case Smash4Online::CodePromptKind::DirectConnectCode:
	case Smash4Online::CodePromptKind::JoinRoomCode:
	case Smash4Online::CodePromptKind::RulesetCode:
		RenderKeypadModal(v, s4);
		break;
	case Smash4Online::CodePromptKind::RankedPingPopup:
		RenderRankedPingPopup(v, s4);
		break;
	default:
		break;
	}

	ImGui::PopFont();
}

} // namespace Smash4OverlayUi
