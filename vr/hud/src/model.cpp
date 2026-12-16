#include "model.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include "util.h"

namespace sfhud {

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
    return m == "sgsr1_split" || m == "sgsr2_split" || m == "fgpu_split" || m == "split";
}

bool validateLiveConfig(const LiveConfig& c, std::string* err) {
    auto bad = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!isValidMode(c.mode))
        return bad("mode must be one of sgsr1/sgsr2/fgpu/sgsr1_split/sgsr2_split/fgpu_split/gpu/bilinear/nearest/npu/split");
    if (!isValidCompare(c.compare)) return bad("compare must be one of fgpu/bilinear/catmull/nearest");
    if (c.roi < 128 || c.roi > 1536 || (c.roi % 4) != 0) return bad("roi must be a multiple of 4 in 128..1536");
    if (!(c.scale >= 0.35 && c.scale <= 0.90)) return bad("scale must be in 0.35..0.90");
    if (c.renderPx != 0 && (c.renderPx < 256 || c.renderPx > 2560 || (c.renderPx % 4) != 0))
        return bad("render_px must be 0 or a multiple of 4 in 256..2560");
    if (!(c.sharpness >= 0.0 && c.sharpness <= 1.5)) return bad("sharpness must be in 0.0..1.5");
    return true;
}

static bool isKnownExtraKey(const std::string& k) {
    return k == "alphass" || k == "fxaa" || k == "farsmooth" || k == "hold" ||
           k == "msrtss" || k == "conserv" || k == "jitter_sx" || k == "jitter_sy" || k == "jitter_ring_off";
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

LiveConfig presetLiveConfig(const Preset& p, const LiveConfig& base) {
    LiveConfig c = base;
    c.mode = p.mode;
    c.compare = p.compare;
    c.roi = p.roi;
    c.sharpness = p.sharpness;
    c.hud = p.hud;
    c.renderPx = p.renderPx;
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
    return joinPath(sharedContainer, appid ? strfmt("live_%u.ini", appid) : std::string("live.ini"));
}
std::string HudPaths::telemetryHost(uint32_t appid) const {
    return joinPath(sharedHost(), appid ? strfmt("telemetry_%u.json", appid) : std::string("telemetry.json"));
}
std::string HudPaths::telemetryContainer(uint32_t appid) const {
    return joinPath(sharedContainer, appid ? strfmt("telemetry_%u.json", appid) : std::string("telemetry.json"));
}
std::string HudPaths::profilesJson() const { return joinPath(sharedHost(), "toolkit_profiles.json"); }
std::string HudPaths::sockHost() const { return joinPath(sharedHost(), "cdsp.sock"); }
std::string HudPaths::sockContainer() const { return joinPath(sharedContainer, "cdsp.sock"); }
std::string HudPaths::openvrShimHost() const { return joinPath(sharedHost(), kOpenVrShimSoName); }
std::string HudPaths::vkMsrtssSoHost() const { return joinPath(sharedHost(), kVkMsrtssSoName); }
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
    if (appid && appCfg.extra.empty()) {
        std::string existing;
        if (readFile(paths.liveHost(appid), existing)) {
            appCfg.extra = parseLiveIni(existing).extra;
        }
    }
    std::string body = formatLiveIni(appCfg);
    if (appid && !writeFileAtomic(paths.liveHost(appid), body, 0644, err)) return false;
    return writeFileAtomic(paths.liveHost(0), body, 0644, err);
}

LiveConfig readLiveConfig(const HudPaths& paths, uint32_t appid, bool* fromAppFile) {
    std::string text;
    bool own = appid && readFile(paths.liveHost(appid), text);
    if (!own) readFile(paths.liveHost(0), text);
    if (fromAppFile) *fromAppFile = own;
    return parseLiveIni(text);
}

// ---------------------------------------------------------------------------------------------
// Steam library discovery

const char* runtimeLabel(GameRuntime r) {
    switch (r) {
        case GameRuntime::LeptonAndroid: return "Android \xC2\xB7 Lepton";
        case GameRuntime::HostProton: return "Proton / Host";
        case GameRuntime::OpenVrLegacy: return "OpenVR \xC2\xB7 Proton";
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
    std::vector<std::string> t = vdfTokens(text);
    bool haveId = false, haveName = false, haveDir = false;
    for (size_t i = 0; i + 1 < t.size(); ++i) {
        const std::string& k = t[i];
        const std::string& v = t[i + 1];
        if (v == "{" || v == "}") continue;
        long id = 0;
        if (!haveId && toLower(k) == "appid" && parseInt(v, id) && id > 0) {
            out.appid = static_cast<uint32_t>(id);
            haveId = true;
        } else if (!haveName && toLower(k) == "name") {
            out.name = v;
            haveName = true;
        } else if (!haveDir && toLower(k) == "installdir") {
            out.installDir = v;
            haveDir = true;
        }
    }
    if (!haveName) out.name = strfmt("App %u", out.appid);
    return haveId;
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

GameRuntime detectRuntime(const std::string& installPath) {
    for (const std::string& name : listDir(installPath))
        if (endsWith(toLower(name), ".apk")) return GameRuntime::LeptonAndroid;

    // Bounded breadth-first walk (Python uses unbounded rglob; UE4 trees can hold 100k+ files).
    bool hasOpenXr = false, hasOpenVr = false;
    std::vector<std::pair<std::string, int>> queue{{installPath, 0}};
    size_t visited = 0;
    for (size_t qi = 0; qi < queue.size() && visited < 60000 && !hasOpenXr; ++qi) {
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
                if (depth < 10) queue.emplace_back(full, depth + 1);
                continue;
            }
            std::string lname = toLower(e->d_name);
            if (endsWith(lname, ".dll") || endsWith(lname, ".so")) {
                if (lname.find("openxr") != std::string::npos) hasOpenXr = true;
                else if (lname == "openvr_api.dll" || lname == "libopenvr_api.so") hasOpenVr = true;
            }
        }
        closedir(d);
    }
    if (!hasOpenXr && hasOpenVr) return GameRuntime::OpenVrLegacy;
    return GameRuntime::HostProton;
}

void readDiskSteamVrVideo(const HudPaths& paths, uint32_t appid, int& targetPx, int& hz) {
    targetPx = 3024;
    hz = 90;
    for (const std::string& cand : paths.steamvrSettingsCandidates()) {
        std::string text;
        Json root;
        if (!readFile(cand, text) || !Json::parse(text, root) || !root.isObject()) continue;
        const Json& sec = root.get(strfmt("steam.app.%u", appid));
        if (sec.has("resolutionOverride")) targetPx = static_cast<int>(sec.get("resolutionOverride").asNumber(3024));
        if (sec.has("preferredRefreshRate"))
            hz = static_cast<int>(std::lround(sec.get("preferredRefreshRate").asNumber(90)));
        return;
    }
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
    if (!launchOptionsEnabled(currentOptions) && !r.has("orig_launch_options"))
        r.set("orig_launch_options", Json::string(currentOptions));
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

std::vector<GameInfo> discoverGames(const HudPaths& paths, const ProfilesDb& db) {
    std::vector<GameInfo> games;
    for (const std::string& lib : steamLibraryRoots(paths.steamRoot)) {
        std::string steamapps = joinPath(lib, "steamapps");
        for (const std::string& f : listDir(steamapps)) {
            if (!startsWith(f, "appmanifest_") || !endsWith(f, ".acf")) continue;
            std::string text;
            AcfInfo acf;
            if (!readFile(joinPath(steamapps, f), text) || !parseAcf(text, acf)) continue;
            if (std::find(std::begin(kSkipRuntimeAppIds), std::end(kSkipRuntimeAppIds), acf.appid) !=
                std::end(kSkipRuntimeAppIds))
                continue;
            if (std::any_of(games.begin(), games.end(), [&](const GameInfo& g) { return g.appid == acf.appid; }))
                continue;
            std::string idir = joinPath(joinPath(steamapps, "common"), acf.installDir);
            if (acf.installDir.empty() || !isDir(idir)) continue;
            GameInfo g;
            g.appid = acf.appid;
            g.name = acf.name;
            g.installDir = idir;
            g.runtime = detectRuntime(idir);
            g.launchOptions = db.lastKnownLaunchOptions(acf.appid);
            g.enabled = launchOptionsEnabled(g.launchOptions);
            readDiskSteamVrVideo(paths, acf.appid, g.targetPx, g.hz);
            games.push_back(std::move(g));
        }
    }
    std::sort(games.begin(), games.end(), [](const GameInfo& a, const GameInfo& b) {
        return toLower(a.name) < toLower(b.name);
    });
    return games;
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime) {
    if (runtime == GameRuntime::LeptonAndroid) {
        return strfmt(
            "VK_INSTANCE_LAYERS=none ENABLE_VULKAN_FDM_INJECTION_LAYER=0 LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "LEPTON_ENV_FOVE_LEVEL=0 LEPTON_ENV_ENABLE_SF_VR_UPSCALE=1 LEPTON_ENV_SF_VR_DAEMON_SOCK=%s "
            "LEPTON_ENV_SF_VR_LIVE_FILE=%s LEPTON_ENV_SF_VR_TELEMETRY_FILE=%s %%command%%",
            paths.sockContainer().c_str(), paths.liveContainer(appid).c_str(), paths.telemetryContainer(appid).c_str());
    }
    if (runtime == GameRuntime::OpenVrLegacy) {
        return strfmt(
            "LD_PRELOAD=\"%s${LD_PRELOAD:+:$LD_PRELOAD}\" ENABLE_SF_VR_UPSCALE=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s SF_VR_TELEMETRY_FILE=%s taskset -c 2-7 %%command%%",
            paths.openvrShimHost().c_str(), paths.sockHost().c_str(), paths.liveHost(appid).c_str(),
            paths.telemetryHost(appid).c_str());
    }
    return strfmt(
        "ENABLE_SF_VR_UPSCALE=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s "
        "SF_VR_TELEMETRY_FILE=%s taskset -c 2-7 %%command%%",
        paths.sockHost().c_str(), paths.liveHost(appid).c_str(), paths.telemetryHost(appid).c_str());
}

bool launchOptionsEnabled(const std::string& opts) { return opts.find(kEnableMarker) != std::string::npos; }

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
        layer.set("_enable_environment", Json::string("ENABLE_SF_VR_UPSCALE"));
        layer.set("disable_environment", Json::string("DISABLE_SF_VR_UPSCALE"));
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
        layer.set("enable_environment", Json::string("ENABLE_SF_VR_UPSCALE"));
        layer.set("disable_environment", Json::string("DISABLE_SF_VR_UPSCALE"));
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
        disEnv.set("DISABLE_SF_VR_UPSCALE", Json::string("1"));
        Json enEnv = Json::object();
        enEnv.set("ENABLE_SF_VR_UPSCALE", Json::string("1"));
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
    if (readSysNumber(root, "/sys/class/hwmon/hwmon29/temp1_input", v)) h.gpuTempC = v / 1000.0;
    if (readSysNumber(root, "/sys/class/hwmon/hwmon50/fan1_input", v)) h.fanRpm = v;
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
