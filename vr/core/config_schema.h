// Freestanding C++17 configuration schema, mode enums, activation env keys, and INI parser.
// Compatible with glibc freestanding (-fno-exceptions -fno-rtti), Android Bionic (-nostdinc), and C++17 STL.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Canonical decoupled activation environment variables:
// - OpenXR API layer (Lepton Android + Host Linux OpenXR): SF_VR_ENABLE_OPENXR=1
// - OpenVR LD_PRELOAD shim (Proton / Linux OpenVR):        SF_VR_ENABLE_OPENVR=1
// - Vulkan engine optimizer layer (MSRTSS / Source alpha): SF_VR_ENABLE_VK_OPT=1
static constexpr const char* kSfEnvEnableOpenXr      = "SF_VR_ENABLE_OPENXR";
static constexpr const char* kSfEnvDisableOpenXr     = "SF_VR_DISABLE_OPENXR";
static constexpr const char* kSfEnvEnableOpenVr      = "SF_VR_ENABLE_OPENVR";
static constexpr const char* kSfEnvDisableOpenVr     = "SF_VR_DISABLE_OPENVR";
static constexpr const char* kSfEnvEnableVkOpt       = "SF_VR_ENABLE_VK_OPT";
static constexpr const char* kSfEnvDisableVkOpt      = "SF_VR_DISABLE_VK_OPT";
static constexpr const char* kSfEnvEngineProfile     = "SF_VR_ENGINE_PROFILE";
static constexpr const char* kSfEnvLegacyEnable      = "ENABLE_SF_VR_UPSCALE";
static constexpr const char* kSfEnvLegacyDisable     = "DISABLE_SF_VR_UPSCALE";

enum SfDispMode : int32_t {
    SF_DISP_NPU         = 0,
    SF_DISP_NPU_SPLIT   = 1,
    SF_DISP_GPU         = 2,
    SF_DISP_NEAREST     = 3,
    SF_DISP_BILINEAR    = 4,
    SF_DISP_FGPU        = 5,
    SF_DISP_FGPU_SPLIT  = 6,
    SF_DISP_SGSR1       = 7,
    SF_DISP_SGSR1_SPLIT = 8,
    SF_DISP_SGSR2       = 9,
    SF_DISP_SGSR2_SPLIT = 10,
    SF_DISP_OFF         = 11,
    SF_DISP_PASSTHRU    = 12,
    SF_DISP_CRISP       = 13,
    SF_DISP_CRISP_SPLIT = 14,
};

enum SfCompareMode : int32_t {
    SF_COMPARE_NEAREST  = 0,
    SF_COMPARE_CATMULL  = 1,
    SF_COMPARE_BILINEAR = 2,
    SF_COMPARE_FGPU     = 3,
};

enum SfEngineProfile : int32_t {
    SF_ENGINE_GENERIC      = 0,
    SF_ENGINE_SOURCE_DXVK9 = 1,
    SF_ENGINE_UNITY        = 2,
    SF_ENGINE_UNREAL       = 3,
};

enum SfLiveSeenBit : uint32_t {
    SF_SEEN_SCALE       = 1u << 0,
    SF_SEEN_RENDER_PX   = 1u << 1,
    SF_SEEN_MODE        = 1u << 2,
    SF_SEEN_COMPARE     = 1u << 3,
    SF_SEEN_ROI         = 1u << 4,
    SF_SEEN_SHARPNESS   = 1u << 5,
    SF_SEEN_HUD         = 1u << 6,
    SF_SEEN_FXAA        = 1u << 7,
    SF_SEEN_ZEROCOPY    = 1u << 8,
    SF_SEEN_AFFINITY    = 1u << 9,
    SF_SEEN_EYETRACK    = 1u << 10,
    SF_SEEN_GAZE_X      = 1u << 11,
    SF_SEEN_GAZE_Y      = 1u << 12,
    SF_SEEN_MSRTSS      = 1u << 13,
    SF_SEEN_ALPHASS     = 1u << 14,
    SF_SEEN_ALPHAGAZE   = 1u << 15,
    SF_SEEN_COMPFUSE    = 1u << 16,
    SF_SEEN_FDM         = 1u << 17,
    SF_SEEN_JITTER_SX   = 1u << 18,
    SF_SEEN_JITTER_SY   = 1u << 19,
    SF_SEEN_JITTER_OFF  = 1u << 20,
    SF_SEEN_ENGINE      = 1u << 21,
    SF_SEEN_SCENEVRS    = 1u << 22,
};

struct SfLiveConfig {
    uint32_t seenMask       = 0u;
    float    renderScale    = 5.0f / 7.0f;
    uint32_t renderPx       = 0u;
    int32_t  dispMode       = SF_DISP_SGSR1;
    bool     fullEyeMode    = false;
    int32_t  compareMode    = SF_COMPARE_FGPU;
    int32_t  roiLowPx       = 616;
    float    sharpness      = 0.45f;
    bool     hud            = false;
    bool     fxaa           = true;
    bool     zeroCopy       = false;
    bool     affinity       = true;
    int32_t  eyeTrackMode   = 0;
    float    synthGazeX     = 0.0f;
    float    synthGazeY     = 0.0f;
    int32_t  msrtss         = 0;
    bool     alphaSs        = false;
    bool     alphaGaze      = false;
    bool     compFuse       = false;
    bool     fdm            = false;
    float    jitterSignX    = 0.0f;
    float    jitterSignY    = 0.0f;
    int32_t  jitterRingOff  = 0;
    int32_t  engineProfile  = SF_ENGINE_GENERIC;
    int32_t  sceneVrs       = 0;   // 0 = Off, 1 = 2x2 Balanced (1x1->2x1->2x2), 2 = 4x4 Perf (1x1->2x2->4x4)
};

static inline bool sfStrEq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static inline bool sfStrStartsWith(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s != *prefix) return false;
        ++s;
        ++prefix;
    }
    return true;
}

static inline bool sfTokenEq(const char* s, const char* tok) {
    if (!s || !tok) return false;
    while (*tok) {
        if (*s != *tok) return false;
        ++s;
        ++tok;
    }
    return (*s == '\0' || *s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '#' || *s == ';');
}

static inline int32_t sfParseInt(const char* s) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') ++s;
    bool neg = false;
    if (*s == '-') { neg = true; ++s; }
    else if (*s == '+') { ++s; }
    int64_t val = 0;
    while (*s >= '0' && *s <= '9') {
        val = val * 10 + (*s - '0');
        if (val > 0x7fffffffLL) break;
        ++s;
    }
    return static_cast<int32_t>(neg ? -val : val);
}

static inline float sfParseFloat(const char* s) {
    if (!s) return 0.0f;
    while (*s == ' ' || *s == '\t') ++s;
    bool neg = false;
    if (*s == '-') { neg = true; ++s; }
    else if (*s == '+') { ++s; }
    float intPart = 0.0f;
    bool any = false;
    while (*s >= '0' && *s <= '9') {
        intPart = intPart * 10.0f + static_cast<float>(*s - '0');
        ++s;
        any = true;
    }
    float fracPart = 0.0f, div = 1.0f;
    if (*s == '.') {
        ++s;
        while (*s >= '0' && *s <= '9') {
            fracPart = fracPart * 10.0f + static_cast<float>(*s - '0');
            div *= 10.0f;
            ++s;
            any = true;
        }
    }
    if (!any) return 0.0f;
    float val = intPart + fracPart / div;
    return neg ? -val : val;
}

static inline float sfNormalizeRenderScale(float s) {
    if (s < 0.35f) s = 0.35f;
    if (s > 1.00f) s = 1.00f;
    const float k5over7 = 5.0f / 7.0f;
    float d50 = __builtin_fabsf(s - 0.50f);
    float d67 = __builtin_fabsf(s - 0.67f);
    float d71 = __builtin_fabsf(s - k5over7);
    float d75 = __builtin_fabsf(s - 0.75f);
    if (d50 < 0.008f) return 0.50f;
    if (d67 < 0.008f) return 2.0f / 3.0f;
    if (d71 < 0.009f) return k5over7;
    if (d75 < 0.008f) return 0.75f;
    return s;
}

static inline SfEngineProfile sfParseEngineProfile(const char* val) {
    if (!val) return SF_ENGINE_GENERIC;
    while (*val == ' ' || *val == '\t') ++val;
    if (sfTokenEq(val, "source_dxvk9") || sfTokenEq(val, "source")) return SF_ENGINE_SOURCE_DXVK9;
    if (sfTokenEq(val, "unity") || sfTokenEq(val, "unity_xr"))      return SF_ENGINE_UNITY;
    if (sfTokenEq(val, "unreal") || sfTokenEq(val, "ue4"))          return SF_ENGINE_UNREAL;
    return SF_ENGINE_GENERIC;
}

static inline const char* sfEngineProfileLabel(int32_t prof) {
    switch (prof) {
        case SF_ENGINE_SOURCE_DXVK9: return "source_dxvk9";
        case SF_ENGINE_UNITY:        return "unity";
        case SF_ENGINE_UNREAL:       return "unreal";
        default:                     return "generic";
    }
}

static inline void sfParseDispMode(
    const char* val, bool allowOpenXrNpu, bool allowTemporalSgsr2,
    int32_t& outMode, bool& outFullEye
) {
    if (!val) return;
    while (*val == ' ' || *val == '\t') ++val;
    outFullEye = false;
    if (sfTokenEq(val, "off")) {
        outMode = SF_DISP_OFF;
    } else if (sfTokenEq(val, "passthru") || sfTokenEq(val, "passthrough")) {
        outMode = SF_DISP_PASSTHRU;
    } else if (sfTokenEq(val, "sgsr2_split")) {
        outMode = allowTemporalSgsr2 ? SF_DISP_SGSR2_SPLIT : SF_DISP_SGSR1_SPLIT;
    } else if (sfTokenEq(val, "sgsr2")) {
        outMode = allowTemporalSgsr2 ? SF_DISP_SGSR2 : SF_DISP_SGSR1;
    } else if (sfTokenEq(val, "sgsr1_split")) {
        outMode = SF_DISP_SGSR1_SPLIT;
    } else if (sfTokenEq(val, "sgsr1")) {
        outMode = SF_DISP_SGSR1;
    } else if (sfTokenEq(val, "crisp_split") || sfTokenEq(val, "vector_split")) {
        outMode = SF_DISP_CRISP_SPLIT;
    } else if (sfTokenEq(val, "crisp") || sfTokenEq(val, "vector")) {
        outMode = SF_DISP_CRISP;
    } else if (sfTokenEq(val, "fgpu_split")) {
        outMode = SF_DISP_FGPU_SPLIT;
    } else if (sfTokenEq(val, "fgpu") || sfTokenEq(val, "foveated_gpu")) {
        outMode = SF_DISP_FGPU;
    } else if (sfTokenEq(val, "bilinear")) {
        outMode = SF_DISP_BILINEAR;
    } else if (sfTokenEq(val, "nearest")) {
        outMode = SF_DISP_NEAREST;
    } else if (sfTokenEq(val, "gpu") || sfTokenEq(val, "catmull")) {
        outMode = SF_DISP_GPU;
    } else if (sfTokenEq(val, "fulleye")) {
        if (allowOpenXrNpu) {
            outFullEye = true;
            outMode = SF_DISP_NPU;
        } else {
            outMode = SF_DISP_SGSR1;
        }
    } else if (sfTokenEq(val, "split")) {
        outMode = allowOpenXrNpu ? SF_DISP_NPU_SPLIT : SF_DISP_SGSR1_SPLIT;
    } else if (sfTokenEq(val, "npu") || sfTokenEq(val, "foveated")) {
        outMode = allowOpenXrNpu ? SF_DISP_NPU : SF_DISP_SGSR1;
    }
}

static inline int32_t sfParseCompareMode(const char* val) {
    if (!val) return SF_COMPARE_NEAREST;
    while (*val == ' ' || *val == '\t') ++val;
    if (sfTokenEq(val, "fgpu"))     return SF_COMPARE_FGPU;
    if (sfTokenEq(val, "bilinear")) return SF_COMPARE_BILINEAR;
    if (sfTokenEq(val, "catmull"))  return SF_COMPARE_CATMULL;
    return SF_COMPARE_NEAREST;
}

static inline const char* sfDispModeLabel(int32_t mode, bool fullEye = false) {
    if (fullEye && mode == SF_DISP_NPU) return "fulleye";
    switch (mode) {
        case SF_DISP_NPU:         return "npu";
        case SF_DISP_NPU_SPLIT:   return "split";
        case SF_DISP_GPU:         return "gpu";
        case SF_DISP_NEAREST:     return "nearest";
        case SF_DISP_BILINEAR:    return "bilinear";
        case SF_DISP_FGPU:        return "fgpu";
        case SF_DISP_FGPU_SPLIT:  return "fgpu_split";
        case SF_DISP_SGSR1:       return "sgsr1";
        case SF_DISP_SGSR1_SPLIT: return "sgsr1_split";
        case SF_DISP_SGSR2:       return "sgsr2";
        case SF_DISP_SGSR2_SPLIT: return "sgsr2_split";
        case SF_DISP_CRISP:       return "crisp";
        case SF_DISP_CRISP_SPLIT: return "crisp_split";
        case SF_DISP_PASSTHRU:    return "passthru";
        case SF_DISP_OFF:         return "off";
        default:                  return "sgsr1";
    }
}

static inline const char* sfCompareModeLabel(int32_t cmp) {
    switch (cmp) {
        case SF_COMPARE_FGPU:     return "fgpu";
        case SF_COMPARE_BILINEAR: return "bilinear";
        case SF_COMPARE_CATMULL:  return "catmull";
        default:                  return "nearest";
    }
}

static inline void sfParseLiveIniBuffer(
    const char* buf, SfLiveConfig& cfg, bool allowOpenXrNpu, bool allowTemporalSgsr2
) {
    if (!buf) return;
    const char* p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (!*p) break;
        const char* end = p;
        while (*end && *end != '\n' && *end != '\r') ++end;
        if (*p != '#' && *p != ';' && *p != '[') {
            if (sfStrStartsWith(p, "scale=")) {
                float v = sfParseFloat(p + 6);
                if (v >= 0.35f && v <= 1.00f) {
                    cfg.renderScale = sfNormalizeRenderScale(v);
                    cfg.seenMask |= SF_SEEN_SCALE;
                }
            } else if (sfStrStartsWith(p, "render_px=")) {
                int32_t px = sfParseInt(p + 10);
                cfg.renderPx = (px >= 256 && px <= 3024) ? static_cast<uint32_t>((px / 4) * 4) : 0u;
                cfg.seenMask |= SF_SEEN_RENDER_PX;
            } else if (sfStrStartsWith(p, "mode=")) {
                sfParseDispMode(p + 5, allowOpenXrNpu, allowTemporalSgsr2, cfg.dispMode, cfg.fullEyeMode);
                cfg.seenMask |= SF_SEEN_MODE;
            } else if (sfStrStartsWith(p, "compare=")) {
                cfg.compareMode = sfParseCompareMode(p + 8);
                cfg.seenMask |= SF_SEEN_COMPARE;
            } else if (sfStrStartsWith(p, "roi=")) {
                int32_t r = (sfParseInt(p + 4) / 4) * 4;
                if (r >= 128 && r <= 1536) {
                    cfg.roiLowPx = r;
                    cfg.seenMask |= SF_SEEN_ROI;
                }
            } else if (sfStrStartsWith(p, "sharpness=")) {
                float sh = sfParseFloat(p + 10);
                if (sh >= 0.0f && sh <= 1.5f) {
                    cfg.sharpness = sh;
                    cfg.seenMask |= SF_SEEN_SHARPNESS;
                }
            } else if (sfStrStartsWith(p, "hud=")) {
                cfg.hud = (sfParseInt(p + 4) != 0);
                cfg.seenMask |= SF_SEEN_HUD;
            } else if (sfStrStartsWith(p, "fxaa=")) {
                cfg.fxaa = (sfParseInt(p + 5) != 0);
                cfg.seenMask |= SF_SEEN_FXAA;
            } else if (sfStrStartsWith(p, "zerocopy=")) {
                cfg.zeroCopy = (sfParseInt(p + 9) != 0);
                cfg.seenMask |= SF_SEEN_ZEROCOPY;
            } else if (sfStrStartsWith(p, "affinity=")) {
                cfg.affinity = (sfParseInt(p + 9) != 0);
                cfg.seenMask |= SF_SEEN_AFFINITY;
            } else if (sfStrStartsWith(p, "eyetrack=")) {
                int32_t et = sfParseInt(p + 9);
                cfg.eyeTrackMode = (et < 0) ? 0 : ((et > 2) ? 2 : et);
                cfg.seenMask |= SF_SEEN_EYETRACK;
            } else if (sfStrStartsWith(p, "gaze_x=")) {
                float gx = sfParseFloat(p + 7);
                if (gx >= -1.0f && gx <= 1.0f) {
                    cfg.synthGazeX = gx;
                    cfg.seenMask |= SF_SEEN_GAZE_X;
                }
            } else if (sfStrStartsWith(p, "gaze_y=")) {
                float gy = sfParseFloat(p + 7);
                if (gy >= -1.0f && gy <= 1.0f) {
                    cfg.synthGazeY = gy;
                    cfg.seenMask |= SF_SEEN_GAZE_Y;
                }
            } else if (sfStrStartsWith(p, "msrtss=")) {
                int32_t m = sfParseInt(p + 7);
                cfg.msrtss = (m >= 4) ? 4 : ((m >= 2) ? 2 : 0);
                cfg.seenMask |= SF_SEEN_MSRTSS;
            } else if (sfStrStartsWith(p, "alphass=")) {
                cfg.alphaSs = (sfParseInt(p + 8) != 0);
                cfg.seenMask |= SF_SEEN_ALPHASS;
            } else if (sfStrStartsWith(p, "alphagaze=")) {
                cfg.alphaGaze = (sfParseInt(p + 10) != 0);
                cfg.seenMask |= SF_SEEN_ALPHAGAZE;
            } else if (sfStrStartsWith(p, "compfuse=")) {
                cfg.compFuse = (sfParseInt(p + 9) != 0);
                cfg.seenMask |= SF_SEEN_COMPFUSE;
            } else if (sfStrStartsWith(p, "fdm=")) {
                cfg.fdm = (sfParseInt(p + 4) != 0);
                cfg.seenMask |= SF_SEEN_FDM;
            } else if (sfStrStartsWith(p, "jitter_sx=")) {
                cfg.jitterSignX = static_cast<float>(sfParseInt(p + 10));
                cfg.seenMask |= SF_SEEN_JITTER_SX;
            } else if (sfStrStartsWith(p, "jitter_sy=")) {
                cfg.jitterSignY = static_cast<float>(sfParseInt(p + 10));
                cfg.seenMask |= SF_SEEN_JITTER_SY;
            } else if (sfStrStartsWith(p, "jitter_ring_off=")) {
                cfg.jitterRingOff = sfParseInt(p + 16);
                cfg.seenMask |= SF_SEEN_JITTER_OFF;
            } else if (sfStrStartsWith(p, "engine=")) {
                cfg.engineProfile = sfParseEngineProfile(p + 7);
                cfg.seenMask |= SF_SEEN_ENGINE;
            } else if (sfStrStartsWith(p, "scenevrs=")) {
                int32_t sv = sfParseInt(p + 9);
                cfg.sceneVrs = (sv >= 2) ? 2 : ((sv >= 1) ? 1 : 0);
                cfg.seenMask |= SF_SEEN_SCENEVRS;
            }
        }
        p = (*end) ? (end + 1) : end;
    }
}
