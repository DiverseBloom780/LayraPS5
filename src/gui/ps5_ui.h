// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <imgui.h>
#include <cstdint>
#include <string>
#include <vector>

/// Procedural drawing helpers for the console-style shell.
///
/// Everything in this file is drawn from primitives (rounded rectangles,
/// paths, gradients). No Sony artwork, logo or font file is shipped with the
/// emulator. The palette and layout only evoke the visual language of the
/// PlayStation 5 system software.
namespace Layra::GUI::Ps5 {

namespace Theme {
inline const ImU32 Text        = IM_COL32(246, 248, 253, 255);
inline const ImU32 TextMuted   = IM_COL32(166, 176, 194, 255);
inline const ImU32 TextDim     = IM_COL32(112, 122, 143, 255);
inline const ImU32 TextFaint   = IM_COL32(76, 86, 104, 255);
inline const ImU32 Accent      = IM_COL32(0, 112, 210, 255);
inline const ImU32 AccentLight = IM_COL32(70, 160, 255, 255);
inline const ImU32 Panel       = IM_COL32(11, 15, 24, 244);
inline const ImU32 PanelSoft   = IM_COL32(19, 25, 38, 236);
inline const ImU32 Card        = IM_COL32(26, 33, 48, 235);
inline const ImU32 CardHover   = IM_COL32(44, 55, 78, 246);
inline const ImU32 Border      = IM_COL32(255, 255, 255, 26);
inline const ImU32 BorderFocus = IM_COL32(255, 255, 255, 230);
inline const ImU32 White       = IM_COL32(255, 255, 255, 255);
inline const ImU32 Black       = IM_COL32(0, 0, 0, 255);
}

struct Fonts {
    ImFont* light = nullptr;
    ImFont* regular = nullptr;
    ImFont* semibold = nullptr;
    ImFont* fallback = nullptr;   ///< Always valid after LoadFonts().
};

/// Loads Segoe UI when it is present (Windows) and always installs the
/// scalable ImGui default as a fallback. Safe to call once per context.
void LoadFonts(Fonts& fonts);

ImU32 WithAlpha(ImU32 color, float alpha);
ImU32 Mix(ImU32 a, ImU32 b, float t);
ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t);
ImU32 ToColor(const ImVec4& rgb, float alpha = 1.0f);
ImVec4 AccentFor(const std::string& key);

ImVec2 Measure(ImFont* font, float size, const std::string& text);
void Text(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 color,
          const std::string& text);
void TextCenteredX(ImDrawList* dl, ImFont* font, float size, float centerX, float y,
                   ImU32 color, const std::string& text);
void TextRight(ImDrawList* dl, ImFont* font, float size, float rightX, float y,
               ImU32 color, const std::string& text);
void TextTracked(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 color,
                 const std::string& text, float tracking);
float TrackedWidth(ImFont* font, float size, const std::string& text, float tracking);
std::string Ellipsize(ImFont* font, float size, const std::string& text, float maxWidth);
std::vector<std::string> Wrap(ImFont* font, float size, const std::string& text, float maxWidth);

void RoundRect(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding, ImU32 color);
void RoundRectOutline(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding,
                      ImU32 color, float thickness = 1.0f);
void Glow(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding, ImU32 color,
          int layers, float spread);
void VerticalGradient(ImDrawList* dl, const ImVec2& min, const ImVec2& max, ImU32 top, ImU32 bottom);

// Line icons. `center` is the middle of the glyph and `size` its bounding box.
void IconGear(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconBell(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconPower(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconRestart(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconSearch(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconHome(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconLibrary(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconController(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconChevron(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness,
                 bool pointLeft);
void IconClose(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconPlay(ImDrawList* dl, const ImVec2& center, float size, ImU32 color);
void IconDots(ImDrawList* dl, const ImVec2& center, float size, ImU32 color);
void IconUser(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconTerminal(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconFolder(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconMonitor(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconInfo(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);
void IconSliders(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness);

/// 0 = cross, 1 = circle, 2 = triangle, 3 = square.
void ShapeGlyph(ImDrawList* dl, const ImVec2& center, float size, int shape, ImU32 color,
                float thickness);

void Ambient(ImDrawList* dl, const ImVec2& size, float scale, const ImVec4& tint, float time);
/// Cover art for a game. When `artwork` is a decoded icon texture it is drawn
/// full-bleed; otherwise a generated cover is drawn from `title`/`titleId`.
/// `focus` is 0..1 and drives the highlight.
void Cover(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding,
           const std::string& title, const std::string& titleId, const ImVec4& accent,
           float focus, int variant, ImTextureID artwork = 0);
void Spinner(ImDrawList* dl, const ImVec2& center, float radius, ImU32 color, float time,
             float thickness);
void Switch(ImDrawList* dl, const ImVec2& min, float scale, float amount, float hover);

} // namespace Layra::GUI::Ps5
