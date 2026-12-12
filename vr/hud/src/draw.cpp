#include "draw.h"

#include <algorithm>
#include <cmath>

#include "font.h"

namespace sfhud {

uint32_t utf8Next(const std::string& s, size_t& i) {
    auto b = [&](size_t k) { return static_cast<uint8_t>(s[k]); };
    uint8_t c = b(i);
    if (c < 0x80) {
        ++i;
        return c;
    }
    int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
    if (len == 1 || i + static_cast<size_t>(len) > s.size()) {
        ++i;
        return 0xFFFD;
    }
    uint32_t cp = c & (0xFF >> (len + 1));
    for (int k = 1; k < len; ++k) cp = (cp << 6) | (b(i + static_cast<size_t>(k)) & 0x3F);
    i += static_cast<size_t>(len);
    return cp;
}

namespace {

const char* substituteFor(uint32_t cp) {
    switch (cp) {
        case 0x2192: return "->";
        case 0x2190: return "<-";
        case 0x2191: return "^";
        case 0x2193: return "v";
        case 0x2013: case 0x2014: return "-";
        case 0x2022: case 0x00B7: return "*";
        case 0x2026: return "...";
        case 0x2122: return "TM";
        case 0x00AE: return "(R)";
        case 0x00A9: return "(C)";
        case 0x00D7: return "x";
        case 0x00B0: return "o";
        case 0x2713: return "+";
        case 0x25B2: return "^";
        case 0x25BC: return "v";
        case 0x2248: return "~";
        case 0x00A0: return " ";
        case 0x00B2: return "^2";
        default: return "?";
    }
}

template <typename Fn>
void forEachGlyph(const FontAtlas& font, const std::string& s, Fn&& fn) {
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = utf8Next(s, i);
        if (const GlyphInfo* g = font.glyph(cp)) {
            fn(*g);
            continue;
        }
        for (const char* sub = substituteFor(cp); *sub; ++sub)
            if (const GlyphInfo* g = font.glyph(static_cast<uint8_t>(*sub))) fn(*g);
    }
}

}  // namespace

float FontAtlas::measure(const std::string& s, float sizePx) const {
    float w = 0.0f;
    forEachGlyph(*this, s, [&](const GlyphInfo& g) { w += g.advance; });
    return w * sizePx / kSdfPx;
}

void DrawList::clear(float width, float height) {
    inst_.clear();
    clips_.clear();
    w_ = width;
    h_ = height;
    clips_.push_back(Rect{0, 0, width, height});
}

void DrawList::pushClip(const Rect& r) {
    const Rect& c = clips_.back();
    float x0 = std::max(c.x, r.x), y0 = std::max(c.y, r.y);
    float x1 = std::min(c.right(), r.right()), y1 = std::min(c.bottom(), r.bottom());
    clips_.push_back(Rect{x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)});
}

void DrawList::popClip() {
    if (clips_.size() > 1) clips_.pop_back();
}

DrawInstance& DrawList::push(int kind) {
    inst_.emplace_back();
    DrawInstance& d = inst_.back();
    d = DrawInstance{};
    d.params[0] = static_cast<float>(kind);
    const Rect& c = clips_.back();
    d.clip[0] = c.x;
    d.clip[1] = c.y;
    d.clip[2] = c.right();
    d.clip[3] = c.bottom();
    return d;
}

static void setColor(float* dst, Color c) {
    dst[0] = c.r;
    dst[1] = c.g;
    dst[2] = c.b;
    dst[3] = c.a;
}

static void setRect(float* dst, const Rect& r) {
    dst[0] = r.x;
    dst[1] = r.y;
    dst[2] = r.w;
    dst[3] = r.h;
}

void DrawList::rrect(const Rect& r, float radius, Color top, Color bottom) {
    if (r.w <= 0 || r.h <= 0 || (top.a <= 0 && bottom.a <= 0)) return;
    DrawInstance& d = push(kKindRRect);
    setRect(d.rect, r);
    setColor(d.color, top);
    setColor(d.color2, bottom);
    d.params[1] = radius;
}

void DrawList::stroke(const Rect& r, float radius, float width, Color c) {
    if (r.w <= 0 || r.h <= 0 || c.a <= 0) return;
    DrawInstance& d = push(kKindRRectStroke);
    setRect(d.rect, r);
    setColor(d.color, c);
    setColor(d.color2, c);
    d.params[1] = radius;
    d.params[2] = width;
}

void DrawList::shadow(const Rect& r, float radius, float blur, Color c) {
    DrawInstance& d = push(kKindRRect);
    setRect(d.rect, r);
    setColor(d.color, c);
    setColor(d.color2, c);
    d.params[1] = radius;
    d.params[3] = blur;
}

void DrawList::circle(float cx, float cy, float radius, Color c) {
    rrect(Rect{cx - radius, cy - radius, radius * 2, radius * 2}, radius, c, c);
}

void DrawList::line(float x0, float y0, float x1, float y1, float thickness, Color c) {
    float ht = thickness * 0.5f;
    float pad = ht + 1.5f;
    DrawInstance& d = push(kKindCapsule);
    setRect(d.rect, Rect{std::min(x0, x1) - pad, std::min(y0, y1) - pad, std::fabs(x1 - x0) + 2 * pad,
                         std::fabs(y1 - y0) + 2 * pad});
    d.uv[0] = x0;
    d.uv[1] = y0;
    d.uv[2] = x1;
    d.uv[3] = y1;
    setColor(d.color, c);
    d.params[1] = ht;
}

void DrawList::arc(float cx, float cy, float radius, float thickness, float a0, float a1, Color c) {
    float ht = thickness * 0.5f;
    float pad = radius + ht + 1.5f;
    DrawInstance& d = push(kKindArc);
    setRect(d.rect, Rect{cx - pad, cy - pad, pad * 2, pad * 2});
    d.uv[0] = cx;
    d.uv[1] = cy;
    d.uv[2] = radius;
    d.uv[3] = ht;
    setColor(d.color, c);
    d.color2[0] = a0;
    d.color2[1] = a1;
}

float DrawList::text(const FontAtlas& font, float x, float y, float size, Color c, const std::string& s, float weight) {
    float k = size / FontAtlas::kSdfPx;
    float pen = x;
    forEachGlyph(font, s, [&](const GlyphInfo& g) {
        if (g.hasBitmap && c.a > 0) {
            DrawInstance& d = push(kKindGlyph);
            setRect(d.rect, Rect{pen + g.xoff * k, y + g.yoff * k, g.w * k, g.h * k});
            d.uv[0] = g.u0;
            d.uv[1] = g.v0;
            d.uv[2] = g.u1;
            d.uv[3] = g.v1;
            setColor(d.color, c);
            d.params[1] = FontAtlas::kPixelDistScale;
            d.params[2] = k;
            d.params[3] = weight;
        }
        pen += g.advance * k;
    });
    return pen - x;
}

void DrawList::textIn(const FontAtlas& font, const Rect& r, float size, Color c, const std::string& s, Align align,
                      float weight) {
    std::string shown = s;
    float w = font.measure(shown, size);
    if (w > r.w && r.w > 0) {
        // Elide by whole UTF-8 code points.
        std::vector<size_t> starts;
        for (size_t i = 0; i < s.size();) {
            starts.push_back(i);
            utf8Next(s, i);
        }
        size_t n = starts.size();
        while (n > 0) {
            shown = s.substr(0, starts[n - 1]) + "\xE2\x80\xA6";
            w = font.measure(shown, size);
            if (w <= r.w) break;
            --n;
        }
    }
    float x = r.x;
    if (align == Align::Center) x = r.x + (r.w - w) * 0.5f;
    else if (align == Align::Right) x = r.right() - w;
    float baseline = r.y + r.h * 0.5f + font.capHeight(size) * 0.5f;
    text(font, std::round(x), std::round(baseline), size, c, shown, weight);
}

float DrawList::textWrapped(const FontAtlas& font, const Rect& r, float size, Color c, const std::string& s,
                            float lineHeight, bool draw) {
    std::vector<std::string> words;
    std::string cur;
    for (char ch : s) {
        if (ch == ' ') {
            if (!cur.empty()) words.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    if (!cur.empty()) words.push_back(cur);
    float y = r.y + font.capHeight(size);
    std::string line;
    int lines = 0;
    auto flush = [&]() {
        if (line.empty()) return;
        if (draw) text(font, std::round(r.x), std::round(y), size, c, line);
        y += lineHeight;
        ++lines;
        line.clear();
    };
    for (const std::string& w : words) {
        std::string candidate = line.empty() ? w : line + " " + w;
        if (!line.empty() && font.measure(candidate, size) > r.w) {
            flush();
            line = w;
        } else {
            line = candidate;
        }
    }
    flush();
    return lines > 0 ? (lines - 1) * lineHeight + font.capHeight(size) + font.descent(size) : 0.0f;
}

}  // namespace sfhud
