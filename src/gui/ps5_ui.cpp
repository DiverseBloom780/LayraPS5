// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ps5_ui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>

namespace Layra::GUI::Ps5 {
namespace {

constexpr float kPi = 3.14159265358979323846f;

float Clamp01(float value) { return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value); }

int RedOf(ImU32 c)   { return static_cast<int>(c & 0xFFu); }
int GreenOf(ImU32 c) { return static_cast<int>((c >> 8) & 0xFFu); }
int BlueOf(ImU32 c)  { return static_cast<int>((c >> 16) & 0xFFu); }
int AlphaOf(ImU32 c) { return static_cast<int>((c >> 24) & 0xFFu); }

ImU32 Pack(int r, int g, int b, int a) {
    return IM_COL32(r < 0 ? 0 : (r > 255 ? 255 : r),
                    g < 0 ? 0 : (g > 255 ? 255 : g),
                    b < 0 ? 0 : (b > 255 ? 255 : b),
                    a < 0 ? 0 : (a > 255 ? 255 : a));
}

void HsvToRgb(float h, float s, float v, float& r, float& g, float& b) {
    h = h - std::floor(h);
    const float i = std::floor(h * 6.0f);
    const float f = h * 6.0f - i;
    const float p = v * (1.0f - s);
    const float q = v * (1.0f - f * s);
    const float t = v * (1.0f - (1.0f - f) * s);
    switch (static_cast<int>(i) % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
}

uint32_t HashString(const std::string& text) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 16777619u;
    }
    return hash;
}

ImFont* FontOrFallback(ImFont* font) {
    return font ? font : ImGui::GetFont();
}

ImVec2 BezierPoint(const ImVec2& p0, const ImVec2& p1, const ImVec2& p2, const ImVec2& p3, float t) {
    const float u = 1.0f - t;
    const float w0 = u * u * u;
    const float w1 = 3.0f * u * u * t;
    const float w2 = 3.0f * u * t * t;
    const float w3 = t * t * t;
    return ImVec2(p0.x * w0 + p1.x * w1 + p2.x * w2 + p3.x * w3,
                  p0.y * w0 + p1.y * w1 + p2.y * w2 + p3.y * w3);
}

/// Deterministic 0..1 pseudo random value, used for stable decorative dust.
float Hash01(uint32_t seed) {
    seed ^= seed >> 16;
    seed *= 0x7feb352du;
    seed ^= seed >> 15;
    seed *= 0x846ca68bu;
    seed ^= seed >> 16;
    return static_cast<float>(seed & 0xFFFFu) / 65535.0f;
}

} // namespace

void LoadFonts(Fonts& fonts) {
    ImGuiIO& io = ImGui::GetIO();

    // The scalable default is always installed so widgets and non-Latin text
    // still have a valid atlas entry even on machines without Segoe UI.
    fonts.fallback = io.Fonts->AddFontDefault();

    auto tryFont = [](const char* path) -> ImFont* {
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(path), ec) || ec) return nullptr;
        return ImGui::GetIO().Fonts->AddFontFromFileTTF(path, 28.0f);
    };

    fonts.light = tryFont("C:/Windows/Fonts/segoeuil.ttf");
    fonts.regular = tryFont("C:/Windows/Fonts/segoeui.ttf");
    fonts.semibold = tryFont("C:/Windows/Fonts/seguisb.ttf");

    if (!fonts.light) fonts.light = fonts.regular;
    if (!fonts.semibold) fonts.semibold = fonts.regular;
    if (!fonts.regular) fonts.regular = fonts.fallback;
    if (!fonts.light) fonts.light = fonts.fallback;

    io.FontDefault = fonts.regular;
}

ImU32 WithAlpha(ImU32 color, float alpha) {
    const float clamped = Clamp01(alpha);
    return Pack(RedOf(color), GreenOf(color), BlueOf(color),
                static_cast<int>(AlphaOf(color) * clamped));
}

ImU32 Mix(ImU32 a, ImU32 b, float t) {
    t = Clamp01(t);
    return Pack(static_cast<int>(RedOf(a) + (RedOf(b) - RedOf(a)) * t),
                static_cast<int>(GreenOf(a) + (GreenOf(b) - GreenOf(a)) * t),
                static_cast<int>(BlueOf(a) + (BlueOf(b) - BlueOf(a)) * t),
                static_cast<int>(AlphaOf(a) + (AlphaOf(b) - AlphaOf(a)) * t));
}

ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) {
    t = Clamp01(t);
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

ImU32 ToColor(const ImVec4& rgb, float alpha) {
    return Pack(static_cast<int>(rgb.x * 255.0f + 0.5f),
                static_cast<int>(rgb.y * 255.0f + 0.5f),
                static_cast<int>(rgb.z * 255.0f + 0.5f),
                static_cast<int>(Clamp01(alpha) * 255.0f + 0.5f));
}

ImVec4 AccentFor(const std::string& key) {
    const uint32_t hash = HashString(key.empty() ? "Layra" : key);
    // Stay in the cool half of the wheel for a console-like palette, but let
    // individual titles drift into teal, violet and magenta.
    const float hue = 0.50f + static_cast<float>(hash % 1000u) / 1000.0f * 0.42f;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    HsvToRgb(hue, 0.62f, 0.92f, r, g, b);
    return ImVec4(r, g, b, 1.0f);
}

ImVec2 Measure(ImFont* font, float size, const std::string& text) {
    ImFont* f = FontOrFallback(font);
    if (!f || text.empty()) return ImVec2(0.0f, size);
    return f->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str(), text.c_str() + text.size());
}

void Text(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 color,
          const std::string& text) {
    if (text.empty()) return;
    dl->AddText(FontOrFallback(font), size, pos, color, text.c_str(),
                text.c_str() + text.size());
}

void TextCenteredX(ImDrawList* dl, ImFont* font, float size, float centerX, float y,
                   ImU32 color, const std::string& text) {
    const ImVec2 measured = Measure(font, size, text);
    Text(dl, font, size, ImVec2(centerX - measured.x * 0.5f, y), color, text);
}

void TextRight(ImDrawList* dl, ImFont* font, float size, float rightX, float y,
               ImU32 color, const std::string& text) {
    const ImVec2 measured = Measure(font, size, text);
    Text(dl, font, size, ImVec2(rightX - measured.x, y), color, text);
}

void TextTracked(ImDrawList* dl, ImFont* font, float size, const ImVec2& pos, ImU32 color,
                 const std::string& text, float tracking) {
    float x = pos.x;
    size_t index = 0;
    while (index < text.size()) {
        size_t next = index + 1;
        while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80) {
            ++next;
        }
        const std::string glyph = text.substr(index, next - index);
        Text(dl, font, size, ImVec2(x, pos.y), color, glyph);
        x += Measure(font, size, glyph).x + tracking;
        index = next;
    }
}

float TrackedWidth(ImFont* font, float size, const std::string& text, float tracking) {
    if (text.empty()) return 0.0f;
    float width = 0.0f;
    for (unsigned char c : text) {
        const char glyph[2] = { static_cast<char>(c), '\0' };
        width += Measure(font, size, glyph).x + tracking;
    }
    return width - tracking;
}

std::string Ellipsize(ImFont* font, float size, const std::string& text, float maxWidth) {
    if (text.empty() || Measure(font, size, text).x <= maxWidth) return text;
    std::string cut = text;
    while (!cut.empty()) {
        cut.pop_back();
        while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80) {
            cut.pop_back();
        }
        const std::string candidate = cut + "...";
        if (Measure(font, size, candidate).x <= maxWidth) return candidate;
    }
    return "...";
}

std::vector<std::string> Wrap(ImFont* font, float size, const std::string& text, float maxWidth) {
    std::vector<std::string> lines;
    std::string line;
    size_t index = 0;
    while (index < text.size()) {
        while (index < text.size() && text[index] == ' ') ++index;
        size_t end = text.find(' ', index);
        if (end == std::string::npos) end = text.size();
        const std::string word = text.substr(index, end - index);
        index = end;
        if (word.empty()) continue;

        const std::string attempt = line.empty() ? word : line + " " + word;
        if (Measure(font, size, attempt).x <= maxWidth || line.empty()) {
            line = attempt;
        } else {
            lines.push_back(line);
            line = word;
        }
        // Hard-break a single word that is wider than the column.
        while (Measure(font, size, line).x > maxWidth && line.size() > 1) {
            std::string head = line;
            while (!head.empty() && Measure(font, size, head + "-").x > maxWidth) {
                head.pop_back();
                while (!head.empty() && (static_cast<unsigned char>(head.back()) & 0xC0) == 0x80) {
                    head.pop_back();
                }
            }
            if (head.empty()) break;
            lines.push_back(head + "-");
            line = line.substr(head.size());
        }
    }
    if (!line.empty()) lines.push_back(line);
    return lines;
}

void RoundRect(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding, ImU32 color) {
    dl->AddRectFilled(min, max, color, rounding, ImDrawFlags_RoundCornersAll);
}

void RoundRectOutline(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding,
                      ImU32 color, float thickness) {
    dl->AddRect(min, max, color, rounding, ImDrawFlags_RoundCornersAll, thickness);
}

void Glow(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding, ImU32 color,
          int layers, float spread) {
    for (int i = layers; i >= 1; --i) {
        const float t = static_cast<float>(i) / static_cast<float>(layers);
        const float grow = spread * t;
        const float alpha = 0.10f * (1.0f - t) + 0.02f;
        RoundRectOutline(dl, ImVec2(min.x - grow, min.y - grow), ImVec2(max.x + grow, max.y + grow),
                         rounding + grow, WithAlpha(color, alpha), 1.0f);
    }
}

void VerticalGradient(ImDrawList* dl, const ImVec2& min, const ImVec2& max, ImU32 top, ImU32 bottom) {
    dl->AddRectFilledMultiColor(min, max, top, top, bottom, bottom);
}

// ---------------------------------------------------------------------------
// Icons
// ---------------------------------------------------------------------------

void IconGear(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    for (int i = 0; i < 8; ++i) {
        const float angle = static_cast<float>(i) * kPi * 0.25f;
        const ImVec2 dir(std::cos(angle), std::sin(angle));
        dl->AddLine(ImVec2(center.x + dir.x * r * 0.62f, center.y + dir.y * r * 0.62f),
                    ImVec2(center.x + dir.x * r * 0.98f, center.y + dir.y * r * 0.98f),
                    color, thickness);
    }
    dl->AddCircle(center, r * 0.60f, color, 20, thickness);
    dl->AddCircleFilled(center, r * 0.18f, color, 12);
}

void IconBell(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    const ImVec2 top(center.x, center.y - r * 0.72f);
    const ImVec2 left(center.x - r * 0.62f, center.y + r * 0.42f);
    const ImVec2 right(center.x + r * 0.62f, center.y + r * 0.42f);
    dl->AddBezierCubic(left, ImVec2(center.x - r * 0.78f, center.y - r * 0.30f),
                       ImVec2(center.x - r * 0.34f, top.y), top, color, thickness);
    dl->AddBezierCubic(top, ImVec2(center.x + r * 0.34f, top.y),
                       ImVec2(center.x + r * 0.78f, center.y - r * 0.30f), right, color, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.74f, center.y + r * 0.44f),
                ImVec2(center.x + r * 0.74f, center.y + r * 0.44f), color, thickness);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.98f),
                ImVec2(center.x, center.y - r * 0.80f), color, thickness);
    dl->AddCircleFilled(ImVec2(center.x, center.y + r * 0.68f), r * 0.12f, color, 8);
}

void IconPower(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.42f;
    dl->PathArcTo(center, r, -kPi * 0.5f + 0.55f, -kPi * 0.5f - 0.55f + kPi * 2.0f, 28);
    dl->PathStroke(color, 0, thickness);
    dl->AddLine(ImVec2(center.x, center.y - r * 1.30f),
                ImVec2(center.x, center.y - r * 0.10f), color, thickness);
}

void IconRestart(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.42f;
    dl->PathArcTo(center, r, -kPi * 0.35f, kPi * 1.45f, 28);
    dl->PathStroke(color, 0, thickness);
    const float angle = kPi * 1.45f;
    const ImVec2 tip(center.x + std::cos(angle) * r, center.y + std::sin(angle) * r);
    dl->AddTriangleFilled(ImVec2(tip.x + r * 0.20f, tip.y - r * 0.10f),
                          ImVec2(tip.x - r * 0.34f, tip.y + r * 0.18f),
                          ImVec2(tip.x - r * 0.06f, tip.y + r * 0.46f), color);
}

void IconSearch(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.32f;
    const ImVec2 c(center.x - size * 0.06f, center.y - size * 0.06f);
    dl->AddCircle(c, r, color, 20, thickness);
    dl->AddLine(ImVec2(c.x + r * 0.72f, c.y + r * 0.72f),
                ImVec2(center.x + size * 0.38f, center.y + size * 0.38f), color, thickness);
}

void IconHome(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->PathLineTo(ImVec2(center.x - r * 0.92f, center.y - r * 0.04f));
    dl->PathLineTo(ImVec2(center.x, center.y - r * 0.88f));
    dl->PathLineTo(ImVec2(center.x + r * 0.92f, center.y - r * 0.04f));
    dl->PathLineTo(ImVec2(center.x + r * 0.70f, center.y - r * 0.04f));
    dl->PathLineTo(ImVec2(center.x + r * 0.70f, center.y + r * 0.78f));
    dl->PathLineTo(ImVec2(center.x - r * 0.70f, center.y + r * 0.78f));
    dl->PathLineTo(ImVec2(center.x - r * 0.70f, center.y - r * 0.04f));
    dl->PathStroke(color, ImDrawFlags_Closed, thickness);
}

void IconLibrary(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    const float box = r * 0.62f;
    const float gap = r * 0.24f;
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            const ImVec2 min(center.x - box - gap * 0.5f + static_cast<float>(x) * (box + gap),
                             center.y - box - gap * 0.5f + static_cast<float>(y) * (box + gap));
            dl->AddRect(min, ImVec2(min.x + box, min.y + box), color, r * 0.12f,
                        ImDrawFlags_RoundCornersAll, thickness);
        }
    }
}

void IconController(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->AddRect(ImVec2(center.x - r * 0.92f, center.y - r * 0.48f),
                ImVec2(center.x + r * 0.92f, center.y + r * 0.52f), color, r * 0.48f,
                ImDrawFlags_RoundCornersAll, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.54f, center.y), ImVec2(center.x - r * 0.24f, center.y),
                color, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.39f, center.y - r * 0.15f),
                ImVec2(center.x - r * 0.39f, center.y + r * 0.15f), color, thickness);
    dl->AddCircleFilled(ImVec2(center.x + r * 0.42f, center.y - r * 0.12f), r * 0.09f, color, 8);
    dl->AddCircleFilled(ImVec2(center.x + r * 0.62f, center.y + r * 0.14f), r * 0.09f, color, 8);
}

void IconChevron(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness,
                 bool pointLeft) {
    const float r = size * 0.5f;
    const float dir = pointLeft ? -1.0f : 1.0f;
    dl->AddLine(ImVec2(center.x - dir * r * 0.28f, center.y - r * 0.62f),
                ImVec2(center.x + dir * r * 0.30f, center.y), color, thickness);
    dl->AddLine(ImVec2(center.x + dir * r * 0.30f, center.y),
                ImVec2(center.x - dir * r * 0.28f, center.y + r * 0.62f), color, thickness);
}

void IconClose(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.42f;
    dl->AddLine(ImVec2(center.x - r, center.y - r), ImVec2(center.x + r, center.y + r), color, thickness);
    dl->AddLine(ImVec2(center.x + r, center.y - r), ImVec2(center.x - r, center.y + r), color, thickness);
}

void IconPlay(ImDrawList* dl, const ImVec2& center, float size, ImU32 color) {
    const float r = size * 0.5f;
    dl->AddTriangleFilled(ImVec2(center.x - r * 0.52f, center.y - r * 0.78f),
                          ImVec2(center.x + r * 0.78f, center.y),
                          ImVec2(center.x - r * 0.52f, center.y + r * 0.78f), color);
}

void IconDots(ImDrawList* dl, const ImVec2& center, float size, ImU32 color) {
    const float r = size * 0.10f;
    for (int i = -1; i <= 1; ++i) {
        dl->AddCircleFilled(ImVec2(center.x + static_cast<float>(i) * size * 0.36f, center.y),
                            r, color, 8);
    }
}

void IconUser(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->AddCircleFilled(ImVec2(center.x, center.y - r * 0.36f), r * 0.34f, color, 16);
    dl->PathArcTo(ImVec2(center.x, center.y + r * 0.56f), r * 0.72f, kPi * 1.10f, kPi * 1.90f, 20);
    dl->PathStroke(color, 0, thickness * 1.6f);
}

void IconTerminal(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->AddRect(ImVec2(center.x - r * 0.92f, center.y - r * 0.72f),
                ImVec2(center.x + r * 0.92f, center.y + r * 0.72f), color, r * 0.20f,
                ImDrawFlags_RoundCornersAll, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.54f, center.y - r * 0.10f),
                ImVec2(center.x - r * 0.22f, center.y + r * 0.18f), color, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.22f, center.y + r * 0.18f),
                ImVec2(center.x - r * 0.54f, center.y + r * 0.44f), color, thickness);
    dl->AddLine(ImVec2(center.x + r * 0.06f, center.y + r * 0.44f),
                ImVec2(center.x + r * 0.52f, center.y + r * 0.44f), color, thickness);
}

void IconFolder(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->PathLineTo(ImVec2(center.x - r * 0.85f, center.y + r * 0.60f));
    dl->PathLineTo(ImVec2(center.x - r * 0.85f, center.y - r * 0.50f));
    dl->PathLineTo(ImVec2(center.x - r * 0.18f, center.y - r * 0.50f));
    dl->PathLineTo(ImVec2(center.x + r * 0.02f, center.y - r * 0.20f));
    dl->PathLineTo(ImVec2(center.x + r * 0.85f, center.y - r * 0.20f));
    dl->PathLineTo(ImVec2(center.x + r * 0.85f, center.y + r * 0.60f));
    dl->PathStroke(color, ImDrawFlags_Closed, thickness);
}

void IconMonitor(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    dl->AddRect(ImVec2(center.x - r * 0.90f, center.y - r * 0.72f),
                ImVec2(center.x + r * 0.90f, center.y + r * 0.36f), color, r * 0.14f,
                ImDrawFlags_RoundCornersAll, thickness);
    dl->AddLine(ImVec2(center.x, center.y + r * 0.36f),
                ImVec2(center.x, center.y + r * 0.68f), color, thickness);
    dl->AddLine(ImVec2(center.x - r * 0.36f, center.y + r * 0.70f),
                ImVec2(center.x + r * 0.36f, center.y + r * 0.70f), color, thickness);
}

void IconInfo(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.45f;
    dl->AddCircle(center, r, color, 24, thickness);
    dl->AddCircleFilled(ImVec2(center.x, center.y - r * 0.44f), r * 0.11f, color, 8);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.10f),
                ImVec2(center.x, center.y + r * 0.46f), color, thickness);
}

void IconSliders(ImDrawList* dl, const ImVec2& center, float size, ImU32 color, float thickness) {
    const float r = size * 0.5f;
    for (int i = 0; i < 3; ++i) {
        const float y = center.y + (static_cast<float>(i) - 1.0f) * r * 0.58f;
        const float x = center.x + ((i == 1) ? -0.22f : (i == 2 ? 0.26f : 0.05f)) * r;
        dl->AddLine(ImVec2(center.x - r * 0.86f, y), ImVec2(center.x + r * 0.86f, y),
                    color, thickness);
        dl->AddCircleFilled(ImVec2(x, y), r * 0.14f, color, 10);
    }
}

void ShapeGlyph(ImDrawList* dl, const ImVec2& center, float size, int shape, ImU32 color,
                float thickness) {
    const float r = size * 0.5f;
    switch (shape) {
        case 0:
            dl->AddLine(ImVec2(center.x - r, center.y - r), ImVec2(center.x + r, center.y + r),
                        color, thickness);
            dl->AddLine(ImVec2(center.x + r, center.y - r), ImVec2(center.x - r, center.y + r),
                        color, thickness);
            break;
        case 1:
            dl->AddCircle(center, r * 0.86f, color, 20, thickness);
            break;
        case 2:
            dl->PathLineTo(ImVec2(center.x, center.y - r * 0.92f));
            dl->PathLineTo(ImVec2(center.x + r * 0.92f, center.y + r * 0.72f));
            dl->PathLineTo(ImVec2(center.x - r * 0.92f, center.y + r * 0.72f));
            dl->PathStroke(color, ImDrawFlags_Closed, thickness);
            break;
        default:
            dl->AddRect(ImVec2(center.x - r * 0.78f, center.y - r * 0.78f),
                        ImVec2(center.x + r * 0.78f, center.y + r * 0.78f), color, 0.0f,
                        ImDrawFlags_RoundCornersAll, thickness);
            break;
    }
}

// ---------------------------------------------------------------------------
// Backgrounds and cover art
// ---------------------------------------------------------------------------

void Ambient(ImDrawList* dl, const ImVec2& size, float scale, const ImVec4& tint, float time) {
    const ImU32 top = IM_COL32(3, 5, 11, 255);
    const ImU32 bottom = IM_COL32(8, 12, 22, 255);
    VerticalGradient(dl, ImVec2(0, 0), size, top, bottom);

    const ImVec2 glow(size.x * 0.60f, size.y * 0.40f);
    const float maxRadius = size.y * 0.82f;
    for (int i = 0; i < 46; ++i) {
        const float t = static_cast<float>(i) / 45.0f;
        const float radius = maxRadius * (1.0f - t) + size.y * 0.02f;
        const float alpha = 0.0030f + t * 0.0030f;
        dl->AddCircleFilled(glow, radius, ToColor(tint, alpha), 56);
    }

    // A single faint ring, kept clear of the top bar and the hero text.
    const ImU32 shapeColor = WithAlpha(ToColor(tint, 1.0f), 0.055f);
    ShapeGlyph(dl, ImVec2(size.x * 0.045f, size.y * 0.62f), size.y * 0.34f, 1, shapeColor, 1.5f * scale);

    // Dust motes drifting upwards. Stable for a given window size.
    for (int i = 0; i < 54; ++i) {
        const float seed = Hash01(static_cast<uint32_t>(i) * 2654435761u + 17u);
        const float speed = 3.0f + seed * 9.0f;
        const float x = Hash01(static_cast<uint32_t>(i) * 40503u + 913u) * (size.x + 120.0f) - 60.0f;
        float y = size.y + 40.0f - std::fmod(time * speed * scale + seed * (size.y + 80.0f),
                                              size.y + 80.0f);
        const float sway = std::sin(time * 0.35f + seed * 6.28f) * 8.0f * scale;
        dl->AddCircleFilled(ImVec2(x + sway, y), (0.7f + seed * 1.1f) * scale,
                            IM_COL32(150, 190, 255, static_cast<int>(18.0f + seed * 26.0f)), 6);
    }

    // Vignette bands keep the edges dark and the carousel bright.
    const ImU32 clear = IM_COL32(0, 0, 0, 0);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(size.x, size.y * 0.20f),
                                IM_COL32(0, 0, 0, 140), IM_COL32(0, 0, 0, 140), clear, clear);
    dl->AddRectFilledMultiColor(ImVec2(0, size.y * 0.72f), ImVec2(size.x, size.y),
                                clear, clear, IM_COL32(0, 0, 0, 190), IM_COL32(0, 0, 0, 190));
}

void Cover(ImDrawList* dl, const ImVec2& min, const ImVec2& max, float rounding,
           const std::string& title, const std::string& titleId, const ImVec4& accent,
           float focus, int variant, ImTextureID artwork) {
    const float width = max.x - min.x;
    const float height = max.y - min.y;
    const float shortest = (std::min)(width, height);
    focus = Clamp01(focus);

    if (artwork != 0) {
        // The title's own icon artwork is already composed; keep the frame
        // clean and only add the grounding fade and focus treatment.
        RoundRect(dl, min, max, rounding, IM_COL32(10, 14, 23, 255));
        dl->AddImageRounded(artwork, min, max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                            IM_COL32_WHITE, rounding);
        RoundRect(dl, ImVec2(min.x + 1.0f, max.y - height * 0.24f),
                  ImVec2(max.x - 1.0f, max.y - 1.0f), rounding * 0.7f,
                  IM_COL32(0, 0, 0, 38));
        RoundRect(dl, ImVec2(min.x + 1.0f, max.y - height * 0.12f),
                  ImVec2(max.x - 1.0f, max.y - 1.0f), rounding * 0.6f,
                  IM_COL32(0, 0, 0, 58));
        if (focus > 0.01f) {
            Glow(dl, min, max, rounding, IM_COL32(255, 255, 255, 255), 3, 7.0f * focus);
            RoundRectOutline(dl, min, max, rounding,
                             WithAlpha(Theme::BorderFocus, 0.55f + 0.45f * focus), 2.0f);
        } else {
            RoundRectOutline(dl, min, max, rounding, Theme::Border, 1.0f);
        }
        return;
    }

    RoundRect(dl, min, max, rounding, IM_COL32(10, 14, 23, 255));

    // Contained radial glow: kept far enough from the corners that it never
    // paints outside the rounded silhouette.
    const ImVec2 glowCenter(min.x + width * 0.38f, min.y + height * 0.34f);
    const float glowRadius = shortest * 0.30f;
    for (int i = 0; i < 16; ++i) {
        const float t = static_cast<float>(i) / 15.0f;
        dl->AddCircleFilled(glowCenter, glowRadius * (1.0f - t) + shortest * 0.01f,
                            ToColor(accent, 0.035f + t * 0.022f), 48);
    }

    const ImVec4 secondary = Mix(accent, ImVec4(0.72f, 0.32f, 0.95f, 1.0f),
                                 (variant % 3 == 0) ? 0.55f : 0.25f);
    const ImVec2 glow2(min.x + width * 0.76f, min.y + height * 0.74f);
    for (int i = 0; i < 10; ++i) {
        const float t = static_cast<float>(i) / 9.0f;
        dl->AddCircleFilled(glow2, shortest * 0.20f * (1.0f - t) + shortest * 0.015f,
                            ToColor(secondary, 0.020f + t * 0.016f), 40);
    }

    // Rings and an arc motif add depth without a texture. Every radius and
    // centre is chosen so the stroke stays inside the rounded tile: cover art
    // must never leak decorative lines into the home background.
    const ImVec2 ringCenter(min.x + width * 0.64f, min.y + height * 0.40f);
    for (int i = 0; i < 3; ++i) {
        dl->AddCircle(ringCenter, shortest * (0.18f + 0.06f * static_cast<float>(i)),
                      WithAlpha(ToColor(accent, 1.0f), 0.13f - 0.025f * static_cast<float>(i)),
                      48, 1.0f);
    }
    const float arcRadius = shortest * 0.27f;
    dl->PathArcTo(ImVec2(min.x + width * 0.57f, min.y + height * 0.62f), arcRadius,
                  kPi * 1.02f, kPi * 1.58f, 24);
    dl->PathStroke(WithAlpha(ToColor(accent, 1.0f), 0.16f), 0, 1.2f);

    // A soft diagonal sheen anchored inside the tile.
    dl->AddTriangleFilled(ImVec2(min.x + width * 0.18f, min.y + height * 0.10f),
                          ImVec2(min.x + width * 0.52f, min.y + height * 0.10f),
                          ImVec2(min.x + width * 0.24f, min.y + height * 0.78f),
                          WithAlpha(IM_COL32(255, 255, 255, 255), 0.030f));

    // Monogram, bottom-left.
    std::string initials;
    for (char c : title) {
        if (initials.size() >= 2) break;
        const bool boundary = initials.empty() || c == ' ' || c == ':' || c == '-';
        if (boundary && c != ' ' && c != ':' && c != '-') {
            initials.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    if (initials.empty() && !titleId.empty()) initials = titleId.substr(0, 2);
    ImFont* font = ImGui::GetFont();
    const float monoSize = shortest * 0.30f;
    ImFont* monoFont = font;
    const ImVec2 mono = Measure(monoFont, monoSize, initials);
    Text(dl, monoFont, monoSize,
         ImVec2(min.x + width * 0.075f, max.y - height * 0.065f - mono.y),
         WithAlpha(IM_COL32(255, 255, 255, 255), 0.30f + 0.10f * focus), initials);

    // Game metadata plate in the top-left.
    const float tagSize = (std::max)(9.0f, shortest * 0.040f);
    TextTracked(dl, monoFont, tagSize, ImVec2(min.x + width * 0.075f, min.y + height * 0.060f),
                WithAlpha(Theme::TextMuted, 0.82f), "PS5", tagSize * 0.16f);

    // Bottom fade gives the artwork a grounded, console-cover feel.
    RoundRect(dl, ImVec2(min.x + 1.0f, max.y - height * 0.30f),
              ImVec2(max.x - 1.0f, max.y - 1.0f), rounding * 0.7f,
              IM_COL32(0, 0, 0, 46));
    RoundRect(dl, ImVec2(min.x + 1.0f, max.y - height * 0.16f),
              ImVec2(max.x - 1.0f, max.y - 1.0f), rounding * 0.6f,
              IM_COL32(0, 0, 0, 54));

    if (focus > 0.01f) {
        Glow(dl, min, max, rounding, IM_COL32(255, 255, 255, 255), 3, 7.0f * focus);
        RoundRectOutline(dl, min, max, rounding,
                         WithAlpha(Theme::BorderFocus, 0.55f + 0.45f * focus), 2.0f);
    } else {
        RoundRectOutline(dl, min, max, rounding, Theme::Border, 1.0f);
    }
}

void Spinner(ImDrawList* dl, const ImVec2& center, float radius, ImU32 color, float time,
             float thickness) {
    const float start = time * 3.6f;
    for (int i = 0; i < 2; ++i) {
        const float offset = static_cast<float>(i) * kPi;
        dl->PathArcTo(center, radius, start + offset, start + offset + kPi * 0.62f, 24);
        dl->PathStroke(WithAlpha(color, 0.85f - static_cast<float>(i) * 0.45f), 0, thickness);
    }
    dl->AddCircleFilled(center, (std::max)(1.2f, thickness * 0.55f), WithAlpha(color, 0.9f), 8);
}

void Switch(ImDrawList* dl, const ImVec2& min, float scale, float amount, float hover) {
    amount = Clamp01(amount);
    const float w = 46.0f * scale;
    const float h = 26.0f * scale;
    const ImVec2 max(min.x + w, min.y + h);
    const ImU32 track = Mix(IM_COL32(58, 66, 82, 255), Theme::Accent, amount);
    const ImU32 trackHover = Mix(track, IM_COL32(255, 255, 255, 255), hover * 0.12f);
    RoundRect(dl, min, max, h * 0.5f, trackHover);
    const float knobRadius = h * 0.40f;
    const float knobX = min.x + h * 0.5f + amount * (w - h);
    dl->AddCircleFilled(ImVec2(knobX, min.y + h * 0.5f), knobRadius,
                        IM_COL32(255, 255, 255, 255), 20);
}

} // namespace Layra::GUI::Ps5
