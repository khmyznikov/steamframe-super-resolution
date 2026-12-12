#include "font.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "util.h"

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wcast-qual"
#endif
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../third_party/stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace sfhud {

namespace {

std::vector<uint32_t> atlasCodepoints() {
    std::vector<uint32_t> cps;
    for (uint32_t c = 32; c < 127; ++c) cps.push_back(c);
    for (uint32_t c = 0xA0; c <= 0xFF; ++c) cps.push_back(c);
    for (uint32_t c : {0x2190u, 0x2191u, 0x2192u, 0x2193u, 0x2013u, 0x2014u, 0x2022u, 0x2026u, 0x2122u, 0x2713u,
                       0x25B2u, 0x25BCu, 0x2248u, 0x2264u, 0x2265u})
        cps.push_back(c);
    return cps;
}

// Built-in 5x7 face for ASCII 32..126 (bit 4 = leftmost column), authored for this HUD.
const uint8_t kBuiltin5x7[95][7] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A},
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}, {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D}, {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00}, {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}, {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08},
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}, {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}, {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    {0x0E, 0x11, 0x01, 0x0D, 0x15, 0x15, 0x0E}, {0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11},
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04},
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
    {0x00, 0x10, 0x08, 0x04, 0x02, 0x01, 0x00}, {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    {0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E}, {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E},
    {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}, {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E},
    {0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08}, {0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}, {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E},
    {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12},
    {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11},
    {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11}, {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E},
    {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, {0x00, 0x00, 0x0D, 0x13, 0x0F, 0x01, 0x01},
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, {0x00, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E},
    {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06}, {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D},
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A},
    {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E},
    {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02},
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08},
    {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00},
};

}  // namespace

void FontAtlas::initAtlas() {
    glyphs_.clear();
    pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0);
    penX_ = 1;
    penY_ = 1;
    rowH_ = 0;
}

bool FontAtlas::place(int w, int h, int& x, int& y) {
    if (penX_ + w + 1 > width_) {
        penX_ = 1;
        penY_ += rowH_ + 1;
        rowH_ = 0;
    }
    if (penY_ + h + 1 > height_) return false;
    x = penX_;
    y = penY_;
    penX_ += w + 1;
    rowH_ = std::max(rowH_, h);
    return true;
}

bool FontAtlas::loadTtf(const std::string& path, std::string& err) {
    std::string data;
    if (!readFile(path, data, 64u << 20) || data.size() < 64) {
        err = "cannot read font " + path;
        return false;
    }
    stbtt_fontinfo info;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data.data());
    int offset = stbtt_GetFontOffsetForIndex(bytes, 0);
    if (offset < 0 || !stbtt_InitFont(&info, bytes, offset)) {
        err = "unsupported font " + path;
        return false;
    }
    if (!stbtt_FindGlyphIndex(&info, 'A') || !stbtt_FindGlyphIndex(&info, '0')) {
        err = "font lacks basic Latin glyphs: " + path;
        return false;
    }
    initAtlas();
    float scale = stbtt_ScaleForPixelHeight(&info, kSdfPx);
    int asc = 0, desc = 0, gap = 0;
    stbtt_GetFontVMetrics(&info, &asc, &desc, &gap);
    ascent_ = static_cast<float>(asc) * scale;
    descent_ = static_cast<float>(-desc) * scale;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    capHeight_ = stbtt_GetCodepointBox(&info, 'H', &bx0, &by0, &bx1, &by1) ? static_cast<float>(by1) * scale
                                                                            : ascent_ * 0.72f;

    for (uint32_t cp : atlasCodepoints()) {
        if (cp != ' ' && !stbtt_FindGlyphIndex(&info, static_cast<int>(cp))) continue;
        GlyphInfo g;
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
        g.advance = static_cast<float>(adv) * scale;
        int w = 0, h = 0, xoff = 0, yoff = 0;
        unsigned char* sdf = stbtt_GetCodepointSDF(&info, scale, static_cast<int>(cp), kPadding, 128,
                                                   kPixelDistScale, &w, &h, &xoff, &yoff);
        if (sdf && w > 0 && h > 0) {
            int ax = 0, ay = 0;
            if (place(w, h, ax, ay)) {
                for (int row = 0; row < h; ++row)
                    std::memcpy(&pixels_[static_cast<size_t>(ay + row) * width_ + ax], sdf + row * w, static_cast<size_t>(w));
                g.u0 = static_cast<float>(ax) / width_;
                g.v0 = static_cast<float>(ay) / height_;
                g.u1 = static_cast<float>(ax + w) / width_;
                g.v1 = static_cast<float>(ay + h) / height_;
                g.xoff = static_cast<float>(xoff);
                g.yoff = static_cast<float>(yoff);
                g.w = static_cast<float>(w);
                g.h = static_cast<float>(h);
                g.hasBitmap = true;
            }
        }
        if (sdf) stbtt_FreeSDF(sdf, nullptr);
        glyphs_[cp] = g;
    }
    source_ = path;
    return true;
}

void FontAtlas::loadBuiltin() {
    initAtlas();
    const float u = 5.0f;  // SDF pixels per font pixel
    ascent_ = 7 * u;
    descent_ = 2 * u;
    capHeight_ = 7 * u;
    const int cellW = static_cast<int>(5 * u) + 2 * kPadding;
    const int cellH = static_cast<int>(7 * u) + 2 * kPadding;
    for (uint32_t cp = 32; cp < 127; ++cp) {
        const uint8_t* rows = kBuiltin5x7[cp - 32];
        GlyphInfo g;
        g.advance = 6 * u;
        int ax = 0, ay = 0;
        if (cp != ' ' && place(cellW, cellH, ax, ay)) {
            for (int py = 0; py < cellH; ++py) {
                for (int px = 0; px < cellW; ++px) {
                    float sx = static_cast<float>(px - kPadding) + 0.5f;
                    float sy = static_cast<float>(py - kPadding) + 0.5f;
                    int cx = static_cast<int>(std::floor(sx / u));
                    int cy = static_cast<int>(std::floor(sy / u));
                    auto lit = [&](int x, int y) {
                        return x >= 0 && x < 5 && y >= 0 && y < 7 && ((rows[y] >> (4 - x)) & 1);
                    };
                    bool inside = lit(cx, cy);
                    float best = 1e9f;
                    for (int y = -2; y < 9; ++y) {
                        for (int x = -2; x < 7; ++x) {
                            if (lit(x, y) == inside) continue;
                            float dx = std::max({x * u - sx, 0.0f, sx - (x + 1) * u});
                            float dy = std::max({y * u - sy, 0.0f, sy - (y + 1) * u});
                            best = std::min(best, std::sqrt(dx * dx + dy * dy));
                        }
                    }
                    float v = 128.0f + (inside ? best : -best) * kPixelDistScale;
                    pixels_[static_cast<size_t>(ay + py) * width_ + ax + px] =
                        static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, v)));
                }
            }
            g.u0 = static_cast<float>(ax) / width_;
            g.v0 = static_cast<float>(ay) / height_;
            g.u1 = static_cast<float>(ax + cellW) / width_;
            g.v1 = static_cast<float>(ay + cellH) / height_;
            g.xoff = static_cast<float>(-kPadding) + 0.5f * u;
            g.yoff = -7 * u - kPadding;
            g.w = static_cast<float>(cellW);
            g.h = static_cast<float>(cellH);
            g.hasBitmap = true;
        }
        glyphs_[cp] = g;
    }
    source_ = "builtin-5x7";
}

const GlyphInfo* FontAtlas::glyph(uint32_t cp) const {
    auto it = glyphs_.find(cp);
    return it == glyphs_.end() ? nullptr : &it->second;
}

std::vector<std::string> fontCandidates(const std::string& explicitPath, const std::string& steamRoot) {
    std::vector<std::string> out;
    if (!explicitPath.empty()) out.push_back(explicitPath);
    if (const char* env = getenv("SF_VR_HUD_FONT"); env && env[0]) out.push_back(env);

    auto collect = [](const std::string& root, int maxDepth) {
        std::vector<std::string> files;
        std::vector<std::pair<std::string, int>> stack{{root, 0}};
        while (!stack.empty() && files.size() < 4000) {
            auto [dir, depth] = stack.back();
            stack.pop_back();
            for (const std::string& name : listDir(dir)) {
                std::string full = joinPath(dir, name);
                if (isDir(full)) {
                    if (depth < maxDepth) stack.emplace_back(full, depth + 1);
                } else {
                    std::string l = toLower(name);
                    if (endsWith(l, ".ttf") || endsWith(l, ".otf") || endsWith(l, ".ttc")) files.push_back(full);
                }
            }
        }
        std::sort(files.begin(), files.end());
        return files;
    };

    std::vector<std::string> steamFonts;
    for (const char* rel : {"clientui/fonts", "steamui/fonts", "public/fonts", "tenfoot/resource/fonts", "resource/fonts"}) {
        std::vector<std::string> f = collect(joinPath(steamRoot, rel), 3);
        steamFonts.insert(steamFonts.end(), f.begin(), f.end());
    }
    for (const char* want : {"motivasans-regular", "motiva sans regular", "motivasansregular", "motivasans-medium",
                             "gonotokurrent-regular"}) {
        for (const std::string& f : steamFonts) {
            std::string b = toLower(baseName(f));
            if (b.find(want) != std::string::npos) out.push_back(f);
        }
    }
    for (const std::string& f : steamFonts)
        if (toLower(baseName(f)).find("motiva") != std::string::npos && toLower(f).find("italic") == std::string::npos)
            out.push_back(f);

    std::vector<std::string> sys;
    for (const std::string& root : {std::string("/usr/share/fonts"), std::string("/usr/local/share/fonts"),
                                    joinPath(homeDir(), ".local/share/fonts")}) {
        std::vector<std::string> f = collect(root, 4);
        sys.insert(sys.end(), f.begin(), f.end());
    }
    for (const char* want : {"notosans-regular.ttf", "notosans[wdth,wght].ttf", "dejavusans.ttf", "liberationsans-regular.ttf",
                             "ubuntusans[wdth,wght].ttf", "ubuntu-r.ttf", "roboto-regular.ttf", "opensans-regular.ttf",
                             "cantarell-regular.otf", "cantarell-vf.otf"}) {
        for (const std::string& f : sys)
            if (toLower(baseName(f)) == want) out.push_back(f);
    }
    for (const std::string& f : sys) {
        std::string b = toLower(baseName(f));
        if (b.find("mono") == std::string::npos && b.find("italic") == std::string::npos &&
            b.find("bold") == std::string::npos && b.find("serif") == std::string::npos)
            out.push_back(f);
    }
    return out;
}

void loadBestFont(FontAtlas& atlas, const std::string& explicitPath, const std::string& steamRoot) {
    std::string err;
    if (explicitPath == "builtin") {
        atlas.loadBuiltin();
        return;
    }
    for (const std::string& cand : fontCandidates(explicitPath, steamRoot))
        if (atlas.loadTtf(cand, err)) return;
    atlas.loadBuiltin();
}

}  // namespace sfhud
