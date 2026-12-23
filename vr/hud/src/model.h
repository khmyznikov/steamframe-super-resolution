// Core HUD model: live hot-reload config, presets, Steam library discovery, per-AppID profiles,
// Launch Options builder, OpenXR layer staging and telemetry readers. The live ini format is byte-compatible
// with scripts/sf_vr_lepton.py; toolkit_profiles.json / Launch Options keep the earlier toolkit's format so
// existing headset state keeps working.
#pragma once

#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/compositor_lease.h"
#include "core/config_schema.h"
#include "core/gaze_filter.h"
#include "json.h"
#include "source_boost.h"

namespace sfhud {

inline constexpr const char* kModes[] = {"sgsr1", "crisp", "sgsr2", "fgpu", "passthru", "off",
                                         "sgsr1_split", "crisp_split", "sgsr2_split", "fgpu_split",
                                         "gpu", "bilinear", "nearest", "npu", "split"};
inline constexpr const char* kCompares[] = {"fgpu", "bilinear", "catmull", "nearest"};
inline constexpr int kRenderPxOptions[] = {1440, 1536, 1728, 1920, 2016, 2160};
inline constexpr int kTargetPxOptions[] = {2160, 2496, 2880, 3024, 3408};
inline constexpr int kHzOptions[] = {72, 80, 90, 120};
inline constexpr uint32_t kSkipRuntimeAppIds[] = {228980, 250820, 3029110, 4185400, 4628740};
inline constexpr const char* kLayerSoName = "libXrApiLayer_SF_vr_upscale.so";
inline constexpr const char* kOpenVrShimSoName = "libsf_vr_openvr_upscale.so";
inline constexpr const char* kVkMsrtssSoName = "libVkLayer_SF_vr_msrtss.so";
inline constexpr const char* kVkCompositorSoName = "libVkLayer_SF_vr_compositor.so";
inline constexpr const char* kLayerManifestName = "XrApiLayer_SF_vr_upscale.json";
inline constexpr const char* kEnableMarker = "SF_VR_ENABLE_OPENXR=1";

bool isValidMode(const std::string& m);
bool isValidCompare(const std::string& c);
bool modeIsSplit(const std::string& m);

struct LiveConfig {
    std::string mode = "sgsr1";
    std::string compare = "fgpu";
    int roi = 684;
    int hud = 0;
    double scale = 5.0 / 7.0;
    int renderPx = 1920;
    double sharpness = 0.45;
    std::vector<std::pair<std::string, std::string>> extra;

    void setExtra(const std::string& k, const std::string& v) {
        for (auto& kv : extra) {
            if (kv.first == k) {
                kv.second = v;
                return;
            }
        }
        extra.emplace_back(k, v);
    }

    int getExtraInt(const std::string& k, int defVal = 0) const {
        for (const auto& kv : extra) {
            if (kv.first == k) return std::atoi(kv.second.c_str());
        }
        return defVal;
    }

    std::string getExtraStr(const std::string& k, const std::string& defVal = "") const {
        for (const auto& kv : extra) {
            if (kv.first == k) return kv.second;
        }
        return defVal;
    }

    bool operator==(const LiveConfig& o) const {
        return mode == o.mode && compare == o.compare && roi == o.roi && hud == o.hud && renderPx == o.renderPx &&
               std::fabs(scale - o.scale) < 1e-4 && std::fabs(sharpness - o.sharpness) < 1e-3 && extra == o.extra;
    }
};

// Same validation ranges as scripts/sf_vr_lepton.py::write_live_config.
bool validateLiveConfig(const LiveConfig& c, std::string* err);
std::string formatLiveIni(const LiveConfig& c);
LiveConfig parseLiveIni(const std::string& text, const LiveConfig& defaults = LiveConfig());
int clampRoi(int roi);
double clampSharpness(double sh);

struct Preset {
    const char* id;
    const char* title;
    const char* caption;  // short tile caption, e.g. "120 Hz"
    const char* name;     // tile name without the refresh rate
    const char* detail;
    const char* mode;
    const char* compare;
    int roi;
    double sharpness;
    int hud;
    int renderPx;
    int targetPx;
    int hz;
};
inline constexpr Preset kPresets[] = {
    {"120hz_optical", "120 Hz Optical 1:1", "120 Hz", "Optical 1:1", "1920 \xE2\x86\x92 3024 \xC2\xB7 SGSR1", "sgsr1", "fgpu", 684, 0.45, 0, 1920, 3024, 120},
    {"90hz_battery", "90 Hz Battery Saver", "90 Hz", "Battery Saver", "1920 \xE2\x86\x92 3024 \xC2\xB7 SGSR1", "sgsr1", "fgpu", 684, 0.45, 0, 1920, 3024, 90},
    {"90hz_heavy_vk", "90 Hz Heavy Vulkan / UE4", "90 Hz", "Heavy Vulkan / UE4", "1728 \xE2\x86\x92 3024 \xC2\xB7 ROI 616", "sgsr1", "bilinear", 616, 0.45, 0, 1728, 3024, 90},
    {"90hz_clarity_3408", "90 Hz Max Clarity 3408", "90 Hz", "Max Clarity 3408", "1920 \xE2\x86\x92 3408 \xC2\xB7 SGSR1", "sgsr1", "fgpu", 684, 0.45, 0, 1920, 3408, 90},
};
inline constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));
LiveConfig presetLiveConfig(const Preset& p, const LiveConfig& base);

struct HudPaths {
    std::string steamRoot = "/home/steamos/.local/share/Steam";
    std::string sharedContainer;  // empty -> defaults to sharedHost() (matches Lepton liblepton/mounting.sh STEAMVR_LOGPATH)
    std::string sysfsRoot;  // prefix prepended to /sys/... paths (tests use a fake tree)
    std::string layerBuildDir = "/home/steamos/sf-vr-upscale/build";
    std::string hostOpenxrDir;     // default ~/.local/share/openxr/1/api_layers/implicit.d
    std::string hostVulkanDir;     // default ~/.local/share/vulkan/implicit_layer.d
    std::string sharedHostOverride;  // default <steamRoot>/logs/sf-vr-openxr

    std::string sharedHost() const;
    std::string liveHost(uint32_t appid) const;     // live_<appid>.ini, or live.ini when appid == 0
    std::string liveContainer(uint32_t appid) const;
    std::string telemetryHost(uint32_t appid) const;  // telemetry_<appid>.json, or telemetry.json
    std::string telemetryContainer(uint32_t appid) const;
    std::string profilesJson() const;
    std::string compositorLeaseHost() const;
    std::string gazeBrokerHost() const;
    std::string gazeBrokerContainer() const;
    std::string sockHost() const;
    std::string sockContainer() const;
    std::string openvrShimHost() const;
    std::string vkMsrtssSoHost() const;
    std::string vkCompositorSoHost() const;
    std::string hostImplicitManifest() const;
    std::string hostVulkanImplicitManifest() const;
    std::string hostVulkanCompositorManifest() const;
    std::vector<std::string> steamvrSettingsCandidates() const;
};

// Writes live_<appid>.ini (without clobbering global live.ini or other apps), or live.ini when appid == 0.
bool writeLiveConfigs(const HudPaths& paths, uint32_t appid, const LiveConfig& c, std::string* err);
LiveConfig readLiveConfig(const HudPaths& paths, uint32_t appid, bool* fromAppFile = nullptr);

// Fail-closed active-scene lease & optional cross-process gaze broker writers.
bool writeCompositorLease(const HudPaths& paths, uint32_t activeAppId, uint32_t scenePid,
                          bool compFuse, bool isPassthru, bool fxaa, bool hud, double sharpness,
                          uint64_t ttlNs = kSfCompositorLeaseDefaultTtlNs,
                          uint8_t compAlgo = SF_COMP_ALGO_CALM);
bool revokeCompositorLease(const HudPaths& paths);
bool writeGazeBrokerPacket(const HudPaths& paths, uint64_t seq, bool hwValid,
                           const float leftNdc[2], const float rightNdc[2]);

enum class GameRuntime { LeptonAndroid, HostProton, OpenVrLegacy };
const char* runtimeLabel(GameRuntime r);
SfEngineProfile detectEngineProfile(uint32_t appid, const std::string& installDir);

struct GameInfo {
    uint32_t appid = 0;
    std::string name;
    std::string installDir;
    GameRuntime runtime = GameRuntime::HostProton;
    SfEngineProfile engineProfile = SF_ENGINE_GENERIC;
    bool enabled = false;
    bool launchOptionsKnown = false;  // true when read live from Steam (CEF), false when from profiles DB
    std::string launchOptions;
    int targetPx = 3024;
    int hz = 90;
    bool cpuAffinity = true;       // dedicate Prime/A720 cores to main/render/DXVK threads
    bool fdm = false;              // Lepton OpenXR: keep Valve eye-tracked FDM injection layer active
    bool supportsBoostCfg = false; // Source VR mod cfg directory present (e.g. hlvr/cfg)
    bool gameBoost = false;        // sf_vr_boost.cfg enabled (boostPreset != Off)
    GameBoostPreset boostPreset = GameBoostPreset::Off;
    bool supported() const { return true; }
};

struct AcfInfo {
    uint32_t appid = 0;
    std::string name;
    std::string installDir;
};
bool parseAcf(const std::string& text, AcfInfo& out);
std::vector<std::string> parseLibraryFolders(const std::string& vdfText);
std::vector<std::string> steamLibraryRoots(const std::string& steamRoot);
GameRuntime detectRuntime(const std::string& installPath);

// Reads per-app resolutionOverride / preferredRefreshRate from steamvr.vrsettings on disk.
void readDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, int& targetPx, int& hz,
                          bool* outHadRes = nullptr, bool* outHadHz = nullptr);

class ProfilesDb {
public:
    explicit ProfilesDb(std::string path) : path_(std::move(path)) {}
    void load();
    bool save(std::string* err = nullptr) const;
    std::string lastKnownLaunchOptions(uint32_t appid) const;
    bool hasOrig(uint32_t appid) const;
    std::string origLaunchOptions(uint32_t appid) const;
    void recordEnabled(uint32_t appid, const std::string& currentOptions, const std::string& newOptions);
    std::string recordDisabled(uint32_t appid);  // returns the restored launch options
    bool hasStockVideo(uint32_t appid) const;
    void recordStockVideo(uint32_t appid, bool hadRes, int origRes, bool hadHz, int origHz);
    bool getStockVideo(uint32_t appid, bool& hadRes, int& origRes, bool& hadHz, int& origHz) const;
    void clearStockVideo(uint32_t appid);
    bool hasCpuAffinity(uint32_t appid) const;
    bool cpuAffinity(uint32_t appid, bool defaultVal = true) const;
    void setCpuAffinity(uint32_t appid, bool on);
    bool fdm(uint32_t appid, bool defaultVal = false) const;
    void setFdm(uint32_t appid, bool on);
    bool hasGameBoost(uint32_t appid) const;
    bool gameBoost(uint32_t appid, bool defaultVal = false) const;
    void setGameBoost(uint32_t appid, bool on);
    GameBoostPreset gameBoostPreset(uint32_t appid, GameBoostPreset defaultVal = GameBoostPreset::Off) const;
    void setGameBoostPreset(uint32_t appid, GameBoostPreset preset);
    const Json& json() const { return db_; }

private:
    Json& rec(uint32_t appid);
    std::string path_;
    Json db_ = Json::object();
};

std::vector<GameInfo> discoverGames(const HudPaths& paths, const ProfilesDb& db);

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime);
std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime, bool cpuAffinity, bool gameBoost);
std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime, bool cpuAffinity, bool gameBoost,
                               bool enableVkOpt, SfEngineProfile engineProfile, bool enableFdm = false);
bool launchOptionsEnabled(const std::string& opts);
bool verifyAppStockState(const HudPaths& paths, uint32_t appid, std::string& report);

// Per-thread Snapdragon 8 Gen 3 CPU affinity planner & applier (Main -> CPU 7 Prime, Render & dxvk-cs -> free
// 3.15 GHz A720 cores avoiding softapmanager, helpers -> CPU 5-6; or 0-7 when disabled).
std::map<uint32_t, std::vector<int>> computeThreadAffinityPlan(uint32_t pid, bool enable,
                                                               const std::string& procRoot = "/proc");
bool applyProcessThreadAffinity(uint32_t pid, bool enable, const std::string& procRoot = "/proc",
                                std::string* summary = nullptr);

struct StageResult {
    bool androidBionic = false;
    bool hostGlibc = false;
    bool openvrShim = false;
    bool vulkanLayer = false;
    bool compositorLayer = false;
    std::string error;
};
// Stages the Lepton Bionic + host glibc implicit OpenXR layers from the layer build dir.
StageResult ensureLayersStaged(const HudPaths& paths);

struct LayerTelemetry {
    bool valid = false;
    double ageSec = 1e9;
    std::string source;
    std::string mode, compare;
    int roi = 0;
    double sharpness = 0.0;
    bool hud = false, npu = false, glesDirect = false, vkDirect = false;
    double renderScale = 0.0;
    uint32_t appW = 0, appH = 0, outW = 0, outH = 0;
    double fps = 0.0;
    double frames = 0.0;
    double lastEndframeMs = 0.0;
    double lastCdspMs = 0.0;
};
bool parseLayerTelemetry(const std::string& text, LayerTelemetry& out);
// Prefers telemetry_<appid>.json, falling back to the newest telemetry*.json.
LayerTelemetry readLayerTelemetry(const HudPaths& paths, uint32_t appid);
// "Direct GLES 3.2", "Direct Vulkan", "Hexagon NPU", "Layer GPU" or "Stock" (layer inactive/stale).
std::string backendLabel(const LayerTelemetry& t, double staleSec = 5.0);

struct HwTelemetry {
    double totalW = NAN, gpuW = NAN, cpuW = NAN, npuW = NAN, memW = NAN;
    double gpuMhz = NAN, gpuTempC = NAN, fanRpm = NAN;
};
HwTelemetry readHwTelemetry(const std::string& sysfsRoot);

struct CompositorSample {
    bool valid = false;
    double tMs = 0.0;
    uint32_t pid = 0;
    uint32_t presents = 0, dropped = 0, reprojected = 0, submits = 0;
    float gpuMs = 0.0f;
};
struct CompositorRates {
    bool valid = false;
    double appFps = 0.0, reprojFps = 0.0, droppedPerSec = 0.0;
    uint32_t droppedTotal = 0;
    double gpuMs = 0.0;
};
CompositorRates computeRates(const CompositorSample& prev, const CompositorSample& cur);

uint32_t appIdFromAppKey(const std::string& key);  // "steam.app.885000" -> 885000

}  // namespace sfhud
