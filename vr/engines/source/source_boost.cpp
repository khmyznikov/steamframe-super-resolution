#include "source_boost.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <unistd.h>
#include <vector>

#include "util.h"

namespace sfhud {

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

static constexpr const char* kManagedDxSupportMarker = "Managed by sf_vr_hud";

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

int countChar(const std::string& s, char ch) {
    int n = 0;
    for (char c : s) {
        if (c == ch) ++n;
    }
    return n;
}

bool isNonZeroVmtBool(const std::string& lc, const char* key) {
    size_t pos = lc.find(key);
    if (pos == std::string::npos) return false;
    std::string rest = trim(lc.substr(pos + std::strlen(key)));
    if (!rest.empty() && rest.front() == '"') {
        size_t endq = rest.find('"', 1);
        rest = (endq != std::string::npos) ? trim(rest.substr(1, endq - 1)) : trim(rest.substr(1));
    }
    return !rest.empty() && rest != "0" && rest != "0.0";
}

bool isWaterLodHeader(const std::string& lc) {
    if (startsWith(lc, "\"waterlod\"")) {
        if (lc.size() == 10) return true;
        char next = lc[10];
        return next == ' ' || next == '\t' || next == '{';
    }
    if (startsWith(lc, "waterlod")) {
        if (lc.size() == 8) return true;
        char next = lc[8];
        return next == ' ' || next == '\t' || next == '{';
    }
    return false;
}

bool rewriteWaterVmtForBalanced(const std::string& raw, std::string& out) {
    std::vector<std::string> lines = split(raw, '\n');
    bool seenHeader = false;
    bool isWaterShader = false;
    bool isBeneath = false;
    bool isForceCheap = false;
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
        if (isNonZeroVmtBool(t, "$abovewater") == false && t.find("$abovewater") != std::string::npos) {
            isBeneath = true;
        }
        if (isNonZeroVmtBool(t, "$forcecheap")) {
            isForceCheap = true;
        }
        if (t.find("$envmap") != std::string::npos && t.find("$envmaptint") == std::string::npos &&
            t.find("$envmapframe") == std::string::npos && t.find("$envmapcontrast") == std::string::npos) {
            hasEnvmap = true;
        }
    }
    // Keep underwater VMTs and intentionally cheap distant water VMTs ($forcecheap 1) untouched.
    if (!isWaterShader || isBeneath || isForceCheap) return false;

    out.clear();
    bool insertedTopOverrides = false;
    bool awaitingWaterLodBrace = false;
    int skipWaterLodDepth = 0;
    for (std::string line : lines) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string code = line;
        size_t sl = code.find("//");
        if (sl != std::string::npos) code = code.substr(0, sl);
        std::string lc = toLower(trim(code));

        if (awaitingWaterLodBrace) {
            int opens = countChar(lc, '{');
            int closes = countChar(lc, '}');
            if (opens > 0) {
                awaitingWaterLodBrace = false;
                skipWaterLodDepth = opens - closes;
            }
            continue;
        }
        if (skipWaterLodDepth > 0) {
            skipWaterLodDepth += countChar(lc, '{') - countChar(lc, '}');
            if (skipWaterLodDepth < 0) skipWaterLodDepth = 0;
            continue;
        }
        if (isWaterLodHeader(lc)) {
            int opens = countChar(lc, '{');
            int closes = countChar(lc, '}');
            if (opens > 0) {
                skipWaterLodDepth = opens - closes;
            } else {
                awaitingWaterLodBrace = true;
            }
            out += "\t\t// sf_vr_boost balanced: stripped WaterLOD proxy so map water_lod_control cannot override shoreline fade\n";
            continue;
        }

        if (!insertedTopOverrides && lc == "{") {
            out += line + "\n";
            if (!hasEnvmap) {
                out += "\t\"$envmap\" \"env_cubemap\"\n";
            }
            // Pin shoreline refraction to ~5.8 m..14.0 m (250..600 units @ 43 u/m), disable 25-tap
            // BLURRY_REFRACT, and fade smoothly into 3D world env_cubemap + canal fog.
            out += "\t\"$cheapwaterstartdistance\" \"250.0\"\n"
                   "\t\"$cheapwaterenddistance\" \"600.0\"\n"
                   "\t\"$blurrefract\" \"0\"\n";
            insertedTopOverrides = true;
            continue;
        }
        if (lc.find("$cheapwaterstartdistance") != std::string::npos ||
            lc.find("$cheapwaterenddistance") != std::string::npos ||
            lc.find("$blurrefract") != std::string::npos ||
            lc.find("$scroll1") != std::string::npos ||
            lc.find("$scroll2") != std::string::npos) {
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

void extractBalancedWaterVmtsFromVpk(const std::string& vpkDirPath, const std::string& customRoot,
                                     std::set<std::string>& seenVmts) {
    std::string dirBytes;
    if (!readFile(vpkDirPath, dirBytes, 32u << 20) || dirBytes.size() < 12) return;
    const auto* hdr = reinterpret_cast<const uint8_t*>(dirBytes.data());
    if (readLe32(hdr) != 0x55aa1234u) return;
    uint32_t ver = readLe32(hdr + 4);
    uint32_t treeSz = readLe32(hdr + 8);
    size_t hdrSz = (ver == 1u) ? 12u : (ver == 2u ? 28u : 0u);
    if (hdrSz == 0u || hdrSz + treeSz > dirBytes.size()) return;

    std::string prefix;
    bool hasArchivePrefix = endsWith(vpkDirPath, "_dir.vpk");
    if (hasArchivePrefix) prefix = vpkDirPath.substr(0, vpkDirPath.size() - 8);
    else if (!endsWith(vpkDirPath, ".vpk")) return;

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

                std::string relKey = pathLo + "/" + toLower(fn) + ".vmt";
                if (seenVmts.find(relKey) != seenVmts.end()) continue;

                std::string raw = preload;
                if (entryLen > 0) {
                    if (archIdx == 0x7fffu) {
                        size_t dataOff = hdrSz + treeSz + entryOff;
                        if (dataOff + entryLen > dirBytes.size()) continue;
                        raw += dirBytes.substr(dataOff, entryLen);
                    } else {
                        if (!hasArchivePrefix) continue;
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
                seenVmts.insert(relKey);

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
    std::set<std::string> seenVmts;
    for (const char* sub : {"hlvr/hl2vr.vpk", "hlvr/hl2vr_dir.vpk", "hlvr/hlvr_pak_dir.vpk",
                            "hl2/hl2_misc_dir.vpk", "episodic/ep1_pak_dir.vpk", "ep2/ep2_pak_dir.vpk"}) {
        std::string vpk = joinPath(installDir, sub);
        if (isFile(vpk)) extractBalancedWaterVmtsFromVpk(vpk, customBoostDir, seenVmts);
    }
}

bool syncSourceDxSupportOverride(const std::string& cfgDir, bool enable, std::string* err) {
    std::string modDir = dirName(cfgDir);
    if (modDir.empty()) return true;
    std::string overridePath = joinPath(modDir, "dxsupport_override.cfg");
    std::string existing;
    bool hasExisting = readFile(overridePath, existing);
    if (hasExisting && existing.find(kManagedDxSupportMarker) == std::string::npos) {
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
        out += "mat_forceaniso 6\n"
               "mat_reducefillrate 0\n\n";
    } else {
        out += "mat_forceaniso 4\n"
               "mat_reducefillrate 1\n\n";
    }

    out += "sv_alternateticks 0\n"
           "cl_threaded_bone_setup 1\n"
           "r_threaded_particles 1\n"
           "r_threaded_renderables 1\n"
           "r_worldlistcache 1\n"
           "r_queued_ropes 1\n"
           "r_queued_decals 1\n"
           "r_queued_post_processing 1\n"
           "mat_queue_mode 2\n"
           "mat_forcehardwaresync 0\n"
           "r_fastzreject 0\n\n"
           "hlvr_cheaper_sky 0\n"
           "hlvr_shared_sky 1\n"
           "hlvr_shared_sky_res_scale 1.5\n"
           "hlvr_skip_mirror_view 1\n"
           "hlvr_scope_render_half_fps 1\n"
           "hlvr_enable_foveated_rendering 1\n"
           "hlvr_enable_eye_tracking 1\n";

    if (preset == GameBoostPreset::Perf) {
        out += "hlvr_foveation_radius1 0.40\n"
               "hlvr_foveation_radius2 0.60\n"
               "hlvr_foveation_radius3 0.78\n\n"
               "r_WaterDrawRefraction 0\n"
               "r_waterdrawreflection 0\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_cheapwaterstart 500\n"
               "r_cheapwaterend 1200\n\n"
               "hlvr_scope_texture_size 256\n"
               "dsp_slow_cpu 1\n"
               "lod_TransitionDist 400\n"
               "r_staticprop_lod 1\n"
               "r_PhysPropStaticLighting 1\n"
               "rope_smooth 0\n"
               "rope_subdiv 1\n"
               "rope_collide 0\n"
               "rope_wind_dist 0\n"
               "r_ropetranslucent 0\n"
               "r_drawmodeldecals 0\n"
               "r_maxmodeldecal 0\n"
               "r_decal_cullsize 5\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 0\n"
               "r_dynamic 1\n"
               "muzzleflash_light 1\n"
               "r_shadows 1\n"
               "r_shadowrendertotexture 1\n"
               "cl_ejectbrass 0\n"
               "r_drawflecks 0\n"
               "r_drawdetailprops 0\n"
               "cl_detaildist 400\n"
               "cl_detailfade 200\n";
    } else if (preset == GameBoostPreset::Balanced) {
        out += "hlvr_foveation_radius1 0.42\n"
               "hlvr_foveation_radius2 0.64\n"
               "hlvr_foveation_radius3 0.80\n\n"
               "r_WaterDrawRefraction 1\n"
               "r_waterdrawreflection 0\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_ForceWaterLeaf 1\n"
               "r_cheapwaterstart 250\n"
               "r_cheapwaterend 600\n\n"
               "hlvr_scope_texture_size 256\n"
               "dsp_slow_cpu 1\n"
               "lod_TransitionDist 500\n"
               "r_PhysPropStaticLighting 1\n"
               "rope_smooth 0\n"
               "rope_subdiv 1\n"
               "rope_collide 0\n"
               "rope_wind_dist 0\n"
               "r_ropetranslucent 0\n"
               "r_maxmodeldecal 8\n"
               "r_decal_cullsize 5\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 0\n"
               "r_dynamic 1\n"
               "muzzleflash_light 1\n"
               "r_shadows 1\n"
               "r_shadowrendertotexture 1\n"
               "cl_ejectbrass 0\n"
               "r_drawflecks 0\n"
               "r_drawdetailprops 1\n"
               "cl_detaildist 350\n"
               "cl_detailfade 150\n";
    } else {
        out += "hlvr_foveation_radius1 0.50\n"
               "hlvr_foveation_radius2 0.75\n"
               "hlvr_foveation_radius3 0.88\n\n"
               "r_WaterDrawRefraction 1\n"
               "r_waterdrawreflection 1\n"
               "r_waterforceexpensive 0\n"
               "r_waterforcereflectentities 0\n"
               "r_ForceWaterLeaf 1\n"
               "r_cheapwaterstart 600\n"
               "r_cheapwaterend 1300\n\n"
               "mat_disable_bloom 1\n"
               "mat_colorcorrection 1\n"
               "r_dynamic 1\n"
               "muzzleflash_light 1\n"
               "r_shadows 1\n"
               "r_shadowrendertotexture 1\n"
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

std::string parseCfgCvarNameLower(const std::string& rawLine) {
    std::string line = rawLine;
    size_t sl = line.find("//");
    if (sl != std::string::npos) line = line.substr(0, sl);
    std::string t = trim(line);
    if (t.empty()) return "";
    size_t i = 0;
    while (i < t.size() && t[i] != ' ' && t[i] != '\t' && t[i] != '"') ++i;
    if (i == 0) return "";
    std::string name = toLower(t.substr(0, i));
    if (name == "bind" || name == "unbind" || name == "unbindall" || name == "alias" || name == "exec") return "";
    return name;
}

std::set<std::string> allBoostManagedCvarsLower() {
    std::set<std::string> names;
    for (GameBoostPreset p : {GameBoostPreset::Perf, GameBoostPreset::Balanced, GameBoostPreset::Quality}) {
        for (const std::string& ln : split(buildSfVrBoostCfg(p), '\n')) {
            std::string k = parseCfgCvarNameLower(ln);
            if (!k.empty()) names.insert(k);
        }
    }
    return names;
}

// Snapshots stock config.cfg lines for any CVARs that sf_vr_boost.cfg touches so FCVAR_ARCHIVE
// values written back by Source Engine on game exit are 100% restored without losing user keybinds/volume.
void backupSourceConfigCvarsIfNeeded(const std::string& configPath, const std::string& backupPath, bool hadBoostAlready) {
    if (isFile(backupPath) || hadBoostAlready || !isFile(configPath)) return;
    std::string cfgText;
    if (!readFile(configPath, cfgText)) return;
    std::set<std::string> managed = allBoostManagedCvarsLower();
    std::string out = "# sf_vr_boost stock config.cfg cvar snapshot\n";
    for (std::string ln : split(cfgText, '\n')) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        std::string k = parseCfgCvarNameLower(ln);
        if (!k.empty() && managed.find(k) != managed.end()) {
            out += k + "\t" + ln + "\n";
        }
    }
    writeFileAtomic(backupPath, out, 0644, nullptr);
}

void restoreSourceConfigCvars(const std::string& configPath, const std::string& backupPath,
                              const std::string& legacyMuzzleOrigPath, bool hadBoostOnDisk) {
    std::string origMuzzle;
    bool hadLegacyMuzzle = readFile(legacyMuzzleOrigPath, origMuzzle);
    unlink(legacyMuzzleOrigPath.c_str());

    std::string snapText;
    bool hasSnapshot = readFile(backupPath, snapText);
    unlink(backupPath.c_str());

    std::string cfgText;
    if (!readFile(configPath, cfgText)) return;

    if (hasSnapshot) {
        std::set<std::string> managed = allBoostManagedCvarsLower();
        std::map<std::string, std::string> origLines;
        for (std::string ln : split(snapText, '\n')) {
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            if (ln.empty() || ln[0] == '#') continue;
            size_t tab = ln.find('\t');
            if (tab != std::string::npos) {
                origLines[ln.substr(0, tab)] = ln.substr(tab + 1);
            }
        }
        std::set<std::string> emitted;
        std::string rebuilt;
        bool useCrLf = (cfgText.find("\r\n") != std::string::npos);
        const char* nl = useCrLf ? "\r\n" : "\n";
        std::vector<std::string> rawLines = split(cfgText, '\n');
        if (!rawLines.empty() && rawLines.back().empty()) rawLines.pop_back();
        for (std::string ln : rawLines) {
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            std::string k = parseCfgCvarNameLower(ln);
            if (!k.empty() && managed.find(k) != managed.end()) {
                auto it = origLines.find(k);
                if (it != origLines.end() && emitted.insert(k).second) {
                    rebuilt += it->second + nl;
                }
                // Drop boost-managed CVARs that did not exist in the user's original config.cfg
                continue;
            }
            rebuilt += ln + nl;
        }
        for (const auto& kv : origLines) {
            if (emitted.find(kv.first) == emitted.end()) {
                rebuilt += kv.second + nl;
            }
        }
        writeFileAtomic(configPath, rebuilt, 0644, nullptr);
        return;
    }

    // Legacy v0.0.1 fallback (no .sf_vr_config_vars.orig): heal flashlight/muzzle CVARs if boost was active
    bool dirty = false;
    auto healZeroCvar = [&](const char* cvar) {
        std::string pat = std::string(cvar) + " \"0\"";
        std::string rep = std::string(cvar) + " \"1\"";
        size_t pos = cfgText.find(pat);
        if (pos != std::string::npos) {
            cfgText.replace(pos, pat.size(), rep);
            dirty = true;
        }
    };
    if (hadLegacyMuzzle && trim(origMuzzle) == "1") healZeroCvar("muzzleflash_light");
    if (hadBoostOnDisk || hadLegacyMuzzle) {
        healZeroCvar("muzzleflash_light");
        healZeroCvar("r_shadows");
        healZeroCvar("r_shadowrendertotexture");
        healZeroCvar("r_dynamic");
    }
    if (dirty) writeFileAtomic(configPath, cfgText, 0644, nullptr);
}

}  // namespace

bool applyGameBoostPreset(const std::string& installDir, GameBoostPreset preset, std::string* err) {
    std::string cfgDir = findSourceBoostCfgDir(installDir);
    if (cfgDir.empty()) {
        if (err) *err = "no Source VR mod cfg directory found in " + installDir;
        return false;
    }
    std::string boostPath        = joinPath(cfgDir, "sf_vr_boost.cfg");
    std::string autoexecPath     = joinPath(cfgDir, "autoexec.cfg");
    std::string gameCfgPath      = joinPath(cfgDir, "game.cfg");
    std::string mobilePath       = joinPath(cfgDir, "mobile.cfg");
    std::string mobileOrigPath   = joinPath(cfgDir, "mobile.cfg.orig");
    std::string configPath       = joinPath(cfgDir, "config.cfg");
    std::string configBackupPath = joinPath(cfgDir, ".sf_vr_config_vars.orig");
    std::string muzzleOrigPath   = joinPath(cfgDir, ".sf_vr_muzzle.orig");
    bool hadBoostOnDisk          = isFile(boostPath);

    if (preset != GameBoostPreset::Off) {
        backupSourceConfigCvarsIfNeeded(configPath, configBackupPath, hadBoostOnDisk);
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
    restoreSourceConfigCvars(configPath, configBackupPath, muzzleOrigPath, hadBoostOnDisk);
    return true;
}

bool applyGameBoostFiles(const std::string& installDir, bool enable, std::string* err) {
    return applyGameBoostPreset(installDir, enable ? GameBoostPreset::Balanced : GameBoostPreset::Off, err);
}

std::string verifySourceInstallDirStock(const std::string& installDir) {
    std::string cfgDir = findSourceBoostCfgDir(installDir);
    if (cfgDir.empty()) return "";
    std::string modDir = dirName(cfgDir);
    std::vector<std::string> leftovers;
    if (isFile(joinPath(cfgDir, "sf_vr_boost.cfg"))) leftovers.push_back("sf_vr_boost.cfg present");
    if (isFile(joinPath(cfgDir, "mobile.cfg.orig"))) leftovers.push_back("mobile.cfg.orig present");
    if (isFile(joinPath(cfgDir, ".sf_vr_config_vars.orig"))) leftovers.push_back(".sf_vr_config_vars.orig present");
    if (isFile(joinPath(cfgDir, ".sf_vr_muzzle.orig"))) leftovers.push_back(".sf_vr_muzzle.orig present");
    if (isDir(joinPath(joinPath(modDir, "custom"), "sf_vr_boost"))) leftovers.push_back("custom/sf_vr_boost present");
    std::string dxOv;
    if (readFile(joinPath(modDir, "dxsupport_override.cfg"), dxOv) &&
        dxOv.find(kManagedDxSupportMarker) != std::string::npos) {
        leftovers.push_back("managed dxsupport_override.cfg present");
    }
    for (const char* f : {"autoexec.cfg", "game.cfg", "mobile.cfg"}) {
        std::string t;
        if (readFile(joinPath(cfgDir, f), t) && t.find("sf_vr_boost.cfg") != std::string::npos) {
            leftovers.push_back(std::string(f) + " still references sf_vr_boost.cfg");
        }
    }
    std::string out;
    for (size_t i = 0; i < leftovers.size(); ++i) {
        if (i) out += "; ";
        out += leftovers[i];
    }
    return out;
}

}  // namespace sfhud
