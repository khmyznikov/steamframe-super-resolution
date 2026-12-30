// Freestanding bounded parser for flat-theater live.ini configuration.
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no locale-sensitive libc).
#pragma once

#include <stddef.h>
#include <stdint.h>

enum SfFlatMode : uint8_t {
    SF_FLAT_MODE_OFF         = 0u,
    SF_FLAT_MODE_OBSERVE     = 1u,
    SF_FLAT_MODE_NEUTRAL     = 2u,
    SF_FLAT_MODE_FIXED       = 3u,
    SF_FLAT_MODE_THEATER_VRS = 4u,
};

struct SfFlatConfig {
    uint32_t   version     = 1u;
    bool       enabled     = false;
    SfFlatMode mode        = SF_FLAT_MODE_OFF;
    bool       eyetrack    = true;
    float      foveaDeg    = 13.0f;
    float      midDeg      = 24.0f;
    uint32_t   maxFragment = 2u;   // 2 = Balanced (1x1 -> 2x1 -> 2x2), 4 = Experimental Perf (1x1 -> 2x2 -> 4x4)
    uint32_t   fpsLimit    = 0u;   // 0 = Off/Unlimited (headset VSync), or 30..120 FPS Theater swapchain cap
    uint8_t    upscale     = 0u;   // 0 = Valve Stock fsharp_2d, 1 = Calm SGSR 1, 2 = Crisp RGB vector
    uint8_t    sharpTier   = 1u;   // 0 = Soft (0.65x), 1 = Med (1.00x), 2 = High (1.40x)
    bool       upscaleFxaa = true; // Ridge FXAA pre-filter in Calm mode
    bool       debug       = false;
};

static inline const char* sfFlatModeName(SfFlatMode m) {
    switch (m) {
        case SF_FLAT_MODE_OBSERVE:     return "observe";
        case SF_FLAT_MODE_NEUTRAL:     return "neutral";
        case SF_FLAT_MODE_FIXED:       return "fixed";
        case SF_FLAT_MODE_THEATER_VRS: return "theater_vrs";
        case SF_FLAT_MODE_OFF:
        default:                       return "off";
    }
}

static inline bool sfFlatStrEq(const char* s, size_t n, const char* lit) {
    size_t i = 0u;
    while (i < n && lit[i] != '\0') {
        if (s[i] != lit[i]) return false;
        ++i;
    }
    return i == n && lit[i] == '\0';
}

static inline bool sfFlatParseUint(const char* s, size_t n, uint32_t& out) {
    if (n == 0u || n > 10u) return false;
    uint64_t acc = 0u;
    for (size_t i = 0u; i < n; ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return false;
        acc = acc * 10u + static_cast<uint64_t>(c - '0');
        if (acc > 0xFFFFFFFFULL) return false;
    }
    out = static_cast<uint32_t>(acc);
    return true;
}

static inline bool sfFlatParseFloat(const char* s, size_t n, float& out) {
    if (n == 0u || n > 24u) return false;
    size_t i = 0u;
    float sign = 1.0f;
    if (s[i] == '-') { sign = -1.0f; ++i; }
    else if (s[i] == '+') { ++i; }
    if (i >= n) return false;
    float val = 0.0f;
    bool anyDigits = false;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        val = val * 10.0f + static_cast<float>(s[i] - '0');
        anyDigits = true;
        ++i;
    }
    if (i < n && s[i] == '.') {
        ++i;
        float fracScale = 0.1f;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            val += static_cast<float>(s[i] - '0') * fracScale;
            fracScale *= 0.1f;
            anyDigits = true;
            ++i;
        }
    }
    if (!anyDigits || i != n) return false;
    out = sign * val;
    return __builtin_isfinite(out);
}

static inline void sfClampFlatConfig(SfFlatConfig& c) {
    if (c.foveaDeg < 4.0f) c.foveaDeg = 4.0f;
    if (c.foveaDeg > 28.0f) c.foveaDeg = 28.0f;
    if (c.midDeg < c.foveaDeg + 4.0f) c.midDeg = c.foveaDeg + 4.0f;
    if (c.midDeg > 55.0f) c.midDeg = 55.0f;
    c.maxFragment = (c.maxFragment >= 4u) ? 4u : 2u;
    if (c.fpsLimit != 0u) {
        if (c.fpsLimit < 15u) c.fpsLimit = 15u;
        if (c.fpsLimit > 240u) c.fpsLimit = 240u;
    }
    if (c.upscale > 2u) c.upscale = 0u;
    if (c.sharpTier > 2u) c.sharpTier = 1u;
}

static inline void sfParseFlatConfigIni(const char* buf, size_t len, SfFlatConfig& cfg) {
    if (!buf || len == 0u) return;
    size_t pos = 0u;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && buf[eol] != '\n' && buf[eol] != '\r') ++eol;
        // Trim whitespace & comments
        size_t a = pos, b = eol;
        while (a < b && (buf[a] == ' ' || buf[a] == '\t')) ++a;
        if (a < b && buf[a] != '#') {
            size_t eq = a;
            while (eq < b && buf[eq] != '=') ++eq;
            if (eq < b) {
                size_t ka = a, kb = eq;
                while (kb > ka && (buf[kb - 1] == ' ' || buf[kb - 1] == '\t')) --kb;
                size_t va = eq + 1u, vb = b;
                while (va < vb && (buf[va] == ' ' || buf[va] == '\t')) ++va;
                while (vb > va && (buf[vb - 1] == ' ' || buf[vb - 1] == '\t')) --vb;

                const char* k = buf + ka;
                size_t kn = kb - ka;
                const char* v = buf + va;
                size_t vn = vb - va;
                uint32_t uv = 0u;
                float fv = 0.0f;

                if (sfFlatStrEq(k, kn, "version") && sfFlatParseUint(v, vn, uv)) {
                    cfg.version = uv;
                } else if (sfFlatStrEq(k, kn, "enabled") && sfFlatParseUint(v, vn, uv)) {
                    cfg.enabled = (uv != 0u);
                } else if (sfFlatStrEq(k, kn, "eyetrack") && sfFlatParseUint(v, vn, uv)) {
                    cfg.eyetrack = (uv != 0u);
                } else if (sfFlatStrEq(k, kn, "debug") && sfFlatParseUint(v, vn, uv)) {
                    cfg.debug = (uv != 0u);
                } else if (sfFlatStrEq(k, kn, "max_fragment") && sfFlatParseUint(v, vn, uv)) {
                    cfg.maxFragment = uv;
                } else if (sfFlatStrEq(k, kn, "fps_limit") && sfFlatParseUint(v, vn, uv)) {
                    cfg.fpsLimit = uv;
                } else if (sfFlatStrEq(k, kn, "upscale")) {
                    if (sfFlatStrEq(v, vn, "stock") || sfFlatStrEq(v, vn, "0"))      cfg.upscale = 0u;
                    else if (sfFlatStrEq(v, vn, "calm") || sfFlatStrEq(v, vn, "sgsr1") || sfFlatStrEq(v, vn, "1")) cfg.upscale = 1u;
                    else if (sfFlatStrEq(v, vn, "crisp") || sfFlatStrEq(v, vn, "2")) cfg.upscale = 2u;
                } else if (sfFlatStrEq(k, kn, "sharp_tier") && sfFlatParseUint(v, vn, uv)) {
                    cfg.sharpTier = static_cast<uint8_t>(uv <= 2u ? uv : 1u);
                } else if (sfFlatStrEq(k, kn, "upscale_fxaa") && sfFlatParseUint(v, vn, uv)) {
                    cfg.upscaleFxaa = (uv != 0u);
                } else if (sfFlatStrEq(k, kn, "fovea_deg") && sfFlatParseFloat(v, vn, fv)) {
                    cfg.foveaDeg = fv;
                } else if (sfFlatStrEq(k, kn, "mid_deg") && sfFlatParseFloat(v, vn, fv)) {
                    cfg.midDeg = fv;
                } else if (sfFlatStrEq(k, kn, "mode")) {
                    if (sfFlatStrEq(v, vn, "off"))              cfg.mode = SF_FLAT_MODE_OFF;
                    else if (sfFlatStrEq(v, vn, "observe"))     cfg.mode = SF_FLAT_MODE_OBSERVE;
                    else if (sfFlatStrEq(v, vn, "neutral"))     cfg.mode = SF_FLAT_MODE_NEUTRAL;
                    else if (sfFlatStrEq(v, vn, "fixed"))       cfg.mode = SF_FLAT_MODE_FIXED;
                    else if (sfFlatStrEq(v, vn, "theater_vrs")) cfg.mode = SF_FLAT_MODE_THEATER_VRS;
                }
            }
        }
        pos = eol + 1u;
    }
    sfClampFlatConfig(cfg);
}
