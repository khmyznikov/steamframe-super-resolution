// SDF font atlas: stb_truetype signed-distance glyphs from a system/Steam TTF (Motiva Sans preferred),
// with a built-in 5x7 bitmap fallback face (converted to SDF) so the HUD never depends on installed fonts.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace sfhud {

struct GlyphInfo {
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // atlas uv
    float xoff = 0, yoff = 0, w = 0, h = 0;  // quad relative to pen/baseline in SDF pixels
    float advance = 0;                       // SDF pixels
    bool hasBitmap = false;
};

class FontAtlas {
public:
    static constexpr float kSdfPx = 44.0f;
    static constexpr int kPadding = 6;
    static constexpr float kPixelDistScale = 128.0f / kPadding;

    FontAtlas() = default;
    ~FontAtlas();
    FontAtlas(const FontAtlas&) = delete;
    FontAtlas& operator=(const FontAtlas&) = delete;

    bool loadTtf(const std::string& path, std::string& err);
    void addFallbackFont(const std::string& path);
    void loadBuiltin();

    const GlyphInfo* glyph(uint32_t cp) const;
    float measure(const std::string& utf8, float sizePx) const;
    float ascent(float sizePx) const { return ascent_ * sizePx / kSdfPx; }
    float descent(float sizePx) const { return descent_ * sizePx / kSdfPx; }  // positive
    float capHeight(float sizePx) const { return capHeight_ * sizePx / kSdfPx; }

    int width() const { return width_; }
    int height() const { return height_; }
    uint64_t revision() const { return revision_; }
    const std::vector<uint8_t>& pixels() const { return pixels_; }
    const std::string& source() const { return source_; }

private:
    struct CachedGlyph {
        bool valid = false;
        GlyphInfo info{};
    };
    struct MappedFontFile;

    bool place(int w, int h, int& x, int yOut) const = delete;
    bool placeGlyph(int w, int h, int& x, int& y) const;
    void initAtlas(int w, int h);
    void clearFallbacks();
    const GlyphInfo* rasterizeDynamic(uint32_t cp) const;

    mutable std::unordered_map<uint32_t, CachedGlyph> glyphs_;
    mutable std::vector<uint8_t> pixels_;
    int width_ = 1024, height_ = 1024;
    mutable int penX_ = 1, penY_ = 1, rowH_ = 0;
    mutable uint64_t revision_ = 0;
    float ascent_ = 0, descent_ = 0, capHeight_ = 0;
    std::string source_;
    bool hasTtf_ = false;
    std::string primaryData_;
    mutable std::vector<MappedFontFile*> fontFiles_;
    std::vector<std::string> fallbackPaths_;
};

// Searches (in order): explicit path, $SF_VR_HUD_FONT, Steam client fonts (Motiva Sans), common system
// fonts (Noto Sans, DejaVu Sans, Liberation Sans, Ubuntu, Cantarell), then any TTF under /usr/share/fonts.
std::vector<std::string> fontCandidates(const std::string& explicitPath, const std::string& steamRoot);
void loadBestFont(FontAtlas& atlas, const std::string& explicitPath, const std::string& steamRoot);

}  // namespace sfhud
