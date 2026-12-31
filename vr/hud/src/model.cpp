#include "model.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

namespace sfhud {

const char* buildVersion() { return SF_VR_BUILD_VERSION; }
bool isReleaseBuild() { return SF_VR_IS_RELEASE_BUILD != 0; }

bool isValidMode(const std::string& m) {
    for (const char* k : kModes)
        if (m == k) return true;
    return false;
}

bool isValidCompare(const std::string& c) {
    for (const char* k : kCompares)
        if (c == k) return true;
    return false;
}

bool modeIsSplit(const std::string& m) {
    return m == "sgsr1_split" || m == "crisp_split" || m == "sgsr2_split" || m == "fgpu_split" || m == "split";
}

bool validateLiveConfig(const LiveConfig& c, std::string* err) {
    auto bad = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!isValidMode(c.mode))
        return bad("mode must be one of sgsr1/crisp/sgsr2/fgpu/passthru/off/sgsr1_split/crisp_split/sgsr2_split/fgpu_split/gpu/bilinear/nearest/npu/split");
    if (!isValidCompare(c.compare)) return bad("compare must be one of fgpu/bilinear/catmull/nearest");
    if (c.roi < 128 || c.roi > 1536 || (c.roi % 4) != 0) return bad("roi must be a multiple of 4 in 128..1536");
    if (!(c.scale >= 0.35 && c.scale <= 1.00)) return bad("scale must be in 0.35..1.00");
    if (c.renderPx != 0 && (c.renderPx < 256 || c.renderPx > 3024 || (c.renderPx % 4) != 0))
        return bad("render_px must be 0 or a multiple of 4 in 256..3024");
    if (!(c.sharpness >= 0.0 && c.sharpness <= 1.5)) return bad("sharpness must be in 0.0..1.5");
    return true;
}

static bool isKnownExtraKey(const std::string& k) {
    return k == "alphass" || k == "alphagaze" || k == "eyetrack" || k == "gaze_x" || k == "gaze_y" ||
           k == "zerocopy" || k == "compfuse" || k == "compalgo" || k == "fxaa" || k == "affinity" || k == "fdm" ||
           k == "engine" || k == "msrtss" || k == "conserv" || k == "uclamp" || k == "watervrs" ||
           k == "scenevrs" || k == "msaa" || k == "jitter_sx" || k == "jitter_sy" || k == "jitter_ring_off";
}

std::string formatLiveIni(const LiveConfig& c) {
    std::string out = strfmt("mode=%s\ncompare=%s\nroi=%d\nhud=%d\nscale=%.4f\nrender_px=%d\nsharpness=%.2f\n",
                             c.mode.c_str(), c.compare.c_str(), c.roi, c.hud ? 1 : 0, c.scale, c.renderPx, c.sharpness);
    for (const auto& kv : c.extra) {
        if (isKnownExtraKey(kv.first)) out += kv.first + "=" + kv.second + "\n";
    }
    return out;
}

LiveConfig parseLiveIni(const std::string& text, const LiveConfig& defaults) {
    LiveConfig c = defaults;
    for (const std::string& rawLine : split(text, '\n')) {
        std::string line = trim(rawLine);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        long iv = 0;
        double dv = 0.0;
        if (k == "mode") { if (isValidMode(v)) c.mode = v; }
        else if (k == "compare") { if (isValidCompare(v)) c.compare = v; }
        else if (k == "roi") { if (parseInt(v, iv)) c.roi = static_cast<int>(iv); }
        else if (k == "hud") { if (parseInt(v, iv)) c.hud = iv ? 1 : 0; }
        else if (k == "scale") { if (parseDouble(v, dv)) c.scale = dv; }
        else if (k == "render_px") { if (parseInt(v, iv)) c.renderPx = static_cast<int>(iv); }
        else if (k == "sharpness") { if (parseDouble(v, dv)) c.sharpness = dv; }
        else if (isKnownExtraKey(k)) {
            bool updated = false;
            for (auto& kv : c.extra) {
                if (kv.first == k) { kv.second = v; updated = true; break; }
            }
            if (!updated) c.extra.emplace_back(k, v);
        }
    }
    return c;
}

int clampRoi(int roi) {
    roi = std::max(128, std::min(1536, roi));
    return (roi / 4) * 4;
}

double clampSharpness(double sh) {
    sh = std::max(0.0, std::min(1.5, sh));
    return std::round(sh * 100.0) / 100.0;
}

std::vector<const Preset*> curatedPresetsForApp(uint32_t appid) {
    std::vector<const Preset*> out;
    if (!appid) return out;
    for (const Preset& p : kCuratedPresets) {
        if (p.appid == appid) out.push_back(&p);
    }
    return out;
}

LiveConfig presetLiveConfig(const Preset& p, const LiveConfig& base) {
    LiveConfig c = base;
    c.mode = p.mode;
    c.compare = p.compare;
    c.roi = p.roi;
    c.sharpness = p.sharpness;
    c.hud = p.hud;
    c.renderPx = p.renderPx;
    if (p.renderPx > 0 && p.targetPx > 0) {
        double raw = std::round((static_cast<double>(p.renderPx) / static_cast<double>(p.targetPx)) * 10000.0) / 10000.0;
        c.scale = std::min(1.0, std::max(0.35, raw));
    }
    if (p.eyetrack >= 0)  c.setExtra("eyetrack",  p.eyetrack  ? "1" : "0");
    if (p.fxaa >= 0)      c.setExtra("fxaa",      p.fxaa      ? "1" : "0");
    if (p.compfuse >= 0)  c.setExtra("compfuse",  p.compfuse  ? "1" : "0");
    if (p.compalgo && p.compalgo[0]) c.setExtra("compalgo", p.compalgo);
    if (p.fdm >= 0)       c.setExtra("fdm",       p.fdm       ? "1" : "0");
    if (p.zerocopy >= 0)  c.setExtra("zerocopy",  p.zerocopy  ? "1" : "0");
    if (p.alphass >= 0)   c.setExtra("alphass",   p.alphass   ? "1" : "0");
    if (p.alphagaze >= 0) c.setExtra("alphagaze", p.alphagaze ? "1" : "0");
    if (p.affinity >= 0)  c.setExtra("affinity",  p.affinity  ? "1" : "0");
    if (p.scenevrs >= 0)  c.setExtra("scenevrs",  std::to_string(p.scenevrs));
    if (p.msaa >= 0)      c.setExtra("msaa",      std::to_string(p.msaa));
    return c;
}

std::vector<const FlatPreset*> curatedFlatPresetsForApp(uint32_t appid) {
    std::vector<const FlatPreset*> out;
    if (!appid) return out;
    for (const FlatPreset& p : kCuratedFlatPresets) {
        if (p.appid == appid) out.push_back(&p);
    }
    return out;
}

SfFlatConfig flatPresetLiveConfig(const FlatPreset& p, const SfFlatConfig& base) {
    SfFlatConfig c = base;
    c.enabled = true;
    c.mode = p.mode;
    c.eyetrack = p.eyetrack;
    c.foveaDeg = p.foveaDeg;
    c.midDeg = p.midDeg;
    c.maxFragment = p.maxFragment;
    c.fpsLimit = p.fpsLimit;
    c.upscale = p.upscale;
    c.sharpTier = p.sharpTier;
    c.upscaleFxaa = p.upscaleFxaa;
    sfClampFlatConfig(c);
    return c;
}

// ---------------------------------------------------------------------------------------------
// Paths

std::string HudPaths::sharedHost() const {
    return sharedHostOverride.empty() ? joinPath(steamRoot, "logs/sf-vr-openxr") : sharedHostOverride;
}
std::string HudPaths::liveHost(uint32_t appid) const {
    return joinPath(sharedHost(), appid ? strfmt("live_%u.ini", appid) : std::string("live.ini"));
}
std::string HudPaths::liveContainer(uint32_t appid) const {
    const std::string base = sharedContainer.empty() ? sharedHost() : sharedContainer;
    return joinPath(base, appid ? strfmt("live_%u.ini", appid) : std::string("live.ini"));
}
std::string HudPaths::installPrefixHost() const {
    if (!installPrefix.empty()) return installPrefix;
    if (const char* envP = getenv("SF_VR_HUD_PREFIX"); envP && envP[0]) return envP;
    return joinPath(homeDir(), ".local/share/sf-vr-hud");
}

std::string HudPaths::downloadsDirHost() const {
    if (!downloadsDir.empty()) return downloadsDir;
    if (const char* envD = getenv("SF_VR_DOWNLOADS_DIR"); envD && envD[0]) return envD;
    const std::string home = homeDir();
    std::string userDirs;
    if (readFile(joinPath(home, ".config/user-dirs.dirs"), userDirs, 64u << 10)) {
        for (const std::string& rawLine : split(userDirs, '\n')) {
            std::string line = trim(rawLine);
            if (line.empty() || line[0] == '#') continue;
            if (!startsWith(line, "XDG_DOWNLOAD_DIR=")) continue;
            std::string val = trim(line.substr(std::strlen("XDG_DOWNLOAD_DIR=")));
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                val = val.substr(1, val.size() - 2);
            }
            if (startsWith(val, "$HOME/")) {
                val = joinPath(home, val.substr(6));
            } else if (val == "$HOME") {
                val = home;
            }
            if (!val.empty() && val[0] == '/') return val;
        }
    }
    return joinPath(home, "Downloads");
}

std::string HudPaths::bugReportStagingDir() const {
    if (!bugReportStagingOverride.empty()) return bugReportStagingOverride;
    return joinPath(sharedHost(), "bugreport_active");
}

std::string HudPaths::bugReportSessionJson() const {
    return joinPath(bugReportStagingDir(), "session.json");
}

std::string HudPaths::telemetryHost(uint32_t appid) const {
    return joinPath(sharedHost(), appid ? strfmt("telemetry_%u.json", appid) : std::string("telemetry.json"));
}
std::string HudPaths::telemetryContainer(uint32_t appid) const {
    const std::string base = sharedContainer.empty() ? sharedHost() : sharedContainer;
    return joinPath(base, appid ? strfmt("telemetry_%u.json", appid) : std::string("telemetry.json"));
}
std::string HudPaths::profilesJson() const { return joinPath(sharedHost(), "toolkit_profiles.json"); }
std::string HudPaths::compositorLeaseHost() const {
    if (const char* envP = getenv(kSfEnvCompositorLeaseFile); envP && envP[0]) return envP;
    return joinPath(sharedHost(), "compositor_lease.bin");
}
std::string HudPaths::theaterCompositorLeaseHost() const {
    if (const char* envP = getenv(kSfEnvTheaterCompLeaseFile); envP && envP[0]) return envP;
    return joinPath(sharedHost(), "theater_compositor_lease.bin");
}
std::string HudPaths::gazeBrokerHost() const {
    if (const char* envP = getenv(kSfEnvGazeBrokerFile); envP && envP[0]) return envP;
    return joinPath(sharedHost(), "gaze_broker.bin");
}
std::string HudPaths::gazeBrokerContainer() const {
    const std::string base = sharedContainer.empty() ? sharedHost() : sharedContainer;
    return joinPath(base, "gaze_broker.bin");
}
std::string HudPaths::sockHost() const { return joinPath(sharedHost(), "cdsp.sock"); }
std::string HudPaths::sockContainer() const {
    const std::string base = sharedContainer.empty() ? sharedHost() : sharedContainer;
    return joinPath(base, "cdsp.sock");
}
std::string HudPaths::openvrShimHost() const { return joinPath(sharedHost(), kOpenVrShimSoName); }
std::string HudPaths::vkMsrtssSoHost() const { return joinPath(sharedHost(), kVkMsrtssSoName); }
std::string HudPaths::vkCompositorSoHost() const { return joinPath(sharedHost(), kVkCompositorSoName); }
std::string HudPaths::vkFlatVrsSoHost() const { return joinPath(sharedHost(), kVkFlatVrsSoName); }
std::string HudPaths::flatAppDirHost(uint32_t appid) const {
    return joinPath(joinPath(sharedHost(), "flat"), strfmt("%u", appid));
}
std::string HudPaths::flatLiveHost(uint32_t appid) const { return joinPath(flatAppDirHost(appid), "live.ini"); }
std::string HudPaths::hostImplicitManifest() const {
    std::string dir = hostOpenxrDir.empty() ? joinPath(homeDir(), ".local/share/openxr/1/api_layers/implicit.d")
                                            : hostOpenxrDir;
    return joinPath(dir, "XrApiLayer_SF_vr_upscale_host.json");
}
std::string HudPaths::hostVulkanImplicitManifest() const {
    std::string dir = !hostVulkanDir.empty() ? hostVulkanDir
                    : (!hostOpenxrDir.empty() ? joinPath(hostOpenxrDir, "../vulkan_implicit.d")
                                              : joinPath(homeDir(), ".local/share/vulkan/implicit_layer.d"));
    return joinPath(dir, "VkLayer_SF_vr_msrtss.json");
}
std::string HudPaths::hostVulkanCompositorManifest() const {
    std::string dir = !hostVulkanDir.empty() ? hostVulkanDir
                    : (!hostOpenxrDir.empty() ? joinPath(hostOpenxrDir, "../vulkan_implicit.d")
                                              : joinPath(homeDir(), ".local/share/vulkan/implicit_layer.d"));
    return joinPath(dir, "VkLayer_SF_vr_compositor.json");
}
std::string HudPaths::hostVulkanFlatManifest() const {
    std::string dir = !hostVulkanDir.empty() ? hostVulkanDir
                    : (!hostOpenxrDir.empty() ? joinPath(hostOpenxrDir, "../vulkan_implicit.d")
                                              : joinPath(homeDir(), ".local/share/vulkan/implicit_layer.d"));
    return joinPath(dir, "VkLayer_SF_vr_flat_vrs.json");
}
std::string HudPaths::hostVulkanSceneVrsManifest() const {
    std::string dir = !hostVulkanDir.empty() ? hostVulkanDir
                    : (!hostOpenxrDir.empty() ? joinPath(hostOpenxrDir, "../vulkan_implicit.d")
                                              : joinPath(homeDir(), ".local/share/vulkan/implicit_layer.d"));
    return joinPath(dir, "VkLayer_SF_vr_scene_vrs.json");
}
std::vector<std::string> HudPaths::steamvrSettingsCandidates() const {
    std::vector<std::string> out;
    if (const char* cfg = getenv("OPENVR_CONFIG_PATH"); cfg && cfg[0]) out.push_back(joinPath(cfg, "steamvr.vrsettings"));
    out.push_back(joinPath(homeDir(), ".config/openvr/config/steamvr.vrsettings"));
    out.push_back(joinPath(steamRoot, "config/steamvr.vrsettings"));
    return out;
}

bool writeLiveConfigs(const HudPaths& paths, uint32_t appid, const LiveConfig& c, std::string* err) {
    if (!validateLiveConfig(c, err)) return false;
    std::string dir = paths.sharedHost();
    if (!isDir(dir)) {
        mkdirs(dir, 0755);
        chmod(dir.c_str(), 01777);
    }
    LiveConfig appCfg = c;
    if (appid) {
        std::string existing;
        if (readFile(paths.liveHost(appid), existing)) {
            for (const auto& kv : parseLiveIni(existing).extra) {
                bool present = false;
                for (const auto& cur : appCfg.extra) {
                    if (cur.first == kv.first) {
                        present = true;
                        break;
                    }
                }
                if (!present) appCfg.extra.push_back(kv);
            }
        }
    }
    std::string body = formatLiveIni(appCfg);
    if (appid) {
        return writeFileAtomic(paths.liveHost(appid), body, 0644, err);
    }
    return writeFileAtomic(paths.liveHost(0), body, 0644, err);
}

LiveConfig defaultGlobalLiveConfig() {
    LiveConfig c;
    c.mode = "passthru";
    c.compare = "fgpu";
    c.roi = 684;
    c.hud = 0;
    c.renderPx = 1728;
    c.scale = 4.0 / 7.0;  // 1728 / 3024 = 0.5714
    c.sharpness = 0.45;
    c.setExtra("eyetrack", "1");
    c.setExtra("zerocopy", "1");
    c.setExtra("compfuse", "1");
    c.setExtra("compalgo", "calm");
    return c;
}

LiveConfig readLiveConfig(const HudPaths& paths, uint32_t appid, bool* fromAppFile) {
    std::string text;
    bool own = appid && readFile(paths.liveHost(appid), text);
    if (!own) readFile(paths.liveHost(0), text);
    if (fromAppFile) *fromAppFile = own;
    if (text.empty()) return defaultGlobalLiveConfig();
    return parseLiveIni(text);
}

namespace {
uint64_t hudMonoNs() {
    timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

bool writeBinaryPacketAtomic(const std::string& path, const void* data, size_t nBytes, mode_t mode) {
    std::string dir = dirName(path);
    if (!dir.empty() && !isDir(dir)) mkdirs(dir, 0755);
    std::string tmp = path + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    ssize_t w = write(fd, data, nBytes);
    close(fd);
    if (w != static_cast<ssize_t>(nBytes)) {
        unlink(tmp.c_str());
        return false;
    }
    chmod(tmp.c_str(), mode);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}
}  // namespace

bool writeCompositorLease(const HudPaths& paths, uint32_t activeAppId, uint32_t scenePid,
                          bool compFuse, bool isPassthru, bool fxaa, bool hud, double sharpness,
                          uint64_t ttlNs, uint8_t compAlgo) {
    static uint64_t sLeaseSeq = 1u;
    SfCompositorLeasePacket pkt = {};
    pkt.magic           = kSfCompositorLeaseMagic;
    pkt.version         = kSfCompositorLeaseVersion;
    pkt.seq             = sLeaseSeq++;
    pkt.heartbeatMonoNs = hudMonoNs();
    pkt.ttlNs           = ttlNs;
    pkt.activeAppId     = compFuse ? activeAppId : 0u;
    pkt.scenePid        = compFuse ? scenePid : 0u;
    pkt.compFuse        = (compFuse && activeAppId != 0u) ? 1u : 0u;
    pkt.fxaa            = fxaa ? 1u : 0u;
    pkt.hud             = hud ? 1u : 0u;
    pkt.isPassthru      = isPassthru ? 1u : 0u;
    pkt.compAlgo        = (compAlgo == SF_COMP_ALGO_CRISP) ? SF_COMP_ALGO_CRISP : SF_COMP_ALGO_CALM;
    pkt.sharpTier       = static_cast<uint8_t>((sharpness < 0.28) ? 0u : ((sharpness > 0.62) ? 2u : 1u));
    return writeBinaryPacketAtomic(paths.compositorLeaseHost(), &pkt, sizeof(pkt), 0644);
}

bool revokeCompositorLease(const HudPaths& paths) {
    return writeCompositorLease(paths, 0u, 0u, false, false, false, false, 0.45, 0u);
}

bool writeTheaterCompositorLease(const HudPaths& paths, uint32_t activeAppId, uint32_t gamePid,
                                 uint64_t sessionNonce, uint16_t expectedTexW, uint16_t expectedTexH,
                                 uint8_t upscaleMode, uint8_t sharpTier, bool overlayVisible,
                                 bool fxaa, bool hud, uint64_t ttlNs) {
    static uint64_t sThLeaseSeq = 1u;
    const bool en = overlayVisible && activeAppId != 0u &&
                    (upscaleMode == SF_THEATER_UPSCALE_CALM || upscaleMode == SF_THEATER_UPSCALE_CRISP);
    SfTheaterCompositorLeasePacket pkt = {};
    pkt.magic           = kSfTheaterCompLeaseMagic;
    pkt.version         = kSfTheaterCompLeaseVersion;
    pkt.seq             = sThLeaseSeq++;
    pkt.heartbeatMonoNs = hudMonoNs();
    pkt.ttlNs           = ttlNs;
    pkt.sessionNonce    = en ? sessionNonce : 0ULL;
    pkt.activeAppId     = en ? activeAppId : 0u;
    pkt.gamePid         = en ? gamePid : 0u;
    pkt.expectedTexW    = en ? expectedTexW : 0u;
    pkt.expectedTexH    = en ? expectedTexH : 0u;
    pkt.upscaleMode     = en ? upscaleMode : static_cast<uint8_t>(SF_THEATER_UPSCALE_STOCK);
    pkt.sharpTier       = (sharpTier <= 2u) ? sharpTier : 1u;
    pkt.overlayVisible  = en ? 1u : 0u;
    pkt.fxaa            = fxaa ? 1u : 0u;
    pkt.hud             = hud ? 1u : 0u;
    return writeBinaryPacketAtomic(paths.theaterCompositorLeaseHost(), &pkt, sizeof(pkt), 0644);
}

bool revokeTheaterCompositorLease(const HudPaths& paths) {
    return writeTheaterCompositorLease(paths, 0u, 0u, 0ULL, 0u, 0u,
                                       SF_THEATER_UPSCALE_STOCK, 1u, false, false, false, 0u);
}

bool writeGazeBrokerPacket(const HudPaths& paths, uint64_t seq, bool hwValid,
                           const float leftNdc[2], const float rightNdc[2]) {
    TrustedGazeObservation obs{};
    obs.valid = hwValid;
    obs.forceNeutral = !hwValid;
    obs.confidencePct = hwValid ? 90u : 0u;
    obs.protectionMarginDeg = 1.0f;
    if (leftNdc)  { obs.leftNdc[0]  = leftNdc[0];  obs.leftNdc[1]  = leftNdc[1]; }
    if (rightNdc) { obs.rightNdc[0] = rightNdc[0]; obs.rightNdc[1] = rightNdc[1]; }
    return writeTrustedGazeBrokerPacket(paths, seq, obs);
}

bool writeTrustedGazeBrokerPacket(const HudPaths& paths, uint64_t seq, const TrustedGazeObservation& obs) {
    const uint64_t nowNs = hudMonoNs();
    SfGazeBrokerPacket pkt = {};
    pkt.magic   = kSfGazeBrokerMagic;
    pkt.version = kSfGazeBrokerVersion;
    pkt.seq     = (seq & ~1ULL) + 2ULL;
    // Stamp broker liveness with current publish time (`nowNs`) so 15 Hz camera cadence (~83 ms between
    // exposures) never trips the consumer's 100 ms broker heartbeat check (`kSfGazeBrokerMaxStaleNs`).
    pkt.sampleMonoNs = nowNs;
    pkt.leftNdc[0]  = obs.leftNdc[0];  pkt.leftNdc[1]  = obs.leftNdc[1];
    pkt.rightNdc[0] = obs.rightNdc[0]; pkt.rightNdc[1] = obs.rightNdc[1];
    pkt.hwValid     = obs.valid ? 1u : 0u;
    uint8_t flags   = SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY;
    if (!obs.valid || obs.forceNeutral) flags |= SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL;
    if (obs.independentRaw)             flags |= SF_GAZE_BROKER_FLAG_INDEPENDENT_RAW;
    pkt.brokerFlags         = flags;
    pkt.calibEpochLo        = static_cast<uint8_t>(obs.calibEpoch & 0xFFu);
    pkt.confidencePct       = obs.confidencePct;
    pkt.protectionMarginDeg = obs.protectionMarginDeg > 0.0f ? obs.protectionMarginDeg : 1.0f;

    const std::string path = paths.gazeBrokerHost();
    if (path.empty()) return false;

    static std::mutex sShmMtx;
    static std::string sMappedPath;
    static SfGazeBrokerPacket* sMappedPtr = nullptr;
    static ino_t sMappedIno = 0;
    static dev_t sMappedDev = 0;
    static uint64_t sLastStatCheckNs = 0ULL;

    std::lock_guard<std::mutex> lk(sShmMtx);
    bool needOpen = (sMappedPtr == nullptr || sMappedPath != path);
    if (!needOpen && (nowNs < sLastStatCheckNs || (nowNs - sLastStatCheckNs) >= 2000000000ULL)) {
        sLastStatCheckNs = nowNs;
        struct stat st = {};
        if (::stat(path.c_str(), &st) != 0 ||
            st.st_ino != sMappedIno || st.st_dev != sMappedDev ||
            st.st_size < static_cast<off_t>(sizeof(SfGazeBrokerPacket))) {
            needOpen = true;
        }
    }

    if (needOpen) {
        if (sMappedPtr != nullptr) {
            ::munmap(sMappedPtr, sizeof(SfGazeBrokerPacket));
            sMappedPtr = nullptr;
        }
        const std::string dir = dirName(path);
        if (!dir.empty() && !isDir(dir)) mkdirs(dir, 0755);
        int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) {
            return writeBinaryPacketAtomic(path, &pkt, sizeof(pkt), 0644);
        }
        struct stat st = {};
        if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(SfGazeBrokerPacket))) {
            if (::pwrite(fd, &pkt, sizeof(pkt), 0) != static_cast<ssize_t>(sizeof(pkt))) {
                ::close(fd);
                return writeBinaryPacketAtomic(path, &pkt, sizeof(pkt), 0644);
            }
            (void)::fchmod(fd, 0644);
            (void)::fstat(fd, &st);
        }
        void* mp = ::mmap(nullptr, sizeof(SfGazeBrokerPacket), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (mp == MAP_FAILED || mp == nullptr) {
            return writeBinaryPacketAtomic(path, &pkt, sizeof(pkt), 0644);
        }
        sMappedPtr = static_cast<SfGazeBrokerPacket*>(mp);
        sMappedPath = path;
        sMappedIno = st.st_ino;
        sMappedDev = st.st_dev;
        sLastStatCheckNs = nowNs;
    }

    sfWriteGazeBrokerPacket(sMappedPtr, pkt);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Steam library discovery

const char* runtimeLabel(GameRuntime r) {
    switch (r) {
        case GameRuntime::LeptonAndroid: return "Android \xC2\xB7 Lepton";
        case GameRuntime::HostProton: return "Proton / Host";
        case GameRuntime::OpenVrLegacy: return "OpenVR \xC2\xB7 Proton";
        case GameRuntime::FlatTheater: return "Flat \xC2\xB7 Theater";
    }
    return "?";
}

namespace {

// Tokenizes Valve KeyValues text into quoted strings and braces.
std::vector<std::string> vdfTokens(const std::string& text) {
    std::vector<std::string> out;
    size_t i = 0, n = text.size();
    while (i < n) {
        char c = text[i];
        if (c == '"') {
            std::string tok;
            ++i;
            while (i < n && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < n) {
                    char e = text[i + 1];
                    tok += (e == 'n') ? '\n' : (e == 't') ? '\t' : e;
                    i += 2;
                    continue;
                }
                tok += text[i++];
            }
            ++i;
            out.push_back(tok);
        } else if (c == '{' || c == '}') {
            out.emplace_back(1, c);
            ++i;
        } else if (c == '/' && i + 1 < n && text[i + 1] == '/') {
            while (i < n && text[i] != '\n') ++i;
        } else {
            ++i;
        }
    }
    return out;
}

}  // namespace

bool parseAcf(const std::string& text, AcfInfo& out) {
    out = AcfInfo{};
    std::vector<std::string> t = vdfTokens(text);
    bool haveId = false, haveName = false, haveDir = false, haveLastPlayed = false;
    for (size_t i = 0; i + 1 < t.size(); ++i) {
        const std::string& k = t[i];
        const std::string& v = t[i + 1];
        if (v == "{" || v == "}") continue;
        long id = 0;
        std::string lk = toLower(k);
        if (!haveId && lk == "appid" && parseInt(v, id) && id > 0) {
            out.appid = static_cast<uint32_t>(id);
            haveId = true;
        } else if (!haveName && lk == "name") {
            out.name = v;
            haveName = true;
        } else if (!haveDir && lk == "installdir") {
            out.installDir = v;
            haveDir = true;
        } else if (!haveLastPlayed && lk == "lastplayed" && !v.empty()) {
            char* end = nullptr;
            unsigned long long lp = std::strtoull(v.c_str(), &end, 10);
            if (end && *end == '\0') {
                out.lastPlayed = static_cast<uint64_t>(lp);
                haveLastPlayed = true;
            }
        }
    }
    if (!haveName) out.name = strfmt("App %u", out.appid);
    return haveId;
}

bool libraryGameLess(const GameInfo& a, const GameInfo& b) {
    if (a.favorite != b.favorite) return a.favorite > b.favorite;
    if (a.lastPlayed != b.lastPlayed) return a.lastPlayed > b.lastPlayed;
    std::string la = toLower(a.name), lb = toLower(b.name);
    if (la != lb) return la < lb;
    return a.appid < b.appid;
}

void sortLibraryGames(std::vector<GameInfo>& games) {
    std::sort(games.begin(), games.end(), libraryGameLess);
}

std::vector<std::string> parseLibraryFolders(const std::string& vdfText) {
    std::vector<std::string> out;
    std::vector<std::string> t = vdfTokens(vdfText);
    for (size_t i = 0; i + 1 < t.size(); ++i)
        if (toLower(t[i]) == "path" && t[i + 1] != "{" && t[i + 1] != "}") out.push_back(t[i + 1]);
    return out;
}

std::vector<std::string> steamLibraryRoots(const std::string& steamRoot) {
    std::vector<std::string> roots{steamRoot};
    std::vector<std::string> seen{realPath(steamRoot)};
    for (const char* rel : {"steamapps/libraryfolders.vdf", "config/libraryfolders.vdf"}) {
        std::string text;
        if (!readFile(joinPath(steamRoot, rel), text)) continue;
        for (const std::string& p : parseLibraryFolders(text)) {
            std::string rp = realPath(p);
            if (std::find(seen.begin(), seen.end(), rp) != seen.end() || !isDir(p)) continue;
            seen.push_back(rp);
            roots.push_back(p);
        }
    }
    return roots;
}

bool isSteamRuntimeToolName(const std::string& name) {
    return startsWith(name, "Proton ") ||
           startsWith(name, "Steam Linux Runtime") ||
           startsWith(name, "Steamworks Common") ||
           startsWith(name, "Lepton") ||
           name == "SteamVR";
}

GameRuntime detectRuntime(const std::string& installPath, bool* outDualXrAndOvr) {
    if (outDualXrAndOvr) *outDualXrAndOvr = false;
    for (const std::string& name : listDir(installPath))
        if (endsWith(toLower(name), ".apk")) return GameRuntime::LeptonAndroid;

    // Bounded breadth-first walk (UE4/UE5 trees can hold 100k+ files).
    // Note:
    //  1. Ignore C# managed assemblies like Managed/Unity.XR.OpenXR.dll (e.g. Blade & Sorcery 629730);
    //     only native OpenXR loader binaries (openxr_loader.dll / libopenxr_loader*.so) count as OpenXR.
    //  2. Unreal Engine 4.25-4.27 packages Engine/Binaries/ThirdParty/OpenXR/win64/openxr_loader.dll
    //     even when SteamVR (openvr_api.dll) is the active runtime (e.g. A Fisherman's Tale, Kayak VR,
    //     The Wizards - Dark Times, Redout). When both exist without UnityOpenXR.dll, default offline
    //     to OpenVrLegacy and let Steam CEF GetLaunchOptionsForApp upgrade OpenXR titles (e.g. Hubris).
    bool hasOpenXr = false, hasOpenVr = false;
    bool hasUnityOpenXr = false, openxrOutsideUeThirdParty = false;
    bool hasGameBinary = false;
    std::vector<std::pair<std::string, int>> queue{{installPath, 0}};
    size_t visited = 0;
    for (size_t qi = 0; qi < queue.size() && visited < 60000; ++qi) {
        std::string dir = queue[qi].first;
        int depth = queue[qi].second;
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.' && (e->d_name[1] == 0 || (e->d_name[1] == '.' && e->d_name[2] == 0))) continue;
            ++visited;
            std::string full = joinPath(dir, e->d_name);
            bool isDirectory = e->d_type == DT_DIR;
            if (e->d_type == DT_UNKNOWN) isDirectory = isDir(full);
            if (isDirectory) {
                std::string ld = toLower(e->d_name);
                if (depth < 10 && ld != "managed" && ld != "content" && ld != "streamingassets" &&
                    ld != "movies" && ld != "localization" && ld != "shadercache") {
                    queue.emplace_back(full, depth + 1);
                }
                continue;
            }
            std::string lname = toLower(e->d_name);
            if (endsWith(lname, ".exe") || endsWith(lname, ".x86_64") || endsWith(lname, ".arm64")) {
                if (lname != "unitycrashhandler64.exe" && lname != "unitycrashhandler32.exe" &&
                    lname != "crashreportclient.exe") {
                    hasGameBinary = true;
                }
            } else if (endsWith(lname, ".dll") || endsWith(lname, ".so") || lname.find(".so.") != std::string::npos) {
                if (lname == "openxr_loader.dll" || startsWith(lname, "libopenxr_loader")) {
                    hasOpenXr = true;
                    std::string lfull = toLower(full);
                    if (lfull.find("engine/binaries/thirdparty/openxr") == std::string::npos) {
                        openxrOutsideUeThirdParty = true;
                    }
                } else if (lname == "unityopenxr.dll" || lname == "libunityopenxr.so") {
                    hasUnityOpenXr = true;
                } else if (lname == "openvr_api.dll" || lname == "libopenvr_api.so") {
                    hasOpenVr = true;
                }
            }
        }
        closedir(d);
    }
    if (outDualXrAndOvr) *outDualXrAndOvr = (hasOpenXr && hasOpenVr);
    if (hasOpenXr && !hasOpenVr) return GameRuntime::HostProton;
    if (!hasOpenXr && hasOpenVr) return GameRuntime::OpenVrLegacy;
    if (hasOpenXr && hasOpenVr) {
        if (hasUnityOpenXr || openxrOutsideUeThirdParty) return GameRuntime::HostProton;
        return GameRuntime::OpenVrLegacy;
    }
    if (visited < 60000 && hasGameBinary) return GameRuntime::FlatTheater;
    return GameRuntime::HostProton;
}

void readDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, int& targetPx, int& hz,
                          bool* outHadRes, bool* outHadHz, int* outSharpOverride, bool* outHadSharp) {
    targetPx = 3024;
    hz = 90;
    if (outHadRes) *outHadRes = false;
    if (outHadHz)  *outHadHz  = false;
    if (outSharpOverride) *outSharpOverride = 0;
    if (outHadSharp) *outHadSharp = false;
    for (const std::string& cand : paths.steamvrSettingsCandidates()) {
        std::string text;
        Json root;
        if (!readFile(cand, text) || !Json::parse(text, root) || !root.isObject()) continue;
        const Json& sec = root.get(strfmt("steam.app.%u", appid));
        if (sec.has("resolutionOverride")) {
            targetPx = static_cast<int>(sec.get("resolutionOverride").asNumber(3024));
            if (outHadRes) *outHadRes = true;
        }
        if (sec.has("preferredRefreshRate")) {
            hz = static_cast<int>(std::lround(sec.get("preferredRefreshRate").asNumber(90)));
            if (outHadHz) *outHadHz = true;
        }
        if (sec.has("sharpeningOverride")) {
            int sv = static_cast<int>(std::lround(sec.get("sharpeningOverride").asNumber(0)));
            if (outSharpOverride) *outSharpOverride = sv;
            if (outHadSharp) *outHadSharp = true;
        }
        return;
    }
}

bool restoreDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, bool hadRes, int origRes,
                             bool hadHz, int origHz, bool hadSharp, int origSharp) {
    if (!appid) return false;
    bool updatedAny = false;
    std::string secKey = strfmt("steam.app.%u", appid);
    for (const std::string& cand : paths.steamvrSettingsCandidates()) {
        std::string text;
        Json root;
        if (!readFile(cand, text) || !Json::parse(text, root) || !root.isObject()) continue;
        if (!root.has(secKey)) {
            if (!hadRes && !hadHz && !hadSharp) {
                updatedAny = true;
                continue;
            }
        }
        Json sec = root.get(secKey).isObject() ? root.get(secKey) : Json::object();
        if (hadRes && origRes > 0) sec.set("resolutionOverride", Json::number(origRes));
        else sec.erase("resolutionOverride");
        if (hadHz && origHz > 0) sec.set("preferredRefreshRate", Json::number(origHz));
        else sec.erase("preferredRefreshRate");
        if (hadSharp && origSharp > 0) sec.set("sharpeningOverride", Json::number(origSharp));
        else sec.erase("sharpeningOverride");
        if (sec.size() == 0) root.erase(secKey);
        else root.set(secKey, std::move(sec));
        if (writeFileAtomic(cand, root.dump(3) + "\n", 0644)) updatedAny = true;
    }
    return updatedAny;
}

SfEngineProfile detectEngineProfile(uint32_t appid, const std::string& installDir) {
    if (appid == 658920u || !findSourceBoostCfgDir(installDir).empty()) {
        return SF_ENGINE_SOURCE_DXVK9;
    }
    if (!installDir.empty()) {
        if (isFile(joinPath(installDir, "UnityPlayer.dll")) ||
            isDir(joinPath(installDir, "MonoBleedingEdge")) ||
            appid == 1079800u || appid == 885000u || appid == 620980u) {
            return SF_ENGINE_UNITY;
        }
        if (isDir(joinPath(installDir, "Engine/Binaries")) || appid == 846470u || appid == 1003590u) {
            return SF_ENGINE_UNREAL;
        }
    }
    return SF_ENGINE_GENERIC;
}

// ---------------------------------------------------------------------------------------------
// Profiles database (toolkit_profiles.json in the shared layer state dir)

void ProfilesDb::load() {
    std::string text;
    Json j;
    if (readFile(path_, text) && Json::parse(text, j) && j.isObject()) db_ = j;
    else db_ = Json::object();
}

bool ProfilesDb::save(std::string* err) const { return writeFileAtomic(path_, db_.dump(2) + "\n", 0644, err); }

std::vector<uint32_t> ProfilesDb::recordedAppIds() const {
    std::vector<uint32_t> ids;
    if (!db_.isObject()) return ids;
    for (const auto& kv : db_.items()) {
        long v = 0;
        if (parseInt(kv.first, v) && v > 0) ids.push_back(static_cast<uint32_t>(v));
    }
    return ids;
}

Json& ProfilesDb::rec(uint32_t appid) {
    std::string key = strfmt("%u", appid);
    if (!db_.get(key).isObject()) db_.set(key, Json::object());
    return const_cast<Json&>(db_.get(key));
}

std::string ProfilesDb::lastKnownLaunchOptions(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("last_known_launch_options").asString();
}

bool ProfilesDb::hasOrig(uint32_t appid) const { return db_.get(strfmt("%u", appid)).has("orig_launch_options"); }

std::string ProfilesDb::origLaunchOptions(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("orig_launch_options").asString();
}

void ProfilesDb::recordEnabled(uint32_t appid, const std::string& currentOptions, const std::string& newOptions) {
    Json& r = rec(appid);
    const bool wasEnabled = r.get("enabled").asBool(false);
    if (!r.has("orig_launch_options") || (!wasEnabled && !hasAnySrlLaunchMarker(currentOptions))) {
        std::string cleanOrig = hasAnySrlLaunchMarker(currentOptions) ? stripSrlLaunchOptions(currentOptions) : currentOptions;
        r.set("orig_launch_options", Json::string(cleanOrig));
    }
    r.set("last_known_launch_options", Json::string(newOptions));
    r.set("enabled", Json::boolean(true));
}

std::string ProfilesDb::recordDisabled(uint32_t appid) {
    Json& r = rec(appid);
    std::string orig = r.get("orig_launch_options").asString();
    r.set("last_known_launch_options", Json::string(orig));
    r.set("enabled", Json::boolean(false));
    return orig;
}

bool ProfilesDb::hasStockVideo(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("stock_video_recorded").asBool(false);
}

void ProfilesDb::recordStockVideo(uint32_t appid, bool hadRes, int origRes, bool hadHz, int origHz,
                                  bool hadSharp, int origSharp) {
    Json& r = rec(appid);
    if (r.get("stock_video_recorded").asBool(false)) return;
    r.set("stock_video_recorded", Json::boolean(true));
    r.set("orig_had_res", Json::boolean(hadRes));
    r.set("orig_res", Json::number(origRes));
    r.set("orig_had_hz", Json::boolean(hadHz));
    r.set("orig_hz", Json::number(origHz));
    r.set("orig_had_sharp", Json::boolean(hadSharp));
    r.set("orig_sharp", Json::number(origSharp));
}

bool ProfilesDb::getStockVideo(uint32_t appid, bool& hadRes, int& origRes, bool& hadHz, int& origHz,
                               bool* outHadSharp, int* outOrigSharp) const {
    const Json& r = db_.get(strfmt("%u", appid));
    if (!r.get("stock_video_recorded").asBool(false)) return false;
    hadRes  = r.get("orig_had_res").asBool(false);
    origRes = static_cast<int>(r.get("orig_res").asNumber(0));
    hadHz   = r.get("orig_had_hz").asBool(false);
    origHz  = static_cast<int>(r.get("orig_hz").asNumber(0));
    if (outHadSharp)  *outHadSharp  = r.get("orig_had_sharp").asBool(false);
    if (outOrigSharp) *outOrigSharp = static_cast<int>(r.get("orig_sharp").asNumber(0));
    return true;
}

void ProfilesDb::clearStockVideo(uint32_t appid) {
    rec(appid).set("stock_video_recorded", Json::boolean(false));
}

bool ProfilesDb::hasCpuAffinity(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).has("cpu_affinity");
}

bool ProfilesDb::cpuAffinity(uint32_t appid, bool defaultVal) const {
    const Json& r = db_.get(strfmt("%u", appid));
    return r.has("cpu_affinity") ? r.get("cpu_affinity").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setCpuAffinity(uint32_t appid, bool on) {
    rec(appid).set("cpu_affinity", Json::boolean(on));
}

bool ProfilesDb::fdm(uint32_t appid, bool defaultVal) const {
    const Json& r = db_.get(strfmt("%u", appid));
    return r.has("fdm") ? r.get("fdm").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setFdm(uint32_t appid, bool on) {
    rec(appid).set("fdm", Json::boolean(on));
}

bool ProfilesDb::perfOverlay(bool defaultVal) const {
    const Json& r = db_.get("_hud");
    return r.has("perf_overlay") ? r.get("perf_overlay").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setPerfOverlay(bool on) {
    if (!db_.isObject()) db_ = Json::object();
    Json sub = db_.get("_hud").isObject() ? db_.get("_hud") : Json::object();
    sub.set("perf_overlay", Json::boolean(on));
    db_.set("_hud", std::move(sub));
}

bool ProfilesDb::hasAutoStart() const {
    return db_.get("_hud").has("auto_start");
}

bool ProfilesDb::autoStart(bool defaultVal) const {
    const Json& r = db_.get("_hud");
    return r.has("auto_start") ? r.get("auto_start").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setAutoStart(bool on) {
    if (!db_.isObject()) db_ = Json::object();
    Json sub = db_.get("_hud").isObject() ? db_.get("_hud") : Json::object();
    sub.set("auto_start", Json::boolean(on));
    db_.set("_hud", std::move(sub));
}

bool ProfilesDb::autoUpdate(bool defaultVal) const {
    const Json& r = db_.get("_hud");
    return r.has("auto_update") ? r.get("auto_update").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setAutoUpdate(bool on) {
    if (!db_.isObject()) db_ = Json::object();
    Json sub = db_.get("_hud").isObject() ? db_.get("_hud") : Json::object();
    sub.set("auto_update", Json::boolean(on));
    db_.set("_hud", std::move(sub));
}

bool ProfilesDb::bugReportActive(bool defaultVal) const {
    const Json& r = db_.get("_hud");
    return r.has("bug_report_active") ? r.get("bug_report_active").asBool(defaultVal) : defaultVal;
}

void ProfilesDb::setBugReportActive(bool on) {
    if (!db_.isObject()) db_ = Json::object();
    Json sub = db_.get("_hud").isObject() ? db_.get("_hud") : Json::object();
    sub.set("bug_report_active", Json::boolean(on));
    db_.set("_hud", std::move(sub));
}

bool ProfilesDb::hasGameBoost(uint32_t appid) const {
    const Json& r = db_.get(strfmt("%u", appid));
    return r.has("boost_preset") || r.has("game_boost");
}

bool ProfilesDb::gameBoost(uint32_t appid, bool defaultVal) const {
    return gameBoostPreset(appid, defaultVal ? GameBoostPreset::Balanced : GameBoostPreset::Off) != GameBoostPreset::Off;
}

void ProfilesDb::setGameBoost(uint32_t appid, bool on) {
    setGameBoostPreset(appid, on ? GameBoostPreset::Balanced : GameBoostPreset::Off);
}

GameBoostPreset ProfilesDb::gameBoostPreset(uint32_t appid, GameBoostPreset defaultVal) const {
    const Json& r = db_.get(strfmt("%u", appid));
    if (r.has("boost_preset")) {
        return parseGameBoostPreset(r.get("boost_preset").asString(""), defaultVal);
    }
    if (r.has("game_boost")) {
        return r.get("game_boost").asBool(defaultVal != GameBoostPreset::Off) ? GameBoostPreset::Balanced
                                                                              : GameBoostPreset::Off;
    }
    return defaultVal;
}

void ProfilesDb::setGameBoostPreset(uint32_t appid, GameBoostPreset preset) {
    Json& r = rec(appid);
    r.set("boost_preset", Json::string(gameBoostPresetId(preset)));
    r.set("game_boost", Json::boolean(preset != GameBoostPreset::Off));
}

bool ProfilesDb::hasOrigFlatRes(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).has("orig_flat_res");
}

std::string ProfilesDb::origFlatRes(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("orig_flat_res").asString("Default");
}

void ProfilesDb::recordOrigFlatRes(uint32_t appid, const std::string& origRes) {
    Json& r = rec(appid);
    if (!r.has("orig_flat_res")) {
        r.set("orig_flat_res", Json::string(origRes.empty() ? "Default" : origRes));
    }
}

void ProfilesDb::clearOrigFlatRes(uint32_t appid) {
    Json& r = rec(appid);
    r.erase("orig_flat_res");
}

std::string ProfilesDb::flatRes(uint32_t appid, const std::string& defaultVal) const {
    std::string s = db_.get(strfmt("%u", appid)).get("flat_res").asString("");
    return s.empty() ? defaultVal : s;
}

void ProfilesDb::setFlatRes(uint32_t appid, const std::string& res) {
    rec(appid).set("flat_res", Json::string(res.empty() ? "Default" : res));
}

std::string ProfilesDb::preferredTargetMode(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("preferred_mode").asString("");
}

void ProfilesDb::setPreferredTargetMode(uint32_t appid, const std::string& mode) {
    if (mode.empty()) rec(appid).erase("preferred_mode");
    else rec(appid).set("preferred_mode", Json::string(mode));
}

bool ProfilesDb::supportsHybrid(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("supports_hybrid").asBool(false);
}

void ProfilesDb::setSupportsHybrid(uint32_t appid, bool hybrid) {
    rec(appid).set("supports_hybrid", Json::boolean(hybrid));
}

bool ProfilesDb::favorite(uint32_t appid) const {
    return db_.get(strfmt("%u", appid)).get("favorite").asBool(false);
}

void ProfilesDb::setFavorite(uint32_t appid, bool fav) {
    if (fav) rec(appid).set("favorite", Json::boolean(true));
    else rec(appid).erase("favorite");
}

uint64_t ProfilesDb::lastPlayed(uint32_t appid) const {
    double v = db_.get(strfmt("%u", appid)).get("last_played").asNumber(0.0);
    return v > 0.0 ? static_cast<uint64_t>(v) : 0ULL;
}

void ProfilesDb::setLastPlayed(uint32_t appid, uint64_t epochSec) {
    if (epochSec > 0ULL) rec(appid).set("last_played", Json::number(static_cast<double>(epochSec)));
}

namespace {

bool parseProcStatLine(const std::string& statText, std::string& comm, int& psr, uint64_t& ticks) {
    size_t lp = statText.find('(');
    size_t rp = statText.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) return false;
    comm = statText.substr(lp + 1, rp - lp - 1);
    if (rp + 2 >= statText.size()) return false;
    std::vector<std::string> f = split(trim(statText.substr(rp + 2)), ' ');
    if (f.size() <= 36) return false;
    char* end = nullptr;
    uint64_t utime = std::strtoull(f[11].c_str(), &end, 10);
    uint64_t stime = std::strtoull(f[12].c_str(), &end, 10);
    long cpu = std::strtol(f[36].c_str(), &end, 10);
    ticks = utime + stime;
    psr = static_cast<int>(cpu);
    return true;
}

}  // namespace

std::map<uint32_t, std::vector<int>> computeThreadAffinityPlan(uint32_t pid, bool enable, const std::string& procRoot) {
    std::map<uint32_t, std::vector<int>> plan;
    if (!pid) return plan;
    std::string taskDir = joinPath(procRoot, strfmt("%u/task", pid));
    if (!isDir(taskDir)) return plan;

    if (!enable) {
        std::vector<int> allCores{0, 1, 2, 3, 4, 5, 6, 7};
        for (const std::string& entry : listDir(taskDir)) {
            long tid = 0;
            if (parseInt(entry, tid) && tid > 0) plan[static_cast<uint32_t>(tid)] = allCores;
        }
        return plan;
    }

    // 1. Detect if softapmanager has a busy Main thread occupying one of the 3.15 GHz A720 cores {2, 3, 4}.
    int softapCore = -1;
    for (const std::string& pEntry : listDir(procRoot)) {
        long p = 0;
        if (!parseInt(pEntry, p) || p <= 0) continue;
        std::string pComm;
        if (!readFile(joinPath(procRoot, pEntry + "/comm"), pComm)) continue;
        pComm = trim(pComm);
        if (pComm != "softapmanager" && pComm != "Main") continue;
        std::string cmdline;
        readFile(joinPath(procRoot, pEntry + "/cmdline"), cmdline);
        if (pComm != "softapmanager" && cmdline.find("softapmanager") == std::string::npos) continue;

        uint64_t bestTicks = 50;  // Ignore idle softapmanager threads (<0.5s CPU ticks)
        for (const std::string& tEntry : listDir(joinPath(procRoot, pEntry + "/task"))) {
            std::string st;
            std::string tc;
            int psr = -1;
            uint64_t ticks = 0;
            if (readFile(joinPath(procRoot, pEntry + "/task/" + tEntry + "/stat"), st) &&
                parseProcStatLine(st, tc, psr, ticks) && ticks >= bestTicks && (psr >= 2 && psr <= 4)) {
                bestTicks = ticks;
                softapCore = psr;
            }
        }
        break;
    }

    std::vector<int> fastPool;
    for (int c = 2; c <= 4; ++c) {
        if (c != softapCore) fastPool.push_back(c);
    }
    std::vector<int> renderPool;
    for (int c = 2; c <= 6; ++c) {
        if (c != softapCore) renderPool.push_back(c);
    }
    if (fastPool.size() < 2) fastPool = renderPool;

    // 2. Inspect target process threads and assign Prime (CPU 7), shared 3.15 GHz A720 fastPool ({2, 3, 4} minus
    //    active softapCore so CFS migrates freely around Valve's SCHED_RR XRServiceLoopTh SLAM threads on CPU 2-3),
    //    full A720 render pool (2..6) for submit/queue, and helpers (5-6).
    struct ThreadRec {
        uint32_t tid = 0;
        std::string comm;
        uint64_t ticks = 0;
    };
    std::vector<ThreadRec> threads;
    std::string mainComm;
    for (const std::string& entry : listDir(taskDir)) {
        long tid = 0;
        if (!parseInt(entry, tid) || tid <= 0) continue;
        std::string st;
        std::string tc;
        int psr = 0;
        uint64_t ticks = 0;
        if (!readFile(joinPath(taskDir, entry + "/stat"), st) || !parseProcStatLine(st, tc, psr, ticks)) {
            if (readFile(joinPath(taskDir, entry + "/comm"), tc)) tc = trim(tc);
        }
        ThreadRec rec{static_cast<uint32_t>(tid), tc, ticks};
        if (rec.tid == pid) mainComm = rec.comm;
        threads.push_back(std::move(rec));
    }

    uint32_t renderTid = 0;
    uint64_t bestWorkerTicks = 0;
    for (const ThreadRec& tr : threads) {
        if (tr.tid == pid || tr.comm == "dxvk-cs" || tr.comm == "vkd3d_queue") continue;
        bool renderCand = (!mainComm.empty() && tr.comm == mainComm) || startsWith(tr.comm, "RenderThread") ||
                          startsWith(tr.comm, "UnityGfx");
        if (renderCand && tr.ticks >= bestWorkerTicks) {
            bestWorkerTicks = tr.ticks;
            renderTid = tr.tid;
        }
    }

    for (const ThreadRec& tr : threads) {
        // Keep the game's primary RenderWorker on 3.15 GHz fastPool ({2,3,4} minus active softapCore)
        // while letting Unity 6 Burst `Job.Worker`s, secondary `UnityGfx*`, Unreal `TaskGraph`, and DXVK/vkd3d
        // worker threads span the full A720 renderPool ({2..6} minus softapCore) instead of starving on {5,6}!
        bool isPrimaryFastWorker = (renderTid != 0) ? (tr.tid == renderTid) : (tr.comm == "dxvk-cs");
        bool isRenderCrit = isPrimaryFastWorker ||
                            startsWith(tr.comm, "UnityGfx") ||
                            startsWith(tr.comm, "Job.Worker") ||
                            startsWith(tr.comm, "TaskGraph") ||
                            startsWith(tr.comm, "Foreground Worker") ||
                            tr.comm == "dxvk-cs" ||
                            tr.comm == "dxvk-submit" ||
                            tr.comm == "dxvk-queue" ||
                            tr.comm == "dxvk-frame" ||
                            tr.comm == "vkd3d_queue";
        if (tr.tid == pid) {
            plan[tr.tid] = {7};
        } else if (isPrimaryFastWorker) {
            plan[tr.tid] = fastPool;
        } else if (isRenderCrit) {
            plan[tr.tid] = renderPool;
        } else {
            plan[tr.tid] = {5, 6};
        }
    }
    return plan;
}

bool applyProcessThreadAffinity(uint32_t pid, bool enable, const std::string& procRoot, std::string* summary) {
    auto plan = computeThreadAffinityPlan(pid, enable, procRoot);
    if (plan.empty()) return false;
    if (procRoot == "/proc" && sysconf(_SC_NPROCESSORS_CONF) >= 8) {
        for (const auto& kv : plan) {
            cpu_set_t set;
            CPU_ZERO(&set);
            for (int c : kv.second) CPU_SET(c, &set);
            sched_setaffinity(static_cast<pid_t>(kv.first), sizeof(set), &set);
        }

        // Extract SteamAppId=<id> from target scene process environ so sibling Proton/Wine helpers
        // move off Prime CPU 7 + 3.15 GHz A720 render cores, and apply/clear uclamp_min cleanly.
        std::string targetAppEnv;
        std::string sceneEnv;
        if (readFile(joinPath(procRoot, strfmt("%u/environ", pid)), sceneEnv, 128u << 10)) {
            size_t pos = 0;
            while (pos < sceneEnv.size()) {
                size_t nul = sceneEnv.find('\0', pos);
                if (nul == std::string::npos) nul = sceneEnv.size();
                if (nul > pos + 11 && sceneEnv.compare(pos, 11, "SteamAppId=") == 0) {
                    targetAppEnv = sceneEnv.substr(pos, nul - pos);
                    break;
                }
                pos = nul + 1;
            }
        }
#if defined(__linux__) && defined(SYS_sched_setattr)
        {
            struct SfSchedAttr {
                uint32_t size;
                uint32_t sched_policy;
                uint64_t sched_flags;
                int32_t  sched_nice;
                uint32_t sched_priority;
                uint64_t sched_runtime;
                uint64_t sched_deadline;
                uint64_t sched_period;
                uint32_t sched_util_min;
                uint32_t sched_util_max;
            } attr = {};
            static_assert(sizeof(SfSchedAttr) == 56, "Linux sched_attr ABI");
            attr.size = sizeof(attr);
            attr.sched_flags = 0x08ull | 0x10ull | 0x20ull;  // KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MIN
            if (enable) {
                attr.sched_util_min = 960u;
                (void)syscall(SYS_sched_setattr, static_cast<pid_t>(pid), &attr, 0u);
                for (const auto& kv : plan) {
                    if (kv.first != pid && kv.second.size() <= 3u) {
                        // Primary RenderWorker (`fastPool` <= 3 cores): keep 3.15 GHz A720 cluster hot across frame waits
                        (void)syscall(SYS_sched_setattr, static_cast<pid_t>(kv.first), &attr, 0u);
                    }
                }
            } else {
                attr.sched_util_min = 0u;
                for (const auto& kv : plan) {
                    (void)syscall(SYS_sched_setattr, static_cast<pid_t>(kv.first), &attr, 0u);
                }
            }
        }
#endif

        cpu_set_t helperSet;
        CPU_ZERO(&helperSet);
        if (enable) {
            // Isolate sibling Proton helpers (`wineserver`, `xalia.exe`, `steam.exe`) onto Cortex-A520 (CPU 0-1)
            // so they never contend with Prime CPU 7 OR A720 render/Job.Worker cores (CPU 2-6)!
            CPU_SET(0, &helperSet);
            CPU_SET(1, &helperSet);
        } else {
            for (int c = 0; c < 8; ++c) CPU_SET(c, &helperSet);
        }

        for (const std::string& pEntry : listDir(procRoot)) {
            long p = 0;
            if (!parseInt(pEntry, p) || p <= 0 || static_cast<uint32_t>(p) == pid) continue;
            std::string pComm;
            readFile(joinPath(procRoot, pEntry + "/comm"), pComm);
            pComm = trim(pComm);
            bool isSiblingHelper = (pComm == "wineserver");
            if (!isSiblingHelper && !targetAppEnv.empty()) {
                std::string pEnv;
                if (readFile(joinPath(procRoot, pEntry + "/environ"), pEnv, 128u << 10)) {
                    size_t pos = 0;
                    while (pos < pEnv.size()) {
                        size_t nul = pEnv.find('\0', pos);
                        if (nul == std::string::npos) nul = pEnv.size();
                        if (nul - pos == targetAppEnv.size() &&
                            pEnv.compare(pos, targetAppEnv.size(), targetAppEnv) == 0) {
                            isSiblingHelper = true;
                            break;
                        }
                        pos = nul + 1;
                    }
                }
            }
            if (!isSiblingHelper) continue;
            std::string pTaskDir = joinPath(procRoot, pEntry + "/task");
            if (isDir(pTaskDir)) {
                for (const std::string& tEntry : listDir(pTaskDir)) {
                    long ht = 0;
                    if (parseInt(tEntry, ht) && ht > 0) {
                        sched_setaffinity(static_cast<pid_t>(ht), sizeof(helperSet), &helperSet);
                    }
                }
            } else {
                sched_setaffinity(static_cast<pid_t>(p), sizeof(helperSet), &helperSet);
            }
        }
    }
    if (summary) {
        *summary = enable ? strfmt("Pinned %zu threads on PID %u (Prime CPU 7 + dedicated A720 cores)", plan.size(), pid)
                          : strfmt("Restored default 0-7 CPU affinity on PID %u (%zu threads)", pid, plan.size());
    }
    return true;
}

std::vector<GameInfo> discoverGames(const HudPaths& paths, const ProfilesDb& db) {
    // Pre-scan localconfig.vdf for per-app LastPlayed timestamps (often fresher than appmanifest_*.acf)
    std::map<uint32_t, uint64_t> lcfgLastPlayed;
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (isDir(userdataDir)) {
        for (const std::string& u : listDir(userdataDir)) {
            std::string lcfg;
            if (!readFile(joinPath(userdataDir, u + "/config/localconfig.vdf"), lcfg, 16u << 20)) continue;
            std::vector<std::string> toks = vdfTokens(lcfg);
            for (size_t i = 0; i + 2 < toks.size(); ++i) {
                long aid = 0;
                if (toks[i + 1] == "{" && parseInt(toks[i], aid) && aid > 0) {
                    int depth = 1;
                    for (size_t j = i + 2; j < toks.size() && depth > 0; ++j) {
                        if (toks[j] == "{") ++depth;
                        else if (toks[j] == "}") --depth;
                        else if (depth == 1 && toLower(toks[j]) == "lastplayed" && j + 1 < toks.size() &&
                                 toks[j + 1] != "{" && toks[j + 1] != "}") {
                            char* end = nullptr;
                            unsigned long long lp = std::strtoull(toks[j + 1].c_str(), &end, 10);
                            if (end && *end == '\0' && lp > 0ULL) {
                                uint32_t uaid = static_cast<uint32_t>(aid);
                                lcfgLastPlayed[uaid] = std::max(lcfgLastPlayed[uaid], static_cast<uint64_t>(lp));
                            }
                        }
                    }
                }
            }
        }
    }

    std::vector<GameInfo> games;
    for (const std::string& lib : steamLibraryRoots(paths.steamRoot)) {
        std::string steamapps = joinPath(lib, "steamapps");
        for (const std::string& f : listDir(steamapps)) {
            if (!startsWith(f, "appmanifest_") || !endsWith(f, ".acf")) continue;
            std::string text;
            AcfInfo acf;
            if (!readFile(joinPath(steamapps, f), text) || !parseAcf(text, acf)) continue;
            if (std::find(std::begin(kSkipRuntimeAppIds), std::end(kSkipRuntimeAppIds), acf.appid) !=
                std::end(kSkipRuntimeAppIds) || isSteamRuntimeToolName(acf.name))
                continue;
            if (std::any_of(games.begin(), games.end(), [&](const GameInfo& g) { return g.appid == acf.appid; }))
                continue;
            std::string idir = joinPath(joinPath(steamapps, "common"), acf.installDir);
            if (acf.installDir.empty() || !isDir(idir)) continue;
            GameInfo g;
            g.appid = acf.appid;
            g.name = acf.name;
            g.installDir = idir;
            g.runtime = detectRuntime(idir, &g.dualXrAndOvr);
            g.nativeVrRuntime = g.runtime;
            g.supportsHybridFlat = (g.runtime != GameRuntime::LeptonAndroid && g.runtime != GameRuntime::FlatTheater) &&
                                   db.supportsHybrid(acf.appid);
            g.engineProfile = detectEngineProfile(acf.appid, idir);
            g.launchOptions = db.lastKnownLaunchOptions(acf.appid);
            if (g.launchOptions.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos) {
                if (g.nativeVrRuntime != GameRuntime::FlatTheater && g.nativeVrRuntime != GameRuntime::LeptonAndroid) {
                    g.supportsHybridFlat = true;
                }
                g.runtime = GameRuntime::FlatTheater;
            } else if (g.supportsHybridFlat && db.preferredTargetMode(acf.appid) == "flat" &&
                       g.launchOptions.find("SF_VR_ENABLE_OPENXR=1") == std::string::npos &&
                       g.launchOptions.find("SF_VR_ENABLE_OPENVR=1") == std::string::npos) {
                g.runtime = GameRuntime::FlatTheater;
            }
            g.enabled = launchOptionsEnabled(g.launchOptions);
            g.cpuAffinity = db.cpuAffinity(acf.appid,
                                           g.runtime != GameRuntime::LeptonAndroid &&
                                               g.runtime != GameRuntime::FlatTheater);
            g.flatRes = db.flatRes(acf.appid, "1920x1080");
            g.favorite = db.favorite(acf.appid);
            uint64_t lp = std::max(acf.lastPlayed, db.lastPlayed(acf.appid));
            auto lit = lcfgLastPlayed.find(acf.appid);
            if (lit != lcfgLastPlayed.end()) lp = std::max(lp, lit->second);
            g.lastPlayed = lp;
            g.fdm = db.fdm(acf.appid, false);
            const bool hasSourceBoost = !findSourceBoostCfgDir(idir).empty();
            const bool hasBeatSaberBoost = (acf.appid == kBeatSaberAppId) && (g.runtime != GameRuntime::FlatTheater);
            g.supportsBoostCfg = hasSourceBoost || hasBeatSaberBoost;
            if (g.supportsBoostCfg) {
                GameBoostPreset onDisk = hasBeatSaberBoost
                                             ? detectBeatSaberBoostPresetOnDisk(paths.steamRoot, idir)
                                             : detectGameBoostPresetOnDisk(idir);
                g.boostPreset = db.gameBoostPreset(acf.appid, onDisk);
                if (hasBeatSaberBoost && g.boostPreset == GameBoostPreset::Quality) {
                    g.boostPreset = GameBoostPreset::Balanced;
                }
                // If boost files were removed externally, keep Off unless DB explicitly chose a preset
                if (onDisk == GameBoostPreset::Off && !db.hasGameBoost(acf.appid)) {
                    g.boostPreset = GameBoostPreset::Off;
                }
            }
            g.gameBoost = g.supportsBoostCfg && (g.boostPreset != GameBoostPreset::Off);
            readDiskSteamVrVideo(paths, acf.appid, g.targetPx, g.hz, &g.hasResOverride);
            games.push_back(std::move(g));
        }
    }
    sortLibraryGames(games);
    return games;
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime, bool cpuAffinity, bool gameBoost,
                               bool enableVkOpt, SfEngineProfile engineProfile, bool enableFdm, bool enableSceneVrs) {
    if (runtime == GameRuntime::LeptonAndroid) {
        const char* fdmPrefix = enableFdm
            ? "ENABLE_VULKAN_FDM_INJECTION_LAYER=1 LEPTON_ENV_ENABLE_VULKAN_FDM_INJECTION_LAYER=1 "
              "LEPTON_ENV_FDM_DEBUG=enable LEPTON_ENV_FOVE_LEVEL=med "
            : "ENABLE_VULKAN_FDM_INJECTION_LAYER=0 LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 LEPTON_ENV_FOVE_LEVEL=0 ";
        const char* cmdSuffix = enableFdm ? "%command%" : "env -u VK_INSTANCE_LAYERS %command%";
        return strfmt(
            "%sLEPTON_ENV_SF_VR_ENABLE_OPENXR=1 LEPTON_ENV_SF_VR_DAEMON_SOCK=%s "
            "LEPTON_ENV_SF_VR_LIVE_FILE=%s LEPTON_ENV_SF_VR_TELEMETRY_FILE=%s %s",
            fdmPrefix, paths.sockContainer().c_str(), paths.liveContainer(appid).c_str(),
            paths.telemetryContainer(appid).c_str(), cmdSuffix);
    }
    if (runtime == GameRuntime::FlatTheater) {
        const char* tasksetFlat = cpuAffinity ? "taskset -c 2-7 " : "";
        return strfmt(
            "SF_VR_ENABLE_FLAT_VRS=1 SF_VR_FLAT_APPID=%u SF_VR_FLAT_DIR=%s "
            "DXVK_CONFIG=\"dxgi.maxFrameLatency=1;d3d11.maxFrameLatency=1;d3d9.maxFrameLatency=1\" %s%%command%%",
            appid, paths.flatAppDirHost(appid).c_str(), tasksetFlat);
    }
    const char* tasksetPrefix = cpuAffinity ? "taskset -c 2-7 " : "";
    const char* protonTopoPrefix = cpuAffinity ? "PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7 " : "";
    const char* boostSuffix = (appid == kBeatSaberAppId)
                                  ? (gameBoost ? " --customSettings" : "")
                                  : (gameBoost ? " -nouserclip +exec sf_vr_boost.cfg" : "");
    const char* sceneVrsPart = enableSceneVrs ? " SF_VR_ENABLE_SCENE_VRS=1" : "";
    std::string engPart = (engineProfile != SF_ENGINE_GENERIC)
                              ? strfmt(" SF_VR_ENGINE_PROFILE=%s", sfEngineProfileLabel(engineProfile))
                              : std::string();
    if (runtime == GameRuntime::OpenVrLegacy) {
        std::string vkOptPart = enableVkOpt ? " SF_VR_ENABLE_VK_OPT=1" : "";
        const char* fexPrefix = (engineProfile == SF_ENGINE_SOURCE_DXVK9)
                                    ? "FEX_PROFILESTATS=0 "
                                    : "";
        return strfmt(
            "LD_PRELOAD=\"%s${LD_PRELOAD:+:$LD_PRELOAD}\" SF_VR_ENABLE_OPENVR=1%s%s%s DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "STEAM_LAUNCH_WRAPPER_FDM=0 SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s SF_VR_TELEMETRY_FILE=%s %s%s%s%%command%%%s",
            paths.openvrShimHost().c_str(), vkOptPart.c_str(), sceneVrsPart, engPart.c_str(), paths.sockHost().c_str(),
            paths.liveHost(appid).c_str(), paths.telemetryHost(appid).c_str(), fexPrefix, protonTopoPrefix,
            tasksetPrefix, boostSuffix);
    }
    const char* hostOxrFexPrefix = (cpuAffinity && (engineProfile == SF_ENGINE_UNITY || engineProfile == SF_ENGINE_SOURCE_DXVK9))
                                       ? "FEX_PROFILESTATS=0 "
                                       : "";
    return strfmt(
        "SF_VR_ENABLE_OPENXR=1%s%s DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0 STEAM_LAUNCH_WRAPPER_RPO=0 "
        "SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s SF_VR_TELEMETRY_FILE=%s %s%s%%command%%%s",
        sceneVrsPart, engPart.c_str(), paths.sockHost().c_str(), paths.liveHost(appid).c_str(), paths.telemetryHost(appid).c_str(),
        hostOxrFexPrefix, tasksetPrefix, boostSuffix);
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime, bool cpuAffinity, bool gameBoost) {
    SfEngineProfile prof = (appid == 658920u || gameBoost) ? SF_ENGINE_SOURCE_DXVK9 : SF_ENGINE_GENERIC;
    bool vkOpt = (runtime == GameRuntime::OpenVrLegacy) && (prof == SF_ENGINE_SOURCE_DXVK9);
    return buildLaunchOptions(paths, appid, runtime, cpuAffinity, gameBoost, vkOpt, prof, /*enableFdm=*/false);
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime) {
    return buildLaunchOptions(paths, appid, runtime, /*cpuAffinity=*/true, /*gameBoost=*/false);
}

bool launchOptionsEnabled(const std::string& opts) {
    return opts.find("SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
           opts.find("SF_VR_ENABLE_OPENVR=1") != std::string::npos ||
           opts.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos ||
           opts.find("LEPTON_ENV_SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
           opts.find("ENABLE_SF_VR_UPSCALE=1") != std::string::npos;
}

bool hasAnySrlLaunchMarker(const std::string& opts) {
    return launchOptionsEnabled(opts) ||
           opts.find("libsf_vr_openvr_upscale.so") != std::string::npos ||
           opts.find("sf_vr_boost.cfg") != std::string::npos ||
           opts.find("SF_VR_LIVE_FILE=") != std::string::npos ||
           opts.find("SF_VR_TELEMETRY_FILE=") != std::string::npos ||
           opts.find("SF_VR_FLAT_APPID=") != std::string::npos ||
           opts.find("SF_VR_FLAT_DIR=") != std::string::npos ||
           opts.find("dxgi.maxFrameLatency=1;d3d11.maxFrameLatency=1") != std::string::npos ||
           opts.find("SF_VR_ENGINE_PROFILE=") != std::string::npos ||
           opts.find("LEPTON_ENV_SF_VR_") != std::string::npos ||
           opts.find("LEPTON_ENV_FDM_DEBUG=") != std::string::npos ||
           opts.find("FEX_PROFILESTATS=0") != std::string::npos ||
           opts.find("PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7") != std::string::npos;
}

std::string stripSrlLaunchOptions(const std::string& opts) {
    if (trim(opts).empty()) return "";
    // Tokenize respecting double quotes
    std::vector<std::string> toks;
    size_t i = 0, n = opts.size();
    while (i < n) {
        while (i < n && (opts[i] == ' ' || opts[i] == '\t')) ++i;
        if (i >= n) break;
        size_t start = i;
        bool inQ = false;
        while (i < n && (inQ || (opts[i] != ' ' && opts[i] != '\t'))) {
            if (opts[i] == '"') inQ = !inQ;
            ++i;
        }
        toks.push_back(opts.substr(start, i - start));
    }
    std::vector<std::string> kept;
    for (size_t k = 0; k < toks.size(); ++k) {
        const std::string& t = toks[k];
        if (startsWith(t, "SF_VR_") || startsWith(t, "LEPTON_ENV_SF_VR_") ||
            startsWith(t, "ENABLE_SF_VR_UPSCALE=") ||
            startsWith(t, "ENABLE_VULKAN_FDM_INJECTION_LAYER=") ||
            startsWith(t, "DISABLE_VULKAN_FDM_INJECTION_LAYER=") ||
            startsWith(t, "LEPTON_ENV_ENABLE_VULKAN_FDM_INJECTION_LAYER=") ||
            startsWith(t, "LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=") ||
            startsWith(t, "LEPTON_ENV_FDM_DEBUG=") ||
            startsWith(t, "LEPTON_ENV_FOVE_LEVEL=") ||
            t == "STEAM_LAUNCH_WRAPPER_FDM=0" ||
            t == "STEAM_LAUNCH_WRAPPER_RPO=0" ||
            t == "FEX_PROFILESTATS=0" ||
            t == "PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7" ||
            t == "DXVK_CONFIG=\"dxgi.maxFrameLatency=1;d3d11.maxFrameLatency=1;d3d9.maxFrameLatency=1\"" ||
            t == "-nouserclip" ||
            t == "--customSettings") {
            continue;
        }
        if (startsWith(t, "LD_PRELOAD=") && t.find("libsf_vr_openvr_upscale.so") != std::string::npos) {
            continue;
        }
        if (t == "taskset" && k + 2 < toks.size() && toks[k + 1] == "-c" && toks[k + 2] == "2-7") {
            k += 2;
            continue;
        }
        if (t == "env" && k + 2 < toks.size() && toks[k + 1] == "-u" && toks[k + 2] == "VK_INSTANCE_LAYERS") {
            k += 2;
            continue;
        }
        if (t == "+exec" && k + 1 < toks.size() && toks[k + 1] == "sf_vr_boost.cfg") {
            k += 1;
            continue;
        }
        kept.push_back(t);
    }
    if (kept.empty() || (kept.size() == 1 && kept[0] == "%command%")) return "";
    std::string out;
    for (size_t k = 0; k < kept.size(); ++k) {
        if (k) out += ' ';
        out += kept[k];
    }
    return out;
}

namespace {
std::string escapeVdfString(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

// Finds exact byte spans of quoted tokens & braces in Valve KeyValues text for surgical value edits.
struct VdfSpan {
    std::string val;
    size_t quoteStart = 0; // index of opening '"' (or '{' / '}')
    size_t quoteEnd = 0;   // index one past closing '"'
    bool isBrace = false;
};

std::vector<VdfSpan> vdfSpans(const std::string& text) {
    std::vector<VdfSpan> out;
    size_t i = 0, n = text.size();
    while (i < n) {
        char c = text[i];
        if (c == '/' && i + 1 < n && text[i + 1] == '/') {
            while (i < n && text[i] != '\n') ++i;
            continue;
        }
        if (c == '"') {
            size_t qs = i++;
            std::string tok;
            while (i < n && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < n) {
                    char e = text[i + 1];
                    tok += (e == 'n') ? '\n' : (e == 't') ? '\t' : e;
                    i += 2;
                    continue;
                }
                tok += text[i++];
            }
            if (i < n && text[i] == '"') ++i;
            out.push_back(VdfSpan{std::move(tok), qs, i, false});
        } else if (c == '{' || c == '}') {
            out.push_back(VdfSpan{std::string(1, c), i, i + 1, true});
            ++i;
        } else {
            ++i;
        }
    }
    return out;
}
}  // namespace

bool restoreDiskLocalConfigLaunchOptions(const HudPaths& paths, uint32_t appid, const std::string& origOpts) {
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (!appid || !isDir(userdataDir)) return false;
    std::string appStr = strfmt("%u", appid);
    bool updatedAny = false;
    for (const std::string& u : listDir(userdataDir)) {
        std::string lcfgPath = joinPath(userdataDir, u + "/config/localconfig.vdf");
        std::string lcfg;
        if (!readFile(lcfgPath, lcfg, 16u << 20)) continue;
        std::vector<VdfSpan> spans = vdfSpans(lcfg);
        bool modified = false;
        // Walk backwards if multiple matches exist so byte offsets stay valid
        std::vector<std::pair<size_t, size_t>> edits;
        for (size_t i = 0; i + 2 < spans.size(); ++i) {
            if (!spans[i].isBrace && spans[i].val == appStr && spans[i + 1].isBrace && spans[i + 1].val == "{") {
                int depth = 1;
                for (size_t j = i + 2; j < spans.size() && depth > 0; ++j) {
                    if (spans[j].isBrace && spans[j].val == "{") ++depth;
                    else if (spans[j].isBrace && spans[j].val == "}") --depth;
                    else if (depth == 1 && !spans[j].isBrace && toLower(spans[j].val) == "launchoptions" &&
                             j + 1 < spans.size() && !spans[j + 1].isBrace) {
                        if (spans[j + 1].val != origOpts) {
                            edits.emplace_back(spans[j + 1].quoteStart, spans[j + 1].quoteEnd);
                        }
                    }
                }
            }
        }
        std::string replacement = "\"" + escapeVdfString(origOpts) + "\"";
        for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
            lcfg.replace(it->first, it->second - it->first, replacement);
            modified = true;
        }
        if (modified && writeFileAtomic(lcfgPath, lcfg, 0644)) {
            updatedAny = true;
        }
    }
    return updatedAny;
}

bool restoreDiskLocalConfigFlatRes(const HudPaths& paths, uint32_t appid, const std::string& origRes) {
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (!appid || !isDir(userdataDir)) return false;
    std::string appStr = strfmt("%u", appid);
    std::string target = origRes.empty() ? "Default" : origRes;
    bool updatedAny = false;
    for (const std::string& u : listDir(userdataDir)) {
        std::string lcfgPath = joinPath(userdataDir, u + "/config/localconfig.vdf");
        std::string lcfg;
        if (!readFile(lcfgPath, lcfg, 16u << 20)) continue;
        std::vector<VdfSpan> spans = vdfSpans(lcfg);
        std::vector<std::pair<size_t, size_t>> edits;
        for (size_t i = 0; i + 2 < spans.size(); ++i) {
            if (!spans[i].isBrace && spans[i].val == appStr && spans[i + 1].isBrace && spans[i + 1].val == "{") {
                int depth = 1;
                for (size_t j = i + 2; j < spans.size() && depth > 0; ++j) {
                    if (spans[j].isBrace && spans[j].val == "{") ++depth;
                    else if (spans[j].isBrace && spans[j].val == "}") --depth;
                    else if (depth == 1 && !spans[j].isBrace && toLower(spans[j].val) == "resolutionoverride2" &&
                             j + 1 < spans.size() && !spans[j + 1].isBrace) {
                        if (spans[j + 1].val != target) {
                            edits.emplace_back(spans[j + 1].quoteStart, spans[j + 1].quoteEnd);
                        }
                    }
                }
            }
        }
        if (!edits.empty()) {
            std::string repl = "\"" + escapeVdfString(target) + "\"";
            for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
                lcfg.replace(it->first, it->second - it->first, repl);
            }
            if (writeFileAtomic(lcfgPath, lcfg, 0644)) updatedAny = true;
        }
    }
    return updatedAny;
}

bool verifyAppStockState(const HudPaths& paths, uint32_t appid, std::string& report) {
    std::vector<std::string> issues;
    ProfilesDb db(paths.profilesJson());
    db.load();

    auto hasOrphanedTuningVars = [](const std::string& s) {
        return hasAnySrlLaunchMarker(s) ||
               s.find("FEX_MAXINST=") != std::string::npos ||
               s.find("FEX_PROFILESTATS=") != std::string::npos ||
               s.find("PROTON_NO_NTSYNC=") != std::string::npos ||
               s.find("PROTON_CPU_TOPOLOGY=") != std::string::npos;
    };

    std::string lo = db.lastKnownLaunchOptions(appid);
    if (launchOptionsEnabled(lo) || hasOrphanedTuningVars(lo)) {
        issues.push_back("LaunchOptions still contain SRL/FEX/Proton markers");
    }
    if (db.hasStockVideo(appid)) {
        issues.push_back("unrestored SteamVR resolutionOverride/preferredRefreshRate/sharpeningOverride in toolkit_profiles.json");
    }

    // Check localconfig.vdf files under userdata/*/config/localconfig.vdf if present
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (isDir(userdataDir)) {
        for (const std::string& u : listDir(userdataDir)) {
            std::string lcfg;
            if (readFile(joinPath(userdataDir, u + "/config/localconfig.vdf"), lcfg, 16u << 20)) {
                std::vector<std::string> toks = vdfTokens(lcfg);
                std::string appStr = strfmt("%u", appid);
                for (size_t i = 0; i + 2 < toks.size(); ++i) {
                    if (toks[i] == appStr && toks[i + 1] == "{") {
                        int depth = 1;
                        for (size_t j = i + 2; j < toks.size() && depth > 0; ++j) {
                            if (toks[j] == "{") ++depth;
                            else if (toks[j] == "}") --depth;
                            else if (depth == 1 && toLower(toks[j]) == "launchoptions" && j + 1 < toks.size()) {
                                if (launchOptionsEnabled(toks[j + 1]) ||
                                    hasOrphanedTuningVars(toks[j + 1]) ||
                                    toks[j + 1].find("sf_vr_boost.cfg") != std::string::npos ||
                                    toks[j + 1].find("libsf_vr_openvr_upscale.so") != std::string::npos) {
                                    issues.push_back("localconfig.vdf LaunchOptions modified: " + toks[j + 1]);
                                }
                            } else if (depth == 1 && toLower(toks[j]) == "resolutionoverride2" && j + 1 < toks.size() &&
                                       db.hasOrigFlatRes(appid) && toks[j + 1] != db.origFlatRes(appid)) {
                                issues.push_back("localconfig.vdf ResolutionOverride2 modified: " + toks[j + 1]);
                            }
                        }
                    }
                }
            }
        }
    }

    // Check compositor_lease.bin and theater_compositor_lease.bin are not actively targeting this appid
    std::string leaseBytes;
    if (readFile(paths.compositorLeaseHost(), leaseBytes, 256) && leaseBytes.size() == sizeof(SfCompositorLeasePacket)) {
        SfCompositorLeasePacket pkt = {};
        std::memcpy(&pkt, leaseBytes.data(), sizeof(pkt));
        if (sfEvaluateCompositorLease(pkt, hudMonoNs()) != 0u && pkt.activeAppId == appid) {
            issues.push_back("compositor_lease.bin is still active for this AppID");
        }
    }
    std::string thLeaseBytes;
    if (readFile(paths.theaterCompositorLeaseHost(), thLeaseBytes, 256) &&
        thLeaseBytes.size() == sizeof(SfTheaterCompositorLeasePacket)) {
        SfTheaterCompositorLeasePacket tpkt = {};
        std::memcpy(&tpkt, thLeaseBytes.data(), sizeof(tpkt));
        if (sfEvaluateTheaterCompositorLease(tpkt, hudMonoNs()) != 0u && tpkt.activeAppId == appid) {
            issues.push_back("theater_compositor_lease.bin is still active for this AppID");
        }
    }

    // Check flat theater session lease/gaze packet is not active for this appid
    std::string flatDir = paths.flatAppDirHost(appid);
    if (isDir(flatDir)) {
        for (const std::string& f : listDir(flatDir)) {
            if (startsWith(f, "gaze_") && endsWith(f, ".bin")) {
                std::string gbytes;
                if (readFile(joinPath(flatDir, f), gbytes, 512) && gbytes.size() >= 64) {
                    uint32_t magic = 0u, flags = 0u;
                    uint64_t sampleNs = 0ULL;
                    std::memcpy(&magic, gbytes.data() + 0, 4);
                    std::memcpy(&sampleNs, gbytes.data() + 24, 8);
                    std::memcpy(&flags, gbytes.data() + 36, 4);
                    uint64_t nowNs = hudMonoNs();
                    if (magic == 0x53465447u && (flags & 1u) != 0u &&
                        sampleNs <= nowNs + 250000000ULL && (nowNs < sampleNs || (nowNs - sampleNs) < 2500000000ULL)) {
                        issues.push_back("active flat theater VRS gaze lease in " + f);
                    }
                }
            }
        }
    }

    // Check game directory / Proton prefix for Source boost or Beat Saber settings backups
    std::string matchedInstallDir;
    for (const GameInfo& g : discoverGames(paths, db)) {
        if (g.appid != appid) continue;
        matchedInstallDir = g.installDir;
        std::string srcLeft = verifySourceInstallDirStock(g.installDir);
        if (!srcLeft.empty()) issues.push_back(srcLeft);
    }
    if (appid == kBeatSaberAppId) {
        std::string bsLeft = verifyBeatSaberSettingsStock(paths.steamRoot, matchedInstallDir);
        if (!bsLeft.empty()) issues.push_back(bsLeft);
    }

    if (issues.empty()) {
        report = strfmt("PASS: AppID %u verified 100%% stock (LaunchOptions clean, compositor lease inactive, game files clean)\n",
                        appid);
        return true;
    }
    report = strfmt("FAIL: AppID %u has %zu non-stock item(s):\n", appid, issues.size());
    for (const std::string& it : issues) report += "  - " + it + "\n";
    return false;
}

// ---------------------------------------------------------------------------------------------
// Layer staging

StageResult ensureLayersStaged(const HudPaths& paths) {
    StageResult r;
    std::string shared = paths.sharedHost();
    mkdirs(shared, 0755);
    chmod(shared.c_str(), 01777);

    std::string androidSrc = joinPath(paths.layerBuildDir, std::string("android/") + kLayerSoName);
    std::string androidLibDir = joinPath(paths.steamRoot, "androidarm64");
    if (isFile(androidSrc) && isDir(androidLibDir)) {
        std::string err;
        if (!copyFileAtomic(androidSrc, joinPath(androidLibDir, kLayerSoName), 0755, &err)) {
            r.error = err;
            return r;
        }
        Json layer = Json::object();
        layer.set("name", Json::string("XR_APILAYER_SF_vr_upscale"));
        layer.set("library_path", Json::string(std::string("/system/lib64/") + kLayerSoName));
        layer.set("api_version", Json::string("1.1"));
        layer.set("implementation_version", Json::string("1"));
        layer.set("description", Json::string("Steam Frame zero-copy Hexagon v75 CDSP stereo VR super-resolution layer"));
        layer.set("_enable_environment", Json::string("SF_VR_ENABLE_OPENXR"));
        layer.set("disable_environment", Json::string("SF_VR_DISABLE_OPENXR"));
        Json manifest = Json::object();
        manifest.set("file_format_version", Json::string("1.0.0"));
        manifest.set("api_layer", layer);
        std::string text = manifest.dump(2) + "\n";
        writeFileAtomic(joinPath(shared, kLayerManifestName), text, 0644);
        std::string leptonRoot = joinPath(paths.steamRoot, "steamapps/common/Lepton");
        if (isDir(leptonRoot)) {
            writeFileAtomic(joinPath(leptonRoot, std::string("images/rootfs_overlay/vendor/etc/openxr/1/api_layers/implicit.d/") +
                                                     kLayerManifestName),
                            text, 0644);
        }
        if (!isFile(paths.liveHost(0))) {
            LiveConfig def;
            def.compare = "bilinear";
            def.roi = 384;
            def.renderPx = 0;
            writeLiveConfigs(paths, 0, def, nullptr);
        }
        writeFileAtomic(joinPath(shared, "launch_options.txt"), buildLaunchOptions(paths, 0, GameRuntime::LeptonAndroid) + "\n",
                        0644);
        r.androidBionic = true;
    }

    std::string hostSo = joinPath(paths.layerBuildDir, kLayerSoName);
    if (isFile(hostSo)) {
        Json layer = Json::object();
        layer.set("name", Json::string("XR_APILAYER_SF_vr_upscale"));
        layer.set("library_path", Json::string(realPath(hostSo)));
        layer.set("api_version", Json::string("1.1"));
        layer.set("implementation_version", Json::string("1"));
        layer.set("description", Json::string("Steam Frame OpenXR Toolkit layer (Host/Proton Vulkan)"));
        layer.set("enable_environment", Json::string("SF_VR_ENABLE_OPENXR"));
        layer.set("disable_environment", Json::string("SF_VR_DISABLE_OPENXR"));
        Json manifest = Json::object();
        manifest.set("file_format_version", Json::string("1.0.0"));
        manifest.set("api_layer", layer);
        std::string err;
        if (!writeFileAtomic(paths.hostImplicitManifest(), manifest.dump(2) + "\n", 0644, &err)) {
            r.error = err;
            return r;
        }
        r.hostGlibc = true;
    }

    std::string openvrSrc = joinPath(paths.layerBuildDir, kOpenVrShimSoName);
    if (isFile(openvrSrc)) {
        std::string err;
        if (!copyFileAtomic(openvrSrc, paths.openvrShimHost(), 0755, &err)) {
            r.error = err;
            return r;
        }
        r.openvrShim = true;
    } else if (isFile(paths.openvrShimHost())) {
        r.openvrShim = true;
    }

    std::string vkSrc = joinPath(paths.layerBuildDir, kVkMsrtssSoName);
    if (isFile(vkSrc)) {
        std::string err;
        if (!copyFileAtomic(vkSrc, paths.vkMsrtssSoHost(), 0755, &err)) {
            r.error = err;
            return r;
        }
        Json funcs = Json::object();
        funcs.set("vkGetInstanceProcAddr", Json::string("sf_msrtss_GetInstanceProcAddr"));
        funcs.set("vkGetDeviceProcAddr", Json::string("sf_msrtss_GetDeviceProcAddr"));
        Json disEnv = Json::object();
        disEnv.set("SF_VR_DISABLE_VK_OPT", Json::string("1"));
        Json enEnv = Json::object();
        enEnv.set("SF_VR_ENABLE_VK_OPT", Json::string("1"));
        Json vkLayer = Json::object();
        vkLayer.set("name", Json::string("VK_LAYER_SF_vr_msrtss"));
        vkLayer.set("type", Json::string("GLOBAL"));
        vkLayer.set("library_path", Json::string(paths.vkMsrtssSoHost()));
        vkLayer.set("api_version", Json::string("1.3.268"));
        vkLayer.set("implementation_version", Json::string("1"));
        vkLayer.set("description", Json::string("Steam Frame Adreno GMEM Tile MSRTSS & SPIR-V AlphaSS Layer"));
        vkLayer.set("disable_environment", disEnv);
        vkLayer.set("enable_environment", enEnv);
        vkLayer.set("functions", funcs);
        Json vkManifest = Json::object();
        vkManifest.set("file_format_version", Json::string("1.0.0"));
        vkManifest.set("layer", vkLayer);
        if (!writeFileAtomic(paths.hostVulkanImplicitManifest(), vkManifest.dump(2) + "\n", 0644, &err)) {
            r.error = err;
            return r;
        }
        r.vulkanLayer = true;
    } else if (isFile(paths.vkMsrtssSoHost())) {
        r.vulkanLayer = true;
    }

    std::string vkCompSrc = joinPath(paths.layerBuildDir, kVkCompositorSoName);
    if (isFile(vkCompSrc)) {
        std::string err;
        if (!copyFileAtomic(vkCompSrc, paths.vkCompositorSoHost(), 0755, &err)) {
            r.error = err;
            return r;
        }
        Json funcs = Json::object();
        funcs.set("vkGetInstanceProcAddr", Json::string("sf_comp_GetInstanceProcAddr"));
        funcs.set("vkGetDeviceProcAddr", Json::string("sf_comp_GetDeviceProcAddr"));
        Json disEnv = Json::object();
        disEnv.set("DISABLE_SF_VR_COMPOSITOR", Json::string("1"));
        disEnv.set("SF_VR_ENABLE_OPENXR", Json::string("1"));
        disEnv.set("SF_VR_ENABLE_OPENVR", Json::string("1"));
        disEnv.set("SF_VR_ENABLE_VK_OPT", Json::string("1"));
        Json vkLayer = Json::object();
        vkLayer.set("name", Json::string("VK_LAYER_SF_vr_compositor"));
        vkLayer.set("type", Json::string("GLOBAL"));
        vkLayer.set("library_path", Json::string(paths.vkCompositorSoHost()));
        vkLayer.set("api_version", Json::string("1.3.268"));
        vkLayer.set("implementation_version", Json::string("1"));
        vkLayer.set("description", Json::string("Steam Frame Phase 4 Compositor-Fused Calm SGSRv1 + Ridge FXAA Layer"));
        vkLayer.set("disable_environment", disEnv);
        vkLayer.set("functions", funcs);
        Json vkManifest = Json::object();
        vkManifest.set("file_format_version", Json::string("1.0.0"));
        vkManifest.set("layer", vkLayer);
        if (!writeFileAtomic(paths.hostVulkanCompositorManifest(), vkManifest.dump(2) + "\n", 0644, &err)) {
            r.error = err;
            return r;
        }
        r.compositorLayer = true;
    } else if (isFile(paths.vkCompositorSoHost())) {
        r.compositorLayer = true;
    }

    std::string vkFlatSrc = joinPath(paths.layerBuildDir, kVkFlatVrsSoName);
    if (isFile(vkFlatSrc)) {
        std::string err;
        if (!copyFileAtomic(vkFlatSrc, paths.vkFlatVrsSoHost(), 0755, &err)) {
            r.error = err;
            return r;
        }
        Json funcs = Json::object();
        funcs.set("vkGetInstanceProcAddr", Json::string("sf_flat_GetInstanceProcAddr"));
        funcs.set("vkGetDeviceProcAddr", Json::string("sf_flat_GetDeviceProcAddr"));
        Json disEnv = Json::object();
        disEnv.set("SF_VR_DISABLE_FLAT_VRS", Json::string("1"));
        disEnv.set("SF_VR_ENABLE_OPENXR", Json::string("1"));
        disEnv.set("SF_VR_ENABLE_OPENVR", Json::string("1"));
        Json enEnv = Json::object();
        enEnv.set("SF_VR_ENABLE_FLAT_VRS", Json::string("1"));
        Json vkLayer = Json::object();
        vkLayer.set("name", Json::string("VK_LAYER_SF_vr_flat_vrs"));
        vkLayer.set("type", Json::string("GLOBAL"));
        vkLayer.set("library_path", Json::string(paths.vkFlatVrsSoHost()));
        vkLayer.set("api_version", Json::string("1.3.268"));
        vkLayer.set("implementation_version", Json::string("1"));
        vkLayer.set("description", Json::string("Steam Frame Theater Eye-Tracked Foveated Rendering Layer"));
        vkLayer.set("enable_environment", enEnv);
        vkLayer.set("disable_environment", disEnv);
        vkLayer.set("functions", funcs);
        Json vkManifest = Json::object();
        vkManifest.set("file_format_version", Json::string("1.0.0"));
        vkManifest.set("layer", vkLayer);
        if (!writeFileAtomic(paths.hostVulkanFlatManifest(), vkManifest.dump(2) + "\n", 0644, &err)) {
            r.error = err;
            return r;
        }
        Json scDisEnv = Json::object();
        scDisEnv.set("SF_VR_DISABLE_SCENE_VRS", Json::string("1"));
        scDisEnv.set("SF_VR_ENABLE_FLAT_VRS", Json::string("1"));
        Json scEnEnv = Json::object();
        scEnEnv.set("SF_VR_ENABLE_SCENE_VRS", Json::string("1"));
        Json scLayer = Json::object();
        scLayer.set("name", Json::string("VK_LAYER_SF_vr_scene_vrs"));
        scLayer.set("type", Json::string("GLOBAL"));
        scLayer.set("library_path", Json::string(paths.vkFlatVrsSoHost()));
        scLayer.set("api_version", Json::string("1.3.268"));
        scLayer.set("implementation_version", Json::string("1"));
        scLayer.set("description", Json::string("Steam Frame Stereo VR Eye-Tracked Scene Variable Rate Shading Layer"));
        scLayer.set("enable_environment", scEnEnv);
        scLayer.set("disable_environment", scDisEnv);
        scLayer.set("functions", funcs);
        Json scManifest = Json::object();
        scManifest.set("file_format_version", Json::string("1.0.0"));
        scManifest.set("layer", scLayer);
        if (!writeFileAtomic(paths.hostVulkanSceneVrsManifest(), scManifest.dump(2) + "\n", 0644, &err)) {
            r.error = err;
            return r;
        }
        r.flatVrsLayer = true;
    } else if (isFile(paths.vkFlatVrsSoHost())) {
        r.flatVrsLayer = true;
    }
    return r;
}

// ---------------------------------------------------------------------------------------------
// Telemetry

bool parseLayerTelemetry(const std::string& text, LayerTelemetry& t) {
    Json j;
    if (!Json::parse(text, j) || !j.isObject()) return false;
    t.valid = true;
    t.mode = j.get("mode").asString();
    t.compare = j.get("compare").asString();
    t.roi = static_cast<int>(j.get("roi_low_px").asNumber());
    t.sharpness = j.get("sharpness").asNumber();
    t.hud = j.get("hud").asBool();
    t.npu = j.get("npu_connected").asBool();
    t.glesDirect = j.get("gles_direct").asBool();
    t.vkDirect = j.get("vk_direct").asBool();
    t.renderScale = j.get("render_scale").asNumber();
    t.appW = static_cast<uint32_t>(j.get("app_eye").at(0).asNumber());
    t.appH = static_cast<uint32_t>(j.get("app_eye").at(1).asNumber());
    t.outW = static_cast<uint32_t>(j.get("compositor_eye").at(0).asNumber());
    t.outH = static_cast<uint32_t>(j.get("compositor_eye").at(1).asNumber());
    t.fps = j.get("fps").asNumber();
    t.frames = j.get("frames").asNumber();
    t.lastEndframeMs = j.get("last_endframe_ms").asNumber();
    t.lastCdspMs = j.get("last_cdsp_ms").asNumber();
    return true;
}

LayerTelemetry readLayerTelemetry(const HudPaths& paths, uint32_t appid) {
    LayerTelemetry t;
    std::string chosen;
    double chosenMtime = -1.0;
    if (appid) {
        std::string p = paths.telemetryHost(appid);
        double m = fileMtime(p);
        if (m > 0 && wallSec() - m < 5.0) {
            chosen = p;
            chosenMtime = m;
        }
    }
    if (chosen.empty()) {
        std::string dir = paths.sharedHost();
        for (const std::string& f : listDir(dir)) {
            if (!startsWith(f, "telemetry") || !endsWith(f, ".json")) continue;
            std::string p = joinPath(dir, f);
            double m = fileMtime(p);
            if (m > chosenMtime) {
                chosen = p;
                chosenMtime = m;
            }
        }
    }
    std::string text;
    if (chosen.empty() || !readFile(chosen, text, 64 << 10) || !parseLayerTelemetry(text, t)) return LayerTelemetry();
    t.ageSec = std::max(0.0, wallSec() - chosenMtime);
    t.source = baseName(chosen);
    return t;
}

std::string backendLabel(const LayerTelemetry& t, double staleSec) {
    if (!t.valid || t.ageSec > staleSec) return "Stock";
    if (t.npu && (t.mode == "npu" || t.mode == "split")) return "Hexagon NPU";
    if (t.glesDirect) return "Direct GLES 3.2";
    if (t.vkDirect) return "Direct Vulkan";
    return "Layer GPU";
}

namespace {
bool readSysNumber(const std::string& root, const char* path, double& out) {
    std::string text;
    if (!readFile(root + path, text, 256)) return false;
    return parseDouble(text, out);
}
double sumRails(const std::string& root, std::initializer_list<const char*> rails, double scale) {
    double total = 0.0;
    for (const char* r : rails) {
        double v = 0.0;
        if (!readSysNumber(root, r, v)) return NAN;
        total += v;
    }
    return total * scale;
}
}  // namespace

HwTelemetry readHwTelemetry(const std::string& root) {
    HwTelemetry h;
    // Dynamically resolve hwmon directories once per sysfsRoot by sensor `name` (survives kernel renumbering
    // without rescanning 50+ /sys/class/hwmon/* entries on every HUD tick), falling back to Steam Frame's
    // canonical hwmon51/52/53/29/50 paths for synthetic unit-test trees.
    static std::mutex cacheMu;
    static std::string cachedRoot = "\x01";
    static std::string cachedFanPath, cachedGpuTempPath;
    std::string fanPath, gpuTempPath;
    {
        std::lock_guard<std::mutex> lk(cacheMu);
        if (cachedRoot == root) {
            fanPath = cachedFanPath;
            gpuTempPath = cachedGpuTempPath;
        } else {
            std::string hwmonBase = root + "/sys/class/hwmon";
            if (isDir(hwmonBase)) {
                for (const std::string& entry : listDir(hwmonBase)) {
                    if (!startsWith(entry, "hwmon")) continue;
                    std::string nm;
                    if (!readFile(hwmonBase + "/" + entry + "/name", nm, 128)) continue;
                    nm = toLower(trim(nm));
                    if (fanPath.empty() &&
                        (nm.find("fan") != std::string::npos || nm.find("pwm") != std::string::npos) &&
                        isFile(hwmonBase + "/" + entry + "/fan1_input")) {
                        fanPath = "/sys/class/hwmon/" + entry + "/fan1_input";
                    }
                    if (gpuTempPath.empty() &&
                        (nm.find("gpu") != std::string::npos || nm.find("gpuss") != std::string::npos) &&
                        isFile(hwmonBase + "/" + entry + "/temp1_input")) {
                        gpuTempPath = "/sys/class/hwmon/" + entry + "/temp1_input";
                    }
                }
            }
            cachedRoot = root;
            cachedFanPath = fanPath;
            cachedGpuTempPath = gpuTempPath;
        }
    }

    // MAX34417 micro-watt rails on Steam Frame
    h.totalW = sumRails(root, {"/sys/class/hwmon/hwmon53/power1_input"}, 1e-6);
    h.gpuW = sumRails(root, {"/sys/class/hwmon/hwmon52/power1_input"}, 1e-6);
    h.cpuW = sumRails(root,
                      {"/sys/class/hwmon/hwmon51/power1_input", "/sys/class/hwmon/hwmon51/power2_input",
                       "/sys/class/hwmon/hwmon51/power3_input"},
                      1e-6);
    h.npuW = sumRails(root, {"/sys/class/hwmon/hwmon51/power4_input", "/sys/class/hwmon/hwmon52/power2_input"}, 1e-6);
    h.memW = sumRails(root,
                      {"/sys/class/hwmon/hwmon53/power2_input", "/sys/class/hwmon/hwmon53/power3_input",
                       "/sys/class/hwmon/hwmon53/power4_input"},
                      1e-6);
    double v = 0.0;
    if (readSysNumber(root, "/sys/class/devfreq/3d00000.gpu/cur_freq", v)) h.gpuMhz = std::floor(v / 1e6);
    const char* gt = gpuTempPath.empty() ? "/sys/class/hwmon/hwmon29/temp1_input" : gpuTempPath.c_str();
    if (readSysNumber(root, gt, v)) h.gpuTempC = v / 1000.0;
    const char* fn = fanPath.empty() ? "/sys/class/hwmon/hwmon50/fan1_input" : fanPath.c_str();
    if (readSysNumber(root, fn, v)) h.fanRpm = v;
    return h;
}

CompositorRates computeRates(const CompositorSample& prev, const CompositorSample& cur) {
    CompositorRates r;
    if (!cur.valid) return r;
    r.gpuMs = cur.gpuMs;
    r.droppedTotal = cur.dropped;
    double dt = (cur.tMs - prev.tMs) * 1e-3;
    if (!prev.valid || prev.pid != cur.pid || dt <= 0.05 || cur.submits < prev.submits ||
        cur.reprojected < prev.reprojected || cur.dropped < prev.dropped)
        return r;
    r.valid = true;
    r.appFps = static_cast<double>(cur.submits - prev.submits) / dt;
    r.presentFps = (cur.presents >= prev.presents) ? static_cast<double>(cur.presents - prev.presents) / dt : 0.0;
    r.reprojFps = static_cast<double>(cur.reprojected - prev.reprojected) / dt;
    r.droppedPerSec = static_cast<double>(cur.dropped - prev.dropped) / dt;
    return r;
}

uint32_t appIdFromAppKey(const std::string& key) {
    static const std::string prefix = "steam.app.";
    long v = 0;
    if (!startsWith(key, prefix) || !parseInt(key.substr(prefix.size()), v) || v <= 0) return 0;
    return static_cast<uint32_t>(v);
}

}  // namespace sfhud
