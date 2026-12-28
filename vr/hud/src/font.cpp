#include "font.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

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

struct FontAtlas::MappedFontFile {
    std::string path;
    bool ownedMmap = false;
    bool openAttempted = false;
    const unsigned char* bytes = nullptr;
    size_t len = 0;
    std::vector<stbtt_fontinfo> faces;  // up to 4 faces for .ttc collections (e.g. NotoSansCJK-Regular.ttc)

    ~MappedFontFile() {
        if (ownedMmap && bytes && len > 0) {
            munmap(const_cast<unsigned char*>(bytes), len);
        }
    }

    bool initFromMemory(const unsigned char* ptr, size_t size) {
        bytes = ptr;
        len = size;
        faces.clear();
        for (int idx = 0; idx < 4; ++idx) {
            int off = stbtt_GetFontOffsetForIndex(bytes, idx);
            if (off < 0 || static_cast<size_t>(off) >= len) break;
            if (idx > 0 && off == stbtt_GetFontOffsetForIndex(bytes, 0)) break;
            stbtt_fontinfo info{};
            if (stbtt_InitFont(&info, bytes, off)) {
                faces.push_back(info);
            }
        }
        return !faces.empty();
    }

    bool ensureOpened() {
        if (openAttempted) return !faces.empty();
        openAttempted = true;
        int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st = {};
        if (::fstat(fd, &st) != 0 || st.st_size < 64 || st.st_size > (128LL << 20)) {
            ::close(fd);
            return false;
        }
        size_t sz = static_cast<size_t>(st.st_size);
        void* mp = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mp == MAP_FAILED || !mp) return false;
        ownedMmap = true;
        return initFromMemory(static_cast<const unsigned char*>(mp), sz);
    }
};

FontAtlas::~FontAtlas() { clearFallbacks(); }

void FontAtlas::clearFallbacks() {
    for (MappedFontFile* mf : fontFiles_) delete mf;
    fontFiles_.clear();
    fallbackPaths_.clear();
}

void FontAtlas::initAtlas(int w, int h) {
    width_ = w;
    height_ = h;
    glyphs_.clear();
    pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_), 0);
    penX_ = 1;
    penY_ = 1;
    rowH_ = 0;
    ++revision_;
}

bool FontAtlas::placeGlyph(int w, int h, int& x, int& y) const {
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

static void edt1d(const float* f, float* d, int n, std::vector<int>& v, std::vector<float>& z) {
    if (n <= 0) return;
    v.resize(static_cast<size_t>(n));
    z.resize(static_cast<size_t>(n + 1));
    int k = 0;
    v[0] = 0;
    z[0] = -1e20f;
    z[1] = +1e20f;
    for (int q = 1; q < n; ++q) {
        float s = 0.0f;
        while (k >= 0) {
            int vk = v[static_cast<size_t>(k)];
            s = ((f[q] + static_cast<float>(q * q)) - (f[vk] + static_cast<float>(vk * vk))) /
                static_cast<float>(2 * q - 2 * vk);
            if (s > z[static_cast<size_t>(k)]) break;
            --k;
        }
        ++k;
        v[static_cast<size_t>(k)] = q;
        z[static_cast<size_t>(k)] = s;
        z[static_cast<size_t>(k + 1)] = +1e20f;
    }
    k = 0;
    for (int q = 0; q < n; ++q) {
        while (z[static_cast<size_t>(k + 1)] < static_cast<float>(q)) ++k;
        float dx = static_cast<float>(q - v[static_cast<size_t>(k)]);
        d[q] = dx * dx + f[v[static_cast<size_t>(k)]];
    }
}

static void edt2d(std::vector<float>& grid, int w, int h) {
    std::vector<float> lineIn(static_cast<size_t>(std::max(w, h)));
    std::vector<float> lineOut(static_cast<size_t>(std::max(w, h)));
    std::vector<int> v;
    std::vector<float> z;
    for (int y = 0; y < h; ++y) {
        edt1d(&grid[static_cast<size_t>(y) * static_cast<size_t>(w)], lineOut.data(), w, v, z);
        std::memcpy(&grid[static_cast<size_t>(y) * static_cast<size_t>(w)], lineOut.data(),
                    static_cast<size_t>(w) * sizeof(float));
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) lineIn[static_cast<size_t>(y)] = grid[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
        edt1d(lineIn.data(), lineOut.data(), h, v, z);
        for (int y = 0; y < h; ++y) grid[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = lineOut[static_cast<size_t>(y)];
    }
}

// 4x-supersampled scanline + exact 2D separable EDT SDF generator for OpenType CFF (`STBTT_vcubic`)
// and overlapping-stroke CJK glyphs (where `stbtt_GetCodepointSDF` skips cubic Beziers).
static bool rasterizeSupersampledEdtSdf(const stbtt_fontinfo& info, float scale, uint32_t cp,
                                        std::vector<uint8_t>& outSdf, int& outW, int& outH,
                                        int& outXoff, int& outYoff) {
    constexpr int kSub = 4;
    int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
    stbtt_GetCodepointBitmapBox(&info, static_cast<int>(cp), scale, scale, &ix0, &iy0, &ix1, &iy1);
    int bw = ix1 - ix0;
    int bh = iy1 - iy0;
    if (bw <= 0 || bh <= 0 || bw > 256 || bh > 256) return false;

    outW = bw + 2 * FontAtlas::kPadding;
    outH = bh + 2 * FontAtlas::kPadding;
    outXoff = ix0 - FontAtlas::kPadding;
    outYoff = iy0 - FontAtlas::kPadding;

    const float subScale = scale * static_cast<float>(kSub);
    int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
    stbtt_GetCodepointBitmapBox(&info, static_cast<int>(cp), subScale, subScale, &sx0, &sy0, &sx1, &sy1);
    int sbw = sx1 - sx0;
    int sbh = sy1 - sy0;
    if (sbw <= 0 || sbh <= 0) return false;

    const int hiW = outW * kSub;
    const int hiH = outH * kSub;
    std::vector<uint8_t> hiBmp(static_cast<size_t>(hiW) * static_cast<size_t>(hiH), 0u);
    int putX = std::max(0, std::min(hiW - 1, sx0 - outXoff * kSub));
    int putY = std::max(0, std::min(hiH - 1, sy0 - outYoff * kSub));
    int drawW = std::min(sbw, hiW - putX);
    int drawH = std::min(sbh, hiH - putY);
    if (drawW <= 0 || drawH <= 0) return false;

    stbtt_MakeCodepointBitmap(&info, &hiBmp[static_cast<size_t>(putY) * static_cast<size_t>(hiW) + static_cast<size_t>(putX)],
                              drawW, drawH, hiW, subScale, subScale, static_cast<int>(cp));

    const size_t totalHi = static_cast<size_t>(hiW) * static_cast<size_t>(hiH);
    constexpr float kInf = 1e12f;
    std::vector<float> d2ToInside(totalHi, kInf);
    std::vector<float> d2ToOutside(totalHi, kInf);
    bool anyInside = false;
    for (size_t i = 0; i < totalHi; ++i) {
        if (hiBmp[i] >= 128u) {
            d2ToInside[i] = 0.0f;
            anyInside = true;
        } else {
            d2ToOutside[i] = 0.0f;
        }
    }
    if (!anyInside) return false;

    edt2d(d2ToInside, hiW, hiH);
    edt2d(d2ToOutside, hiW, hiH);

    outSdf.resize(static_cast<size_t>(outW) * static_cast<size_t>(outH));
    const float invSub = 1.0f / static_cast<float>(kSub);
    for (int oy = 0; oy < outH; ++oy) {
        for (int ox = 0; ox < outW; ++ox) {
            // Average the central 2x2 subpixels of each 4x4 supersample cell for subpixel-smooth SDF contours
            float signedSum = 0.0f;
            for (int sy = 1; sy <= 2; ++sy) {
                for (int sx = 1; sx <= 2; ++sx) {
                    size_t idx = static_cast<size_t>(oy * kSub + sy) * static_cast<size_t>(hiW) +
                                 static_cast<size_t>(ox * kSub + sx);
                    float sd = (hiBmp[idx] >= 128u) ? (std::sqrt(d2ToOutside[idx]) - 0.5f)
                                                    : -(std::sqrt(d2ToInside[idx]) - 0.5f);
                    signedSum += sd;
                }
            }
            float distSdfPx = (0.25f * signedSum) * invSub;
            float val = 128.0f + distSdfPx * FontAtlas::kPixelDistScale;
            outSdf[static_cast<size_t>(oy) * static_cast<size_t>(outW) + static_cast<size_t>(ox)] =
                static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, val)));
        }
    }
    return true;
}

static bool rasterizeGlyphFromFace(const stbtt_fontinfo& info, float scale, uint32_t cp,
                                   int width, int height, std::vector<uint8_t>& pixels,
                                   const std::function<bool(int, int, int&, int&)>& placer,
                                   GlyphInfo& outG) {
    if (cp != ' ' && cp != 0x3000u && !stbtt_FindGlyphIndex(&info, static_cast<int>(cp))) {
        return false;
    }
    GlyphInfo g{};
    int adv = 0, lsb = 0;
    if (cp == 0x3000u && !stbtt_FindGlyphIndex(&info, 0x3000)) {
        g.advance = FontAtlas::kSdfPx * 0.90f;
        outG = g;
        return true;
    }
    stbtt_GetCodepointHMetrics(&info, static_cast<int>(cp), &adv, &lsb);
    g.advance = static_cast<float>(adv) * scale;
    if (cp == ' ' || cp == 0x00A0u || cp == 0x3000u) {
        if (g.advance <= 0.5f) g.advance = (cp == 0x3000u) ? FontAtlas::kSdfPx * 0.90f : FontAtlas::kSdfPx * 0.28f;
        outG = g;
        return true;
    }

    int w = 0, h = 0, xoff = 0, yoff = 0;
    bool placedOk = true;

    // Use 4x-supersampled scanline + exact 2D EDT SDF for OpenType CFF (`info.cff.size != 0`, e.g. NotoSansCJK.ttc)
    // and CJK ideographs/kana (overlapping stroke contours), where `stbtt_GetCodepointSDF` omits `STBTT_vcubic`.
    const bool useEdtSdf = (info.cff.size != 0) || (cp >= 0x2E80u);
    if (useEdtSdf) {
        std::vector<uint8_t> edtBuf;
        if (rasterizeSupersampledEdtSdf(info, scale, cp, edtBuf, w, h, xoff, yoff) && w > 0 && h > 0) {
            int ax = 0, ay = 0;
            if (placer(w, h, ax, ay)) {
                for (int row = 0; row < h; ++row) {
                    std::memcpy(&pixels[static_cast<size_t>(ay + row) * static_cast<size_t>(width) + static_cast<size_t>(ax)],
                                edtBuf.data() + static_cast<size_t>(row) * static_cast<size_t>(w),
                                static_cast<size_t>(w));
                }
                g.u0 = static_cast<float>(ax) / static_cast<float>(width);
                g.v0 = static_cast<float>(ay) / static_cast<float>(height);
                g.u1 = static_cast<float>(ax + w) / static_cast<float>(width);
                g.v1 = static_cast<float>(ay + h) / static_cast<float>(height);
                g.xoff = static_cast<float>(xoff);
                g.yoff = static_cast<float>(yoff);
                g.w = static_cast<float>(w);
                g.h = static_cast<float>(h);
                g.hasBitmap = true;
            } else {
                placedOk = false;
            }
        }
        if (!placedOk) return false;
        outG = g;
        return true;
    }

    unsigned char* sdf = stbtt_GetCodepointSDF(&info, scale, static_cast<int>(cp), FontAtlas::kPadding, 128,
                                               FontAtlas::kPixelDistScale, &w, &h, &xoff, &yoff);
    if (sdf && w > 0 && h > 0) {
        int ax = 0, ay = 0;
        if (placer(w, h, ax, ay)) {
            for (int row = 0; row < h; ++row) {
                std::memcpy(&pixels[static_cast<size_t>(ay + row) * static_cast<size_t>(width) + static_cast<size_t>(ax)],
                            sdf + row * w, static_cast<size_t>(w));
            }
            g.u0 = static_cast<float>(ax) / static_cast<float>(width);
            g.v0 = static_cast<float>(ay) / static_cast<float>(height);
            g.u1 = static_cast<float>(ax + w) / static_cast<float>(width);
            g.v1 = static_cast<float>(ay + h) / static_cast<float>(height);
            g.xoff = static_cast<float>(xoff);
            g.yoff = static_cast<float>(yoff);
            g.w = static_cast<float>(w);
            g.h = static_cast<float>(h);
            g.hasBitmap = true;
        } else {
            placedOk = false;
        }
    }
    if (sdf) stbtt_FreeSDF(sdf, nullptr);
    if (!placedOk) return false;
    outG = g;
    return true;
}

bool FontAtlas::loadTtf(const std::string& path, std::string& err) {
    std::string data;
    if (!readFile(path, data, 64u << 20) || data.size() < 64) {
        err = "cannot read font " + path;
        return false;
    }
    auto* primary = new MappedFontFile();
    primary->path = path;
    primary->openAttempted = true;
    if (!primary->initFromMemory(reinterpret_cast<const unsigned char*>(data.data()), data.size()) ||
        !stbtt_FindGlyphIndex(&primary->faces[0], 'A') || !stbtt_FindGlyphIndex(&primary->faces[0], '0')) {
        delete primary;
        err = "unsupported or non-Latin primary font " + path;
        return false;
    }

    clearFallbacks();
    primaryData_ = std::move(data);
    // Re-bind face pointers to stable `primaryData_` buffer after move
    primary->initFromMemory(reinterpret_cast<const unsigned char*>(primaryData_.data()), primaryData_.size());
    fontFiles_.push_back(primary);
    hasTtf_ = true;

    // 2048x2048 R8 SDF atlas (~4 MB VRAM) holds ~1,400+ dynamic CJK/Unicode glyphs alongside ASCII/Latin-1!
    initAtlas(2048, 2048);
    const stbtt_fontinfo& info = primary->faces[0];
    float scale = stbtt_ScaleForPixelHeight(&info, kSdfPx);
    int asc = 0, desc = 0, gap = 0;
    stbtt_GetFontVMetrics(&info, &asc, &desc, &gap);
    ascent_ = static_cast<float>(asc) * scale;
    descent_ = static_cast<float>(-desc) * scale;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    capHeight_ = stbtt_GetCodepointBox(&info, 'H', &bx0, &by0, &bx1, &by1) ? static_cast<float>(by1) * scale
                                                                            : ascent_ * 0.72f;

    auto placer = [this](int w, int h, int& ax, int& ay) { return placeGlyph(w, h, ax, ay); };
    for (uint32_t cp : atlasCodepoints()) {
        GlyphInfo g{};
        if (rasterizeGlyphFromFace(info, scale, cp, width_, height_, pixels_, placer, g)) {
            glyphs_[cp] = CachedGlyph{true, g};
        }
    }
    ++revision_;
    source_ = path;
    return true;
}

void FontAtlas::addFallbackFont(const std::string& path) {
    if (!hasTtf_ || path.empty() || path == source_) return;
    for (const std::string& existing : fallbackPaths_) {
        if (existing == path) return;
    }
    if (!isFile(path)) return;
    fallbackPaths_.push_back(path);
    auto* fb = new MappedFontFile();
    fb->path = path;
    fontFiles_.push_back(fb);
}

void FontAtlas::loadBuiltin() {
    clearFallbacks();
    primaryData_.clear();
    hasTtf_ = false;
    initAtlas(1024, 1024);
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
        if (cp != ' ' && placeGlyph(cellW, cellH, ax, ay)) {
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
        glyphs_[cp] = CachedGlyph{true, g};
    }
    ++revision_;
    source_ = "builtin-5x7";
}

const GlyphInfo* FontAtlas::rasterizeDynamic(uint32_t cp) const {
    if (!hasTtf_ || cp < 32u || cp == 0xFFFDu || cp > 0x10FFFFu) {
        glyphs_[cp] = CachedGlyph{false, {}};
        return nullptr;
    }
    auto placer = [this](int w, int h, int& ax, int& ay) { return placeGlyph(w, h, ax, ay); };
    for (MappedFontFile* mf : fontFiles_) {
        if (!mf->ensureOpened()) continue;
        for (const stbtt_fontinfo& face : mf->faces) {
            if (cp != 0x3000u && !stbtt_FindGlyphIndex(&face, static_cast<int>(cp))) continue;
            float scale = stbtt_ScaleForPixelHeight(&face, kSdfPx);
            GlyphInfo g{};
            if (rasterizeGlyphFromFace(face, scale, cp, width_, height_, pixels_, placer, g)) {
                ++revision_;
                auto [it, _] = glyphs_.emplace(cp, CachedGlyph{true, g});
                return &it->second.info;
            }
        }
    }
    glyphs_[cp] = CachedGlyph{false, {}};
    return nullptr;
}

const GlyphInfo* FontAtlas::glyph(uint32_t cp) const {
    auto it = glyphs_.find(cp);
    if (it != glyphs_.end()) {
        return it->second.valid ? &it->second.info : nullptr;
    }
    return rasterizeDynamic(cp);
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
    std::vector<std::string> cands = fontCandidates(explicitPath, steamRoot);
    bool loaded = false;
    for (const std::string& cand : cands) {
        if (atlas.loadTtf(cand, err)) {
            loaded = true;
            break;
        }
    }
    if (!loaded) {
        atlas.loadBuiltin();
        return;
    }

    // Register lazily-mmapped world-script + Pan-CJK fallback faces (Issue #1: Japanese / Korean / Chinese / Cyrillic / Symbols).
    const std::string cjkFallbacks[] = {
        joinPath(steamRoot, "clientui/fonts/GoNotoKurrent-Regular.ttf"),
        joinPath(steamRoot, "steamui/fonts/GoNotoKurrent-Regular.ttf"),
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    };
    for (const std::string& fb : cjkFallbacks) {
        atlas.addFallbackFont(fb);
    }
    for (const std::string& cand : cands) {
        std::string b = toLower(baseName(cand));
        if (b.find("cjk") != std::string::npos || b.find("gonoto") != std::string::npos ||
            b.find("notosans-regular") != std::string::npos || b.find("dejavusans.ttf") != std::string::npos) {
            atlas.addFallbackFont(cand);
        }
    }
}

}  // namespace sfhud
