#include "model.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>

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
    return k == "alphass" || k == "alphagaze" || k == "eyetrack" || k == "gaze_x" || k == "gaze_y" ||
           k == "zerocopy" || k == "compfuse" || k == "fxaa" || k == "affinity" ||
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
std::string HudPaths::vkCompositorSoHost() const { return joinPath(sharedHost(), kVkCompositorSoName); }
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

const char* gameBoostPresetId(GameBoostPreset p) {
    switch (p) {
        case GameBoostPreset::Perf:     return "perf";
        case GameBoostPreset::Balanced: return "balanced";
        case GameBoostPreset::Quality:  return "quality";
        case GameBoostPreset::Off:
        default:                        return "off";
    }
}

const char* gameBoostPresetLabel(GameBoostPreset p) {
    switch (p) {
        case GameBoostPreset::Perf:     return "Performance";
        case GameBoostPreset::Balanced: return "Balanced";
        case GameBoostPreset::Quality:  return "Quality";
        case GameBoostPreset::Off:
        default:                        return "Off";
    }
}

GameBoostPreset parseGameBoostPreset(const std::string& s, GameBoostPreset fallback) {
    std::string v = toLower(trim(s));
    if (v == "off" || v == "0" || v == "false" || v == "stock") return GameBoostPreset::Off;
    if (v == "perf" || v == "performance" || v == "1") return GameBoostPreset::Perf;
    if (v == "bal" || v == "balanced" || v == "2") return GameBoostPreset::Balanced;
    if (v == "qual" || v == "quality" || v == "3") return GameBoostPreset::Quality;
    return fallback;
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

std::string findSourceBoostCfgDir(const std::string& installDir) {
    if (installDir.empty()) return "";
    for (const char* mod : {"hlvr/cfg", "episodic/cfg", "ep2/cfg"}) {
        std::string cand = joinPath(installDir, mod);
        if (isDir(cand)) return cand;
    }
    return "";
}

GameBoostPreset detectGameBoostPresetOnDisk(const std::string& installDir) {
    std::string cfgDir = findSourceBoostCfgDir(installDir);
    if (cfgDir.empty()) return GameBoostPreset::Off;
    std::string text;
    if (!readFile(joinPath(cfgDir, "sf_vr_boost.cfg"), text)) return GameBoostPreset::Off;
    if (text.find("preset=perf") != std::string::npos || text.find("mat_reducefillrate 1") != std::string::npos) {
        return GameBoostPreset::Perf;
    }
    if (text.find("preset=quality") != std::string::npos || text.find("r_waterdrawreflection 1") != std::string::npos) {
        return GameBoostPreset::Quality;
    }
    return GameBoostPreset::Balanced;
}

bool isGameBoostAppliedOnDisk(const std::string& installDir) {
    return detectGameBoostPresetOnDisk(installDir) != GameBoostPreset::Off;
}

namespace {

void removeTree(const std::string& path) {
    if (path.empty()) return;
    if (isDir(path)) {
        for (const std::string& entry : listDir(path)) {
            removeTree(joinPath(path, entry));
        }
        rmdir(path.c_str());
    } else if (fileExists(path)) {
        unlink(path.c_str());
    }
}

bool rewriteWaterVmtForBalanced(const std::string& raw, std::string& out) {
    // Only rewrite above-water "Water" shader materials (leave *_beneath underwater VMTs untouched).
    std::vector<std::string> lines = split(raw, '\n');
    bool seenHeader = false;
    bool isWaterShader = false;
    bool isBeneath = false;
    bool hasEnvmap = false;
    for (const std::string& rawLine : lines) {
        std::string line = rawLine;
        size_t sl = line.find("//");
        if (sl != std::string::npos) line = line.substr(0, sl);
        std::string t = toLower(trim(line));
        if (t.empty()) continue;
        if (!seenHeader) {
            seenHeader = true;
            if (t == "\"water\"" || t == "water" || startsWith(t, "\"water\"") || startsWith(t, "water ")) {
                isWaterShader = true;
            }
        }
        if (t.find("$abovewater") != std::string::npos &&
            (endsWith(t, "0") || endsWith(t, "\"0\""))) {
            isBeneath = true;
        }
        if (t.find("$envmap") != std::string::npos && t.find("$envmaptint") == std::string::npos &&
            t.find("$envmapframe") == std::string::npos && t.find("$envmapcontrast") == std::string::npos) {
            hasEnvmap = true;
        }
    }
    if (!isWaterShader || isBeneath) return false;

    out.clear();
    bool insertedEnvmap = hasEnvmap;
    for (std::string line : lines) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string code = line;
        size_t sl = code.find("//");
        if (sl != std::string::npos) code = code.substr(0, sl);
        std::string lc = toLower(trim(code));

        if (!insertedEnvmap && lc == "{") {
            out += line + "\n\t\"$envmap\" \"env_cubemap\"\n";
            insertedEnvmap = true;
            continue;
        }
        if (lc.find("$reflecttexture") != std::string::npos) {
            out += "\t// sf_vr_boost balanced: disabled screen-space $reflecttexture -> 3D world env_cubemap\n";
            continue;
        }
        if (lc.find("$forceexpensive") != std::string::npos) {
            out += "\t\"$forceexpensive\" \"0\"\n";
            continue;
        }
        if (lc.find("$forcecheap") != std::string::npos) {
            out += "\t\"$forcecheap\" \"0\"\n";
            continue;
        }
        if (lc.find("$envmaptint") != std::string::npos && lc.find(".2") != std::string::npos) {
            out += "\t\"$envmaptint\" \"[ .65 .65 .65]\"\n";
            continue;
        }
        out += line + "\n";
    }
    return true;
}

uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}
uint32_t readLe32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool readCString(const std::string& buf, size_t& pos, std::string& out) {
    size_t nul = buf.find('\0', pos);
    if (nul == std::string::npos) return false;
    out = buf.substr(pos, nul - pos);
    pos = nul + 1;
    return true;
}

void extractBalancedWaterVmtsFromVpk(const std::string& vpkDirPath, const std::string& customRoot) {
    std::string dirBytes;
    if (!readFile(vpkDirPath, dirBytes, 32u << 20) || dirBytes.size() < 12) return;
    const auto* hdr = reinterpret_cast<const uint8_t*>(dirBytes.data());
    if (readLe32(hdr) != 0x55aa1234u) return;
    uint32_t ver = readLe32(hdr + 4);
    uint32_t treeSz = readLe32(hdr + 8);
    size_t hdrSz = (ver == 1u) ? 12u : (ver == 2u ? 28u : 0u);
    if (hdrSz == 0u || hdrSz + treeSz > dirBytes.size()) return;

    std::string prefix = vpkDirPath;
    if (endsWith(prefix, "_dir.vpk")) prefix.resize(prefix.size() - 8);
    else return;

    size_t pos = hdrSz;
    size_t treeEnd = hdrSz + treeSz;
    std::string ext, path, fn;
    while (pos < treeEnd && readCString(dirBytes, pos, ext) && !ext.empty()) {
        std::string extLo = toLower(ext);
        while (pos < treeEnd && readCString(dirBytes, pos, path) && !path.empty()) {
            std::string pathLo = toLower(path);
            bool wantDir = (extLo == "vmt") &&
                           (startsWith(pathLo, "materials/nature") || startsWith(pathLo, "materials/dev") ||
                            startsWith(pathLo, "materials/water"));
            while (pos < treeEnd && readCString(dirBytes, pos, fn) && !fn.empty()) {
                if (pos + 18 > treeEnd) return;
                const auto* ep = reinterpret_cast<const uint8_t*>(dirBytes.data() + pos);
                uint16_t preloadSz = readLe16(ep + 4);
                uint16_t archIdx   = readLe16(ep + 6);
                uint32_t entryOff  = readLe32(ep + 8);
                uint32_t entryLen  = readLe32(ep + 12);
                pos += 18;
                if (pos + preloadSz > treeEnd) return;
                std::string preload = dirBytes.substr(pos, preloadSz);
                pos += preloadSz;

                if (!wantDir || entryLen > (256u << 10)) continue;

                std::string raw = preload;
                if (entryLen > 0) {
                    if (archIdx == 0x7fffu) {
                        size_t dataOff = hdrSz + treeSz + entryOff;
                        if (dataOff + entryLen > dirBytes.size()) continue;
                        raw += dirBytes.substr(dataOff, entryLen);
                    } else {
                        std::string archPath = strfmt("%s_%03u.vpk", prefix.c_str(), unsigned(archIdx));
                        FILE* af = std::fopen(archPath.c_str(), "rb");
                        if (!af) continue;
                        std::string tail(entryLen, '\0');
                        bool okRead = (std::fseek(af, static_cast<long>(entryOff), SEEK_SET) == 0 &&
                                       std::fread(&tail[0], 1, entryLen, af) == entryLen);
                        std::fclose(af);
                        if (!okRead) continue;
                        raw += tail;
                    }
                }

                std::string rewritten;
                if (rewriteWaterVmtForBalanced(raw, rewritten)) {
                    std::string outPath = joinPath(customRoot, path + "/" + fn + ".vmt");
                    mkdirs(dirName(outPath), 0755);
                    writeFileAtomic(outPath, rewritten, 0644, nullptr);
                }
            }
        }
    }
}

void syncBalancedWaterCustomMod(const std::string& installDir, const std::string& cfgDir, GameBoostPreset preset) {
    std::string modDir = dirName(cfgDir);
    if (modDir.empty()) return;
    std::string customBoostDir = joinPath(joinPath(modDir, "custom"), "sf_vr_boost");
    removeTree(customBoostDir);
    if (preset != GameBoostPreset::Balanced) return;

    mkdirs(customBoostDir, 0755);
    for (const char* sub : {"hl2/hl2_misc_dir.vpk", "episodic/ep1_pak_dir.vpk", "ep2/ep2_pak_dir.vpk"}) {
        std::string vpk = joinPath(installDir, sub);
        if (isFile(vpk)) extractBalancedWaterVmtsFromVpk(vpk, customBoostDir);
    }
}

static constexpr const char* kManagedDxSupportMarker = "Managed by sf_vr_hud";

// Source -vulkan (shaderapivk.dll) defaults mat_fastclip=0 (FCVAR_CHEAT) and routes water height
// clipping through IDirect3DDevice9::SetClipPlane before CBaseWorldView::PushView pushes the
// refraction view, intermittently slicing away shallow shoreline terrain on Right Eye.
// Setting "NoUserClipPlanes" "1" in <mod>/dxsupport_override.cfg sets m_Caps.m_bUseFastClipping=1
// natively at startup (no sv_cheats, immune to RevertAllCheatVars across map loads).
bool syncSourceDxSupportOverride(const std::string& cfgDir, bool enable, std::string* err) {
    std::string modDir = dirName(cfgDir);
    if (modDir.empty()) return true;
    std::string overridePath = joinPath(modDir, "dxsupport_override.cfg");
    std::string existing;
    bool hasExisting = readFile(overridePath, existing);
    if (hasExisting && existing.find(kManagedDxSupportMarker) == std::string::npos) {
        // Respect any user-authored dxsupport_override.cfg.
        return true;
    }
    if (!enable) {
        if (hasExisting) unlink(overridePath.c_str());
        return true;
    }
    static const char* kBody =
        "// Managed by sf_vr_hud (sf_vr_boost)\n"
        "// Enables oblique near-plane FastClipping (m_bUseFastClipping=1) in shaderapivk.dll\n"
        "// without FCVAR_CHEAT, preventing right-eye shoreline water refraction clipping.\n"
        "\"dxsupport_override\"\n"
        "{\n"
        "\t\"0\"\n\t{\n\t\t\"name\" \"80\"\n\t\t\"NoUserClipPlanes\" \"1\"\n\t}\n"
        "\t\"1\"\n\t{\n\t\t\"name\" \"81\"\n\t\t\"NoUserClipPlanes\" \"1\"\n\t}\n"
        "\t\"2\"\n\t{\n\t\t\"name\" \"90\"\n\t\t\"NoUserClipPlanes\" \"1\"\n\t}\n"
        "\t\"3\"\n\t{\n\t\t\"name\" \"95\"\n\t\t\"NoUserClipPlanes\" \"1\"\n\t}\n"
        "\t\"4\"\n\t{\n\t\t\"name\" \"98\"\n\t\t\"NoUserClipPlanes\" \"1\"\n\t}\n"
        "}\n";
    return writeFileAtomic(overridePath, kBody, 0644, err);
}

std::string buildSfVrBoostCfg(GameBoostPreset preset) {
    const char* tag = gameBoostPresetId(preset);
    std::string out = strfmt(
        "// Steam Frame VR Boost (sf_vr_boost preset=%s, managed by sf_vr_hud)\n"
        "hlvr_msaa 0\n"
        "mat_antialias 0\n"
        "mat_aaquality 0\n"
        "mat_alphacoverage 1\n",
        tag);

    if (preset == GameBoostPreset::Quality) {
        out += "mat_forceaniso 8\n"
               "mat_reducefillrate 0\n\n";
    } else if (preset == GameBoostPreset::Balanced) {
        // Balanced pairs mat_reducefillrate 0 with hlvr/custom/sf_vr_boost water VMT overrides
        // ($forceexpensive 0, $forcecheap 0, $refracttexture kept, $reflecttexture stripped) so
        // Water_DX90 renders animated waterflow refraction + feathered shoreline (<950 u) blended
        // with 3D world-locked env_cubemap reflections and zero planar reflection passes!
        out += "mat_forceaniso 6\n"
               "mat_reducefillrate 0\n\n";
    } else {
        out += "mat_forceaniso 4\n"
               "mat_reducefillrate 1\n\n";
    }

    out += "sv_alternateticks 1\n"
           "cl_threaded_bone_setup 1\n"
           "r_threaded_particles 1\n"
           "r_threaded_renderables 1\n"
           "r_worldlistcache 1\n"
           "r_queued_ropes 1\n"
           "r_queued_decals 1\n"
           "mat_queue_mode 2\n"
           "mat_forcehardwaresync 0\n"
           "r_fastzreject 0\n\n"
           "hlvr_cheaper_sky 0\n"
           "hlvr_shared_sky 1\n"
           "hlvr_shared_sky_res_scale 1.5\n"
           "hlvr_enable_foveated_rendering 1\n"
           "hlvr_enable_eye_tracking 1\n"
           "hlvr_foveation_radius1 0.50\n"
           "hlvr_foveation_radius2 0.75\n"
           "hlvr_foveation_radius3 0.88\n\n";

    if (preset == GameBoostPreset::Perf) {
        out += "r_WaterDrawRefraction 0\n"
               "r_waterdrawreflection 0\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_cheapwaterstart 500\n"
               "r_cheapwaterend 1200\n\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 0\n"
               "r_dynamic 0\n"
               "muzzleflash_light 0\n"
               "r_shadows 0\n"
               "r_shadowrendertotexture 0\n"
               "cl_ejectbrass 0\n"
               "r_drawflecks 0\n"
               "r_drawdetailprops 0\n"
               "cl_detaildist 400\n"
               "cl_detailfade 200\n";
    } else if (preset == GameBoostPreset::Balanced) {
        // Balanced keeps animated _rt_WaterRefraction ripples + _rt_WaterRefraction.a shoreline feathering
        // while stripping planar $reflecttexture in favor of 3D world-locked env_cubemap reflections,
        // plus CPU-safe 800u detail grass (keeps 80 Hz CPU p95 < 12.5 ms).
        out += "r_WaterDrawRefraction 1\n"
               "r_waterdrawreflection 0\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_ForceWaterLeaf 1\n"
               "r_cheapwaterstart 450\n"
               "r_cheapwaterend 950\n\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 0\n"
               "r_dynamic 0\n"
               "muzzleflash_light 0\n"
               "r_shadows 0\n"
               "r_shadowrendertotexture 0\n"
               "cl_ejectbrass 0\n"
               "r_drawflecks 0\n"
               "r_drawdetailprops 1\n"
               "cl_detaildist 800\n"
               "cl_detailfade 300\n";
    } else {
        // Quality: full 3D stereo planar water reflections + refraction + 8x anisotropic filtering +
        // 1.5x shared 3D skybox + HL2 LUT color correction + full 1200u PC grass & impact debris (best @ 72 Hz)
        out += "r_WaterDrawRefraction 1\n"
               "r_waterdrawreflection 1\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_ForceWaterLeaf 1\n"
               "r_cheapwaterstart 600\n"
               "r_cheapwaterend 1300\n\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 1\n"
               "r_dynamic 0\n"
               "muzzleflash_light 0\n"
               "r_shadows 0\n"
               "r_shadowrendertotexture 0\n"
               "cl_ejectbrass 1\n"
               "r_drawflecks 1\n"
               "r_drawdetailprops 1\n"
               "cl_detaildist 1200\n"
               "cl_detailfade 400\n";
    }
    return out;
}

std::string stripBoostExecLines(const std::string& text) {
    std::string out;
    for (const std::string& raw : split(text, '\n')) {
        std::string t = trim(raw);
        if (t == "exec sf_vr_boost.cfg" || t.find("sf_vr_boost.cfg") != std::string::npos ||
            t.find("Apply Steam Frame") != std::string::npos) {
            continue;
        }
        out += raw + "\n";
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    if (!out.empty()) out += "\n";
    return out;
}

bool updateHookCfgFile(const std::string& path, bool enable, std::string* err) {
    std::string cur;
    bool existed = readFile(path, cur);
    std::string cleaned = existed ? stripBoostExecLines(cur) : std::string();
    if (enable) {
        std::string body = cleaned.empty() ? std::string("exec sf_vr_boost.cfg\n")
                                           : (cleaned + "\nexec sf_vr_boost.cfg\n");
        return writeFileAtomic(path, body, 0644, err);
    }
    if (!existed) return true;
    if (trim(cleaned).empty()) {
        unlink(path.c_str());
        return true;
    }
    return writeFileAtomic(path, cleaned, 0644, err);
}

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

bool applyGameBoostPreset(const std::string& installDir, GameBoostPreset preset, std::string* err) {
    std::string cfgDir = findSourceBoostCfgDir(installDir);
    if (cfgDir.empty()) {
        if (err) *err = "no Source VR mod cfg directory found in " + installDir;
        return false;
    }
    std::string boostPath = joinPath(cfgDir, "sf_vr_boost.cfg");
    std::string autoexecPath = joinPath(cfgDir, "autoexec.cfg");
    std::string gameCfgPath = joinPath(cfgDir, "game.cfg");
    std::string mobilePath = joinPath(cfgDir, "mobile.cfg");
    std::string mobileOrigPath = joinPath(cfgDir, "mobile.cfg.orig");
    std::string configPath = joinPath(cfgDir, "config.cfg");

    if (preset != GameBoostPreset::Off) {
        if (!writeFileAtomic(boostPath, buildSfVrBoostCfg(preset), 0644, err)) return false;
        if (!syncSourceDxSupportOverride(cfgDir, true, err)) return false;
        syncBalancedWaterCustomMod(installDir, cfgDir, preset);
        if (!updateHookCfgFile(autoexecPath, true, err)) return false;
        if (!updateHookCfgFile(gameCfgPath, true, err)) return false;
        if (isFile(mobilePath)) {
            std::string mobCur;
            if (readFile(mobilePath, mobCur)) {
                if (!isFile(mobileOrigPath)) {
                    std::string cleanOrig = stripBoostExecLines(mobCur);
                    if (!writeFileAtomic(mobileOrigPath, cleanOrig, 0644, err)) return false;
                }
                std::string origBase;
                if (!readFile(mobileOrigPath, origBase)) origBase = stripBoostExecLines(mobCur);
                std::string patched = stripBoostExecLines(origBase) +
                                      "\n// Apply Steam Frame VR Boost overrides after server.dll exec mobile.cfg\n"
                                      "exec sf_vr_boost.cfg\n";
                if (!writeFileAtomic(mobilePath, patched, 0755, err)) return false;
            }
        }
        std::string cfgText;
        if (readFile(configPath, cfgText)) {
            size_t pos = cfgText.find("muzzleflash_light \"1\"");
            if (pos != std::string::npos) {
                cfgText.replace(pos, 21, "muzzleflash_light \"0\"");
                writeFileAtomic(configPath, cfgText, 0644);
            }
        }
        return true;
    }

    syncBalancedWaterCustomMod(installDir, cfgDir, GameBoostPreset::Off);
    syncSourceDxSupportOverride(cfgDir, false, nullptr);
    unlink(boostPath.c_str());
    if (!updateHookCfgFile(autoexecPath, false, err)) return false;
    if (!updateHookCfgFile(gameCfgPath, false, err)) return false;
    if (isFile(mobileOrigPath)) {
        std::string origBase;
        if (readFile(mobileOrigPath, origBase)) {
            if (!writeFileAtomic(mobilePath, origBase, 0755, err)) return false;
        }
        unlink(mobileOrigPath.c_str());
    } else if (isFile(mobilePath)) {
        std::string mobCur;
        if (readFile(mobilePath, mobCur) && mobCur.find("sf_vr_boost.cfg") != std::string::npos) {
            if (!writeFileAtomic(mobilePath, stripBoostExecLines(mobCur), 0755, err)) return false;
        }
    }
    std::string cfgText;
    if (readFile(configPath, cfgText)) {
        size_t pos = cfgText.find("muzzleflash_light \"0\"");
        if (pos != std::string::npos) {
            cfgText.replace(pos, 21, "muzzleflash_light \"1\"");
            writeFileAtomic(configPath, cfgText, 0644);
        }
    }
    return true;
}

bool applyGameBoostFiles(const std::string& installDir, bool enable, std::string* err) {
    return applyGameBoostPreset(installDir, enable ? GameBoostPreset::Balanced : GameBoostPreset::Off, err);
}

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

        uint64_t bestTicks = 0;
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

    std::vector<int> renderPool;
    for (int c = 2; c <= 6; ++c) {
        if (c != softapCore) renderPool.push_back(c);
    }

    // 2. Inspect target process threads and assign Prime (CPU 7), A720 render pool (2..6 minus softapCore), and helpers (5-6).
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
        bool isRenderCrit = (tr.tid == renderTid && renderTid != 0) ||
                            tr.comm == "dxvk-cs" ||
                            tr.comm == "dxvk-submit" ||
                            tr.comm == "dxvk-queue" ||
                            tr.comm == "vkd3d_queue";
        if (tr.tid == pid) {
            plan[tr.tid] = {7};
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
        // Keep wineserver off CPU 7 and the two dedicated 3.15 GHz A720 render/DXVK cores when enabled.
        for (const std::string& pEntry : listDir(procRoot)) {
            long p = 0;
            if (!parseInt(pEntry, p) || p <= 0) continue;
            std::string pComm;
            if (!readFile(joinPath(procRoot, pEntry + "/comm"), pComm) || trim(pComm) != "wineserver") continue;
            cpu_set_t wsSet;
            CPU_ZERO(&wsSet);
            if (enable) {
                CPU_SET(5, &wsSet);
                CPU_SET(6, &wsSet);
            } else {
                for (int c = 0; c < 8; ++c) CPU_SET(c, &wsSet);
            }
            sched_setaffinity(static_cast<pid_t>(p), sizeof(wsSet), &wsSet);
        }
    }
    if (summary) {
        *summary = enable ? strfmt("Pinned %zu threads on PID %u (Prime CPU 7 + dedicated A720 cores)", plan.size(), pid)
                          : strfmt("Restored default 0-7 CPU affinity on PID %u (%zu threads)", pid, plan.size());
    }
    return true;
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
            g.cpuAffinity = db.cpuAffinity(acf.appid, g.runtime != GameRuntime::LeptonAndroid);
            g.supportsBoostCfg = !findSourceBoostCfgDir(idir).empty();
            if (g.supportsBoostCfg) {
                GameBoostPreset onDisk = detectGameBoostPresetOnDisk(idir);
                g.boostPreset = db.gameBoostPreset(acf.appid, onDisk);
                // If sf_vr_boost.cfg was removed externally, keep Off unless DB explicitly chose a preset
                if (onDisk == GameBoostPreset::Off && !db.hasGameBoost(acf.appid)) {
                    g.boostPreset = GameBoostPreset::Off;
                }
            }
            g.gameBoost = g.supportsBoostCfg && (g.boostPreset != GameBoostPreset::Off);
            readDiskSteamVrVideo(paths, acf.appid, g.targetPx, g.hz);
            games.push_back(std::move(g));
        }
    }
    std::sort(games.begin(), games.end(), [](const GameInfo& a, const GameInfo& b) {
        return toLower(a.name) < toLower(b.name);
    });
    return games;
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime, bool cpuAffinity, bool gameBoost) {
    if (runtime == GameRuntime::LeptonAndroid) {
        return strfmt(
            "VK_INSTANCE_LAYERS=none ENABLE_VULKAN_FDM_INJECTION_LAYER=0 LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "LEPTON_ENV_FOVE_LEVEL=0 LEPTON_ENV_ENABLE_SF_VR_UPSCALE=1 LEPTON_ENV_SF_VR_DAEMON_SOCK=%s "
            "LEPTON_ENV_SF_VR_LIVE_FILE=%s LEPTON_ENV_SF_VR_TELEMETRY_FILE=%s %%command%%",
            paths.sockContainer().c_str(), paths.liveContainer(appid).c_str(), paths.telemetryContainer(appid).c_str());
    }
    const char* tasksetPrefix = cpuAffinity ? "taskset -c 2-7 " : "";
    const char* boostSuffix = gameBoost ? " -nouserclip +exec sf_vr_boost.cfg" : "";
    if (runtime == GameRuntime::OpenVrLegacy) {
        return strfmt(
            "LD_PRELOAD=\"%s${LD_PRELOAD:+:$LD_PRELOAD}\" ENABLE_SF_VR_UPSCALE=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s SF_VR_TELEMETRY_FILE=%s %s%%command%%%s",
            paths.openvrShimHost().c_str(), paths.sockHost().c_str(), paths.liveHost(appid).c_str(),
            paths.telemetryHost(appid).c_str(), tasksetPrefix, boostSuffix);
    }
    return strfmt(
        "ENABLE_SF_VR_UPSCALE=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 SF_VR_DAEMON_SOCK=%s SF_VR_LIVE_FILE=%s "
        "SF_VR_TELEMETRY_FILE=%s %s%%command%%%s",
        paths.sockHost().c_str(), paths.liveHost(appid).c_str(), paths.telemetryHost(appid).c_str(), tasksetPrefix,
        boostSuffix);
}

std::string buildLaunchOptions(const HudPaths& paths, uint32_t appid, GameRuntime runtime) {
    return buildLaunchOptions(paths, appid, runtime, /*cpuAffinity=*/true, /*gameBoost=*/false);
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
        disEnv.set("ENABLE_SF_VR_UPSCALE", Json::string("1"));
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
