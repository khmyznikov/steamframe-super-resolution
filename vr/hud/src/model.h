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
#include "core/flat_config.h"
#include "core/gaze_filter.h"
#include "core/version.h"
#include "beatsaber_settings.h"
#include "json.h"
#include "source_boost.h"

namespace sfhud {

const char* buildVersion();
bool isReleaseBuild();

inline constexpr const char* kModes[] = {"sgsr1", "crisp", "sgsr2", "fgpu", "passthru", "off",
                                         "sgsr1_split", "crisp_split", "sgsr2_split", "fgpu_split",
                                         "gpu", "bilinear", "nearest", "npu", "split"};
inline constexpr const char* kCompares[] = {"fgpu", "bilinear", "catmull", "nearest"};
inline constexpr int kRenderPxOptions[] = {1440, 1536, 1600, 1728, 1920, 2160, 2496, 2880};
inline constexpr int kTargetPxOptions[] = {2160, 2496, 2880, 3024, 3408};
inline constexpr int kHzOptions[] = {72, 80, 90, 120, 144};
inline constexpr uint32_t kSkipRuntimeAppIds[] = {228980, 250820, 1070560, 1391110, 1628350, 3029110, 4185400, 4427310, 4628740};
inline constexpr const char* kLayerSoName = "libXrApiLayer_SF_vr_upscale.so";
inline constexpr const char* kOpenVrShimSoName = "libsf_vr_openvr_upscale.so";
inline constexpr const char* kVkMsrtssSoName = "libVkLayer_SF_vr_msrtss.so";
inline constexpr const char* kVkCompositorSoName = "libVkLayer_SF_vr_compositor.so";
inline constexpr const char* kVkFlatVrsSoName = "libVkLayer_SF_vr_flat_vrs.so";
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
LiveConfig defaultGlobalLiveConfig();
bool validateLiveConfig(const LiveConfig& c, std::string* err);
std::string formatLiveIni(const LiveConfig& c);
LiveConfig parseLiveIni(const std::string& text, const LiveConfig& defaults = LiveConfig());
int clampRoi(int roi);
double clampSharpness(double sh);

struct Preset {
    uint32_t appid;       // Steam AppID this curated preset was hardware-validated on
    const char* id;
    const char* title;
    const char* caption;  // short tile caption, e.g. "120 Hz · PERF"
    const char* name;     // tile name, e.g. "Performance"
    const char* detail;
    const char* mode;
    const char* compare;
    int roi;
    double sharpness;
    int hud;
    int renderPx;
    int targetPx;
    int hz;
    int eyetrack;         // -1 = leave untouched, 0 = off, 1 = on
    int fxaa;             // -1 = leave untouched, 0 = off, 1 = on
    int compfuse;         // -1 = leave untouched, 0 = off, 1 = on
    const char* compalgo; // "" = leave untouched, or "crisp" / "calm"
    int fdm;              // -1 = leave untouched, 0 = off, 1 = on (Lepton hardware Adreno FDM)
    int zerocopy;         // -1 = leave untouched, 0 = off, 1 = on (OpenVR zero-copy)
    int alphass;          // -1 = leave untouched, 0 = off, 1 = on (Source AlphaSS)
    int alphagaze;        // -1 = leave untouched, 0 = off, 1 = on
    int affinity;         // -1 = leave untouched, 0 = off, 1 = on
    int scenevrs;         // -1 = leave untouched, 0 = Off, 1 = 2x2 Bal, 2 = 4x4 Perf
    int msaa;             // -1 = leave untouched, 1 = Off, 2 = 2x MSAA, 4 = 4x MSAA (managed game settings)
    bool hasBoostPreset;
    GameBoostPreset boostPreset;
};

// Hardware-validated per-title curated presets (no global dummy presets).
inline constexpr Preset kCuratedPresets[] = {
    // Half-Life 2: VR Mod (658920)
    {658920u, "hl2vr_perf", "HL2VR 90 Hz Performance", "90 Hz \xC2\xB7 PERF", "Performance",
     "1536 \xE2\x86\x92 2880 \xC2\xB7 SGSR 1 + Cfg Perf", "sgsr1", "fgpu", 448, 0.55, 0, 1536, 2880, 90,
     1, 1, 0, "calm", -1, 1, 1, 1, 1, -1, -1, true, GameBoostPreset::Perf},
    {658920u, "hl2vr_bal", "HL2VR 80 Hz Balanced", "80 Hz \xC2\xB7 BAL", "Balanced",
     "1600 \xE2\x86\x92 2880 \xC2\xB7 SGSR 2 + Cfg Bal", "sgsr2", "fgpu", 400, 1.50, 0, 1600, 2880, 80,
     1, 1, 1, "calm", -1, 1, 1, 1, 1, -1, -1, true, GameBoostPreset::Balanced},
    {658920u, "hl2vr_qual", "HL2VR 72 Hz Quality", "72 Hz \xC2\xB7 QUAL", "Quality",
     "1728 \xE2\x86\x92 2880 \xC2\xB7 SGSR 2 + Cfg Qual", "sgsr2", "fgpu", 448, 1.50, 0, 1728, 2880, 72,
     1, 1, 1, "calm", -1, 1, 1, 1, 1, -1, -1, true, GameBoostPreset::Quality},

    // Pistol Whip (1079800)
    {1079800u, "pw_perf", "Pistol Whip 120 Hz Performance", "120 Hz \xC2\xB7 PERF", "Performance",
     "1728 \xC2\xB7 1-Pass Crisp + FDM", "passthru", "catmull", 512, 1.00, 0, 1728, 2880, 120,
     1, 0, 1, "crisp", 1, -1, -1, -1, -1, -1, -1, false, GameBoostPreset::Off},
    {1079800u, "pw_bal", "Pistol Whip 90 Hz Balanced", "90 Hz \xC2\xB7 BAL", "Balanced",
     "1728 \xE2\x86\x92 3024 \xC2\xB7 In-Layer Crisp", "crisp", "catmull", 512, 1.00, 0, 1728, 3024, 90,
     1, 0, 0, "crisp", 0, -1, -1, -1, -1, -1, -1, false, GameBoostPreset::Off},

    // Synth Riders (885000)
    {885000u, "sr_bal", "Synth Riders 120 Hz Balanced", "120 Hz \xC2\xB7 BAL", "Balanced",
     "1920 \xE2\x86\x92 3024 \xC2\xB7 In-Layer Crisp", "crisp", "bilinear", 384, 0.45, 0, 1920, 3024, 120,
     1, 0, 0, "crisp", 0, -1, -1, -1, -1, -1, -1, false, GameBoostPreset::Off},

    // Tetris Effect: Connected (1003590) — 3D VR mode
    {1003590u, "tetris_vr_bal", "Tetris Effect 80 Hz Balanced", "80 Hz \xC2\xB7 BAL", "Balanced",
     "1440 \xE2\x86\x92 2880 \xC2\xB7 SGSR 1 + 4x4 VRS", "sgsr1", "fgpu", 384, 0.45, 0, 1440, 2880, 80,
     1, 1, 0, "calm", -1, 1, -1, -1, 1, 2, -1, false, GameBoostPreset::Off},

    // Beat Saber (620980)
    {620980u, "bs_perf", "Beat Saber 144 Hz Performance", "144 Hz \xC2\xB7 PERF", "Performance",
     "1728 \xC2\xB7 1-Pass Crisp + 4x4 VRS", "passthru", "fgpu", 600, 0.45, 0, 1728, 3024, 144,
     1, 1, 1, "crisp", -1, 1, -1, -1, 1, 2, 1, true, GameBoostPreset::Perf},
    {620980u, "bs_bal", "Beat Saber 120 Hz Balanced", "120 Hz \xC2\xB7 BAL", "Balanced",
     "2160 \xC2\xB7 1-Pass Crisp + 4x4 VRS", "passthru", "fgpu", 600, 0.45, 0, 2160, 3024, 120,
     1, 1, 1, "crisp", -1, 1, -1, -1, 1, 2, 1, true, GameBoostPreset::Perf},
    {620980u, "bs_qual", "Beat Saber 90 Hz Quality", "90 Hz \xC2\xB7 QUAL", "Quality",
     "2160 \xE2\x86\x92 3024 \xC2\xB7 Crisp + 2x MSAA", "crisp", "fgpu", 600, 0.45, 0, 2160, 3024, 90,
     1, 1, 0, "crisp", -1, 1, -1, -1, 1, 2, 2, true, GameBoostPreset::Quality},
};
inline constexpr int kCuratedPresetCount = static_cast<int>(sizeof(kCuratedPresets) / sizeof(kCuratedPresets[0]));
std::vector<const Preset*> curatedPresetsForApp(uint32_t appid);
LiveConfig presetLiveConfig(const Preset& p, const LiveConfig& base);

struct FlatPreset {
    uint32_t appid;       // Steam AppID this curated flat/Theater preset was hardware-validated on
    const char* id;
    const char* title;
    const char* caption;  // short tile caption, e.g. "90 FPS · BAL"
    const char* name;     // tile name, e.g. "Balanced"
    const char* detail;
    const char* flatRes;  // "Default" (720p), "1920x1080", or "2560x1440"
    SfFlatMode mode;      // SF_FLAT_MODE_THEATER_VRS, SF_FLAT_MODE_FIXED, or SF_FLAT_MODE_OBSERVE
    bool eyetrack;
    float foveaDeg;
    float midDeg;
    uint8_t maxFragment;  // 2 = Balanced (2x2), 4 = Perf (4x4)
    uint32_t fpsLimit;    // 0 = Off, or 30..120
    uint8_t upscale;      // SF_THEATER_UPSCALE_STOCK / CALM (SGSR 1) / CRISP
    uint8_t sharpTier;    // 0 = Soft, 1 = Med, 2 = High
    bool upscaleFxaa;     // Ridge FXAA inside Calm SGSR 1
    int affinity;         // -1 = leave untouched, 0 = off, 1 = on
};

// Hardware-validated per-title curated presets for Flat / SteamVR Theater mode.
inline constexpr FlatPreset kCuratedFlatPresets[] = {
    // Tetris Effect: Connected (1003590) — Flat / SteamVR Theater mode
    {1003590u, "tetris_flat_bal", "Tetris Effect 90 FPS Balanced", "90 FPS \xC2\xB7 BAL", "Balanced",
     "720p \xC2\xB7 SGSR 1 + 2x2 VRS @ 90 FPS", "Default", SF_FLAT_MODE_THEATER_VRS, true, 13.0f, 24.0f,
     2u, 90u, SF_THEATER_UPSCALE_CALM, 1u, true, -1},
};
inline constexpr int kCuratedFlatPresetCount =
    static_cast<int>(sizeof(kCuratedFlatPresets) / sizeof(kCuratedFlatPresets[0]));
std::vector<const FlatPreset*> curatedFlatPresetsForApp(uint32_t appid);
SfFlatConfig flatPresetLiveConfig(const FlatPreset& p, const SfFlatConfig& base);

struct HudPaths {
    std::string steamRoot = "/home/steamos/.local/share/Steam";
    std::string sharedContainer;  // empty -> defaults to sharedHost() (matches Lepton liblepton/mounting.sh STEAMVR_LOGPATH)
    std::string sysfsRoot;  // prefix prepended to /sys/... paths (tests use a fake tree)
    std::string layerBuildDir = "/home/steamos/sf-vr-upscale/build";
    std::string hostOpenxrDir;     // default ~/.local/share/openxr/1/api_layers/implicit.d
    std::string hostVulkanDir;     // default ~/.local/share/vulkan/implicit_layer.d
    std::string sharedHostOverride;  // default <steamRoot>/logs/sf-vr-openxr
    std::string installPrefix;       // default ~/.local/share/sf-vr-hud
    std::string downloadsDir;        // default XDG_DOWNLOAD_DIR or ~/Downloads
    std::string bugReportStagingOverride;  // optional per-PID staging dir for CLI --bugreport

    std::string installPrefixHost() const;
    std::string downloadsDirHost() const;
    std::string bugReportStagingDir() const;
    std::string bugReportSessionJson() const;
    std::string sharedHost() const;
    std::string liveHost(uint32_t appid) const;     // live_<appid>.ini, or live.ini when appid == 0
    std::string liveContainer(uint32_t appid) const;
    std::string telemetryHost(uint32_t appid) const;  // telemetry_<appid>.json, or telemetry.json
    std::string telemetryContainer(uint32_t appid) const;
    std::string profilesJson() const;
    std::string compositorLeaseHost() const;
    std::string theaterCompositorLeaseHost() const;
    std::string gazeBrokerHost() const;
    std::string gazeBrokerContainer() const;
    std::string sockHost() const;
    std::string sockContainer() const;
    std::string openvrShimHost() const;
    std::string vkMsrtssSoHost() const;
    std::string vkCompositorSoHost() const;
    std::string vkFlatVrsSoHost() const;
    std::string flatAppDirHost(uint32_t appid) const;
    std::string flatLiveHost(uint32_t appid) const;
    std::string hostImplicitManifest() const;
    std::string hostVulkanImplicitManifest() const;
    std::string hostVulkanCompositorManifest() const;
    std::string hostVulkanFlatManifest() const;
    std::string hostVulkanSceneVrsManifest() const;
    std::vector<std::string> steamvrSettingsCandidates() const;
};

// Writes live_<appid>.ini (without clobbering global live.ini or other apps), or live.ini when appid == 0.
bool writeLiveConfigs(const HudPaths& paths, uint32_t appid, const LiveConfig& c, std::string* err);
LiveConfig readLiveConfig(const HudPaths& paths, uint32_t appid, bool* fromAppFile = nullptr);

struct TrustedGazeObservation {
    bool     valid               = false;
    bool     independentRaw      = false; // true when sourced from Usercal-inverted /dev/shm/eye-server.mmap
    bool     forceNeutral        = false; // true when authority invalidates gaze (do not fall back to Valve runtime)
    bool     isHeld              = false; // true when returning a short blink / solve-step held observation
    bool     eyeValid[2]         = {false, false}; // measured per-eye validity mask (`validWeight >= 0.55`)
    uint64_t sampleMonoNs        = 0ULL;  // sensor exposure CLOCK_MONOTONIC timestamp in ns (0 = stamp at publish)
    uint32_t sensorSeq           = 0u;    // monotonic sensor sequence from `/dev/shm/eye-server.mmap`
    uint32_t calibEpoch          = 1u;
    uint32_t baselineGen         = 0u;
    uint32_t usercalSolves       = 0u;
    uint8_t  confidencePct       = 0u;
    float    protectionMarginDeg = 1.0f;
    float    valveDiscrepancyDeg = 0.0f;
    float    usercalClickRmsDeg  = 0.0f;
    float    usercalRotL[3]      = {0.0f, 0.0f, 0.0f};
    float    usercalRotR[3]      = {0.0f, 0.0f, 0.0f};
    float    cleanRotL[3]        = {0.0f, 0.0f, 0.0f};
    float    cleanRotR[3]        = {0.0f, 0.0f, 0.0f};
    float    cleanGain[2]        = {1.0f, 1.0f};
    float    leftNdc[2]          = {0.0f, 0.0f};
    float    rightNdc[2]         = {0.0f, 0.0f};
    float    headDir[2][3]       = {{0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, -1.0f}};
    float    headOrig[2][3]      = {{-0.0313f, 0.0f, 0.0f}, {0.0313f, 0.0f, 0.0f}};
};

// Fail-closed active-scene lease & cross-process trusted gaze broker writers.
bool writeCompositorLease(const HudPaths& paths, uint32_t activeAppId, uint32_t scenePid,
                          bool compFuse, bool isPassthru, bool fxaa, bool hud, double sharpness,
                          uint64_t ttlNs = kSfCompositorLeaseDefaultTtlNs,
                          uint8_t compAlgo = SF_COMP_ALGO_CALM);
bool revokeCompositorLease(const HudPaths& paths);
bool writeTheaterCompositorLease(const HudPaths& paths, uint32_t activeAppId, uint32_t gamePid,
                                 uint64_t sessionNonce, uint16_t expectedTexW, uint16_t expectedTexH,
                                 uint8_t upscaleMode, uint8_t sharpTier, bool overlayVisible,
                                 bool fxaa, bool hud, uint64_t ttlNs = kSfCompositorLeaseDefaultTtlNs);
bool revokeTheaterCompositorLease(const HudPaths& paths);
bool writeGazeBrokerPacket(const HudPaths& paths, uint64_t seq, bool hwValid,
                           const float leftNdc[2], const float rightNdc[2]);
bool writeTrustedGazeBrokerPacket(const HudPaths& paths, uint64_t seq, const TrustedGazeObservation& obs);

enum class GameRuntime { LeptonAndroid, HostProton, OpenVrLegacy, FlatTheater };
const char* runtimeLabel(GameRuntime r);

inline constexpr bool usesFlatTheaterBroker(GameRuntime r) { return r == GameRuntime::FlatTheater; }
inline constexpr bool usesOpenXrGazeBroker(GameRuntime r) {
    return r == GameRuntime::LeptonAndroid || r == GameRuntime::HostProton || r == GameRuntime::OpenVrLegacy;
}
inline constexpr bool usesVrVideoOverrides(GameRuntime r) { return r != GameRuntime::FlatTheater; }
inline constexpr bool usesCompositorLease(GameRuntime r) { return r != GameRuntime::FlatTheater; }

SfEngineProfile detectEngineProfile(uint32_t appid, const std::string& installDir);

struct GameInfo {
    uint32_t appid = 0;
    std::string name;
    std::string installDir;
    GameRuntime runtime = GameRuntime::HostProton;
    GameRuntime nativeVrRuntime = GameRuntime::HostProton;  // preserved VR runtime for hybrid VR+Flat titles
    bool supportsHybridFlat = false;  // true when Steam defines both VR and Flat desktop launch options
    bool dualXrAndOvr = false;     // true when install tree ships both openxr_loader and openvr_api
    SfEngineProfile engineProfile = SF_ENGINE_GENERIC;
    bool enabled = false;
    bool launchOptionsKnown = false;  // true when read live from Steam (CEF), false when from profiles DB
    std::string launchOptions;
    int targetPx = 3024;
    int hz = 90;
    bool hasResOverride = false;   // true when steam.app.<appid> explicitly sets resolutionOverride
    std::string flatRes = "1920x1080"; // Steam Gamescope PerAppId resolution ("Default" = 720p, "1920x1080", "2560x1440")
    uint64_t lastPlayed = 0;       // Unix epoch seconds from Steam .acf / localconfig.vdf / CEF / HUD launches
    bool favorite = false;         // Pinned to the top Favorites sublist in library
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
    uint64_t lastPlayed = 0;
};
bool parseAcf(const std::string& text, AcfInfo& out);
bool libraryGameLess(const GameInfo& a, const GameInfo& b);
void sortLibraryGames(std::vector<GameInfo>& games);
bool isSteamRuntimeToolName(const std::string& name);
std::vector<std::string> parseLibraryFolders(const std::string& vdfText);
std::vector<std::string> steamLibraryRoots(const std::string& steamRoot);
GameRuntime detectRuntime(const std::string& installPath, bool* outDualXrAndOvr = nullptr);

// Disassembled from Steam Frame vrcompositor (GetAppSharpeningEnabled @ 0x2a89d0..0x2a8b44):
//   global steamvr.sharpening defaults to true; per-app steam.app.<appid> sharpeningOverride:
//     1 = Force ON  (ensures DrawSceneFoveated runs so 1-Pass Fuse replaces it)
//     2 = Force OFF (disables Valve's built-in SGSR so 2-pass In-Layer SRL never double-sharpens)
inline constexpr int kValveSharpeningForceOn  = 1;
inline constexpr int kValveSharpeningForceOff = 2;

// Reads per-app resolutionOverride / preferredRefreshRate / sharpeningOverride from steamvr.vrsettings on disk.
void readDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, int& targetPx, int& hz,
                          bool* outHadRes = nullptr, bool* outHadHz = nullptr,
                          int* outSharpOverride = nullptr, bool* outHadSharp = nullptr);
// Directly restores/removes per-app SteamVR video keys in steamvr.vrsettings on disk (used when SteamVR IPC is offline).
bool restoreDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, bool hadRes, int origRes,
                             bool hadHz, int origHz, bool hadSharp, int origSharp);

class ProfilesDb {
public:
    explicit ProfilesDb(std::string path) : path_(std::move(path)) {}
    void load();
    bool save(std::string* err = nullptr) const;
    std::vector<uint32_t> recordedAppIds() const;
    std::string lastKnownLaunchOptions(uint32_t appid) const;
    bool hasOrig(uint32_t appid) const;
    std::string origLaunchOptions(uint32_t appid) const;
    void recordEnabled(uint32_t appid, const std::string& currentOptions, const std::string& newOptions);
    std::string recordDisabled(uint32_t appid);  // returns the restored launch options
    bool hasStockVideo(uint32_t appid) const;
    void recordStockVideo(uint32_t appid, bool hadRes, int origRes, bool hadHz, int origHz,
                          bool hadSharp = false, int origSharp = 0);
    bool getStockVideo(uint32_t appid, bool& hadRes, int& origRes, bool& hadHz, int& origHz,
                       bool* outHadSharp = nullptr, int* outOrigSharp = nullptr) const;
    void clearStockVideo(uint32_t appid);
    bool hasCpuAffinity(uint32_t appid) const;
    bool cpuAffinity(uint32_t appid, bool defaultVal = true) const;
    void setCpuAffinity(uint32_t appid, bool on);
    bool fdm(uint32_t appid, bool defaultVal = false) const;
    void setFdm(uint32_t appid, bool on);
    bool perfOverlay(bool defaultVal = false) const;
    void setPerfOverlay(bool on);
    bool hasAutoStart() const;
    bool autoStart(bool defaultVal = true) const;
    void setAutoStart(bool on);
    bool autoUpdate(bool defaultVal = false) const;
    void setAutoUpdate(bool on);
    bool bugReportActive(bool defaultVal = false) const;
    void setBugReportActive(bool on);
    bool hasGameBoost(uint32_t appid) const;
    bool gameBoost(uint32_t appid, bool defaultVal = false) const;
    void setGameBoost(uint32_t appid, bool on);
    GameBoostPreset gameBoostPreset(uint32_t appid, GameBoostPreset defaultVal = GameBoostPreset::Off) const;
    void setGameBoostPreset(uint32_t appid, GameBoostPreset preset);
    bool hasOrigFlatRes(uint32_t appid) const;
    std::string origFlatRes(uint32_t appid) const;
    void recordOrigFlatRes(uint32_t appid, const std::string& origRes);
    void clearOrigFlatRes(uint32_t appid);
    std::string flatRes(uint32_t appid, const std::string& defaultVal = "1920x1080") const;
    void setFlatRes(uint32_t appid, const std::string& res);
    std::string preferredTargetMode(uint32_t appid) const;  // "" (auto), "vr", or "flat"
    void setPreferredTargetMode(uint32_t appid, const std::string& mode);
    bool supportsHybrid(uint32_t appid) const;
    void setSupportsHybrid(uint32_t appid, bool hybrid);
    bool favorite(uint32_t appid) const;
    void setFavorite(uint32_t appid, bool fav);
    uint64_t lastPlayed(uint32_t appid) const;
    void setLastPlayed(uint32_t appid, uint64_t epochSec);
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
                               bool enableVkOpt, SfEngineProfile engineProfile, bool enableFdm = false,
                               bool enableSceneVrs = false);
bool launchOptionsEnabled(const std::string& opts);
bool hasAnySrlLaunchMarker(const std::string& opts);
std::string stripSrlLaunchOptions(const std::string& opts);
bool restoreDiskLocalConfigLaunchOptions(const HudPaths& paths, uint32_t appid, const std::string& origOpts);
bool restoreDiskLocalConfigFlatRes(const HudPaths& paths, uint32_t appid, const std::string& origRes);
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
    bool flatVrsLayer = false;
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
    double appFps = 0.0, presentFps = 0.0, reprojFps = 0.0, droppedPerSec = 0.0;
    uint32_t droppedTotal = 0;
    double gpuMs = 0.0;
};
CompositorRates computeRates(const CompositorSample& prev, const CompositorSample& cur);

uint32_t appIdFromAppKey(const std::string& key);  // "steam.app.885000" -> 885000

}  // namespace sfhud
