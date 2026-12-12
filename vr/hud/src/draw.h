// CPU-side draw list of SDF widget instances consumed by the Vulkan renderer (one instanced draw call).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sfhud {

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
};
inline Color rgb(uint32_t hex, float a = 1.0f) {
    return Color{((hex >> 16) & 0xFF) / 255.0f, ((hex >> 8) & 0xFF) / 255.0f, (hex & 0xFF) / 255.0f, a};
}
inline Color withAlpha(Color c, float a) {
    c.a = a;
    return c;
}
inline Color lerp(Color a, Color b, float t) {
    return Color{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    Rect inset(float d) const { return Rect{x + d, y + d, w - 2 * d, h - 2 * d}; }
    float cx() const { return x + w * 0.5f; }
    float cy() const { return y + h * 0.5f; }
    float right() const { return x + w; }
    float bottom() const { return y + h; }
};

enum DrawKind : int { kKindRRect = 0, kKindRRectStroke = 1, kKindGlyph = 2, kKindCapsule = 3, kKindArc = 4 };

// Must match the vertex input layout in hud_ui.vert (6 x vec4, per-instance).
struct DrawInstance {
    float rect[4];
    float uv[4];
    float color[4];
    float color2[4];
    float params[4];
    float clip[4];
};
static_assert(sizeof(DrawInstance) == 96, "instance layout");

class FontAtlas;

enum class Align { Left, Center, Right };

class DrawList {
public:
    void clear(float width, float height);
    void pushClip(const Rect& r);
    void popClip();

    void rrect(const Rect& r, float radius, Color top, Color bottom);
    void rrect(const Rect& r, float radius, Color c) { rrect(r, radius, c, c); }
    void stroke(const Rect& r, float radius, float width, Color c);
    void shadow(const Rect& r, float radius, float blur, Color c);
    void circle(float cx, float cy, float radius, Color c);
    void line(float x0, float y0, float x1, float y1, float thickness, Color c);
    void arc(float cx, float cy, float radius, float thickness, float a0, float a1, Color c);
    // Draws UTF-8 text with its baseline at y; returns the advance width. weight > 0 emboldens.
    float text(const FontAtlas& font, float x, float y, float size, Color c, const std::string& s, float weight = 0.0f);
    // Text vertically centred in `r` with horizontal alignment; elides with "..." when too wide.
    void textIn(const FontAtlas& font, const Rect& r, float size, Color c, const std::string& s, Align align,
                float weight = 0.0f);
    // Word-wrapped text inside width r.w starting at r.y; returns the height used. draw=false only measures.
    float textWrapped(const FontAtlas& font, const Rect& r, float size, Color c, const std::string& s,
                      float lineHeight, bool draw = true);

    const std::vector<DrawInstance>& instances() const { return inst_; }
    float width() const { return w_; }
    float height() const { return h_; }

private:
    DrawInstance& push(int kind);
    std::vector<DrawInstance> inst_;
    std::vector<Rect> clips_;
    float w_ = 0, h_ = 0;
};

uint32_t utf8Next(const std::string& s, size_t& i);

}  // namespace sfhud
