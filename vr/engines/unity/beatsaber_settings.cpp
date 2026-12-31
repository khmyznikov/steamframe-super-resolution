#include "beatsaber_settings.h"

#include <cstring>
#include <unistd.h>
#include <vector>

#include "util.h"

namespace sfhud {

namespace {

static constexpr const char* kRelCompatSettings =
    "compatdata/620980/pfx/drive_c/users/steamuser/AppData/LocalLow/Hyperbolic Magnetism/Beat Saber/settings.ini";
static constexpr const char* kBackupSuffix = ".srl_backup";

struct ManagedKeySpec {
    const char* key;
    const char* srlValue;
};

static constexpr ManagedKeySpec kManagedKeys[] = {
    {"quality.vr_resolution_scale", "1"},
    {"quality.menu_vr_resolution_scale_multiplier", "1"},
    {"quality.anti_aliasing_level", "1"},
    {"quality.mirror", "off"},
};
static constexpr size_t kManagedKeyCount = sizeof(kManagedKeys) / sizeof(kManagedKeys[0]);

struct SavedKeyState {
    bool recorded = false;
    bool present = false;
    std::string value;
};

std::vector<std::string> candidateSettingsPaths(const std::string& steamRoot, const std::string& installDir) {
    std::vector<std::string> out;
    if (!installDir.empty()) {
        std::string trimmed = installDir;
        while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
        // `<steamapps>/common/Beat Saber` -> `<steamapps>/compatdata/620980/...`
        std::string steamappsDir = dirName(dirName(trimmed));
        if (!steamappsDir.empty()) {
            out.push_back(joinPath(steamappsDir, kRelCompatSettings));
        }
    }
    if (!steamRoot.empty()) {
        std::string cand = joinPath(joinPath(steamRoot, "steamapps"), kRelCompatSettings);
        if (out.empty() || out.front() != cand) out.push_back(cand);
    }
    return out;
}

bool matchKeyLine(const std::string& rawLine, const char* key, std::string* outVal) {
    std::string s = rawLine;
    if (!s.empty() && s.back() == '\r') s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    size_t klen = std::strlen(key);
    if (i + klen >= s.size() || s.compare(i, klen, key) != 0) return false;
    size_t eq = i + klen;
    while (eq < s.size() && (s[eq] == ' ' || s[eq] == '\t')) ++eq;
    if (eq >= s.size() || s[eq] != '=') return false;
    if (outVal) *outVal = s.substr(eq + 1);
    return true;
}

std::string detectNewline(const std::string& content) {
    return (content.find("\r\n") != std::string::npos) ? "\r\n" : "\n";
}

std::string rewriteManagedKeys(const std::string& content, const SavedKeyState desired[kManagedKeyCount]) {
    const std::string nl = detectNewline(content);
    const bool trailingNewline = content.empty() || content.back() == '\n';
    std::vector<std::string> lines = split(content, '\n');
    if (!content.empty() && content.back() == '\n' && !lines.empty() && lines.back().empty()) {
        lines.pop_back();
    }

    bool seen[kManagedKeyCount] = {};
    std::string out;
    out.reserve(content.size() + 128);

    for (size_t li = 0; li < lines.size(); ++li) {
        std::string line = lines[li];
        if (!line.empty() && line.back() == '\r') line.pop_back();

        int matchedIdx = -1;
        for (size_t k = 0; k < kManagedKeyCount; ++k) {
            if (matchKeyLine(line, kManagedKeys[k].key, nullptr)) {
                matchedIdx = static_cast<int>(k);
                break;
            }
        }
        if (matchedIdx >= 0) {
            size_t k = static_cast<size_t>(matchedIdx);
            if (seen[k]) continue;  // deduplicate if repeated
            seen[k] = true;
            if (!desired[k].present) {
                continue;  // key was originally absent before SRL touched settings.ini
            }
            out += kManagedKeys[k].key;
            out += "=";
            out += desired[k].value;
            out += nl;
            continue;
        }
        out += line;
        if (li + 1 < lines.size() || trailingNewline) out += nl;
    }

    for (size_t k = 0; k < kManagedKeyCount; ++k) {
        if (!seen[k] && desired[k].present) {
            if (!out.empty() && out.back() != '\n') out += nl;
            out += kManagedKeys[k].key;
            out += "=";
            out += desired[k].value;
            out += nl;
        }
    }
    return out;
}

std::string serializeBackup(const SavedKeyState orig[kManagedKeyCount]) {
    std::string out = "# Managed by sf_vr_hud (Beat Saber stock backup)\n";
    for (size_t k = 0; k < kManagedKeyCount; ++k) {
        if (orig[k].present) {
            out += "present.";
            out += kManagedKeys[k].key;
            out += "=";
            out += orig[k].value;
            out += "\n";
        } else {
            out += "absent.";
            out += kManagedKeys[k].key;
            out += "=1\n";
        }
    }
    return out;
}

bool parseBackup(const std::string& text, SavedKeyState orig[kManagedKeyCount]) {
    bool anyParsed = false;
    for (size_t k = 0; k < kManagedKeyCount; ++k) orig[k] = SavedKeyState{};
    for (std::string line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        for (size_t k = 0; k < kManagedKeyCount; ++k) {
            std::string pKey = std::string("present.") + kManagedKeys[k].key;
            std::string aKey = std::string("absent.") + kManagedKeys[k].key;
            std::string val;
            if (matchKeyLine(line, pKey.c_str(), &val)) {
                orig[k].recorded = true;
                orig[k].present = true;
                orig[k].value = val;
                anyParsed = true;
            } else if (matchKeyLine(line, aKey.c_str(), &val)) {
                orig[k].recorded = true;
                orig[k].present = false;
                orig[k].value.clear();
                anyParsed = true;
            }
        }
    }
    return anyParsed;
}

}  // namespace

std::string findBeatSaberSettingsIni(const std::string& steamRoot, const std::string& installDir) {
    for (const std::string& cand : candidateSettingsPaths(steamRoot, installDir)) {
        if (isFile(cand)) return cand;
    }
    return "";
}

GameBoostPreset detectBeatSaberBoostPresetOnDisk(const std::string& steamRoot, const std::string& installDir) {
    for (const std::string& iniCand : candidateSettingsPaths(steamRoot, installDir)) {
        if (!isFile(iniCand + kBackupSuffix)) continue;
        std::string cur;
        if (readFile(iniCand, cur)) {
            for (const std::string& rawLine : split(cur, '\n')) {
                std::string val;
                if (matchKeyLine(rawLine, "quality.anti_aliasing_level", &val)) {
                    long aa = 1;
                    if (parseInt(trim(val), aa) && aa >= 2) return GameBoostPreset::Balanced;
                    return GameBoostPreset::Perf;
                }
            }
        }
        return GameBoostPreset::Perf;
    }
    return GameBoostPreset::Off;
}

bool applyBeatSaberBoostPreset(const std::string& steamRoot, const std::string& installDir,
                               GameBoostPreset preset, std::string* err) {
    if (preset != GameBoostPreset::Off) {
        std::string iniPath = findBeatSaberSettingsIni(steamRoot, installDir);
        if (iniPath.empty()) return true;  // First launch before Proton prefix created settings.ini

        std::string cur;
        if (!readFile(iniPath, cur)) {
            if (err) *err = "failed reading Beat Saber settings.ini";
            return false;
        }

        std::string backupPath = iniPath + kBackupSuffix;
        SavedKeyState orig[kManagedKeyCount]{};
        bool hadBackup = false;
        if (isFile(backupPath)) {
            std::string btxt;
            if (readFile(backupPath, btxt)) {
                hadBackup = parseBackup(btxt, orig);
            }
        }
        bool needBackupWrite = !hadBackup;
        for (size_t k = 0; k < kManagedKeyCount; ++k) {
            if (orig[k].recorded) continue;
            needBackupWrite = true;
            orig[k].recorded = true;
            for (const std::string& rawLine : split(cur, '\n')) {
                std::string val;
                if (matchKeyLine(rawLine, kManagedKeys[k].key, &val)) {
                    orig[k].present = true;
                    orig[k].value = val;
                    break;
                }
            }
        }
        if (needBackupWrite && !writeFileAtomic(backupPath, serializeBackup(orig), 0644, err)) {
            return false;
        }

        const int clampedAa = (preset == GameBoostPreset::Perf) ? 1 : 2;
        SavedKeyState target[kManagedKeyCount]{};
        for (size_t k = 0; k < kManagedKeyCount; ++k) {
            target[k].recorded = true;
            target[k].present = true;
            if (std::strcmp(kManagedKeys[k].key, "quality.anti_aliasing_level") == 0) {
                target[k].value = std::to_string(clampedAa);
            } else {
                target[k].value = kManagedKeys[k].srlValue;
            }
        }
        std::string updated = rewriteManagedKeys(cur, target);
        if (updated == cur) return true;
        return writeFileAtomic(iniPath, updated, 0644, err);
    }

    for (const std::string& iniCand : candidateSettingsPaths(steamRoot, installDir)) {
        std::string backupPath = iniCand + kBackupSuffix;
        if (!isFile(backupPath)) continue;

        std::string btxt;
        SavedKeyState orig[kManagedKeyCount]{};
        if (readFile(backupPath, btxt) && parseBackup(btxt, orig) && isFile(iniCand)) {
            std::string cur;
            if (readFile(iniCand, cur)) {
                for (size_t k = 0; k < kManagedKeyCount; ++k) {
                    if (!orig[k].recorded) {
                        for (const std::string& rawLine : split(cur, '\n')) {
                            std::string val;
                            if (matchKeyLine(rawLine, kManagedKeys[k].key, &val)) {
                                orig[k].present = true;
                                orig[k].value = val;
                                break;
                            }
                        }
                    }
                }
                std::string restored = rewriteManagedKeys(cur, orig);
                if (restored != cur && !writeFileAtomic(iniCand, restored, 0644, err)) {
                    return false;
                }
            }
        }
        unlink(backupPath.c_str());
    }
    return true;
}

bool applyBeatSaberSettings(const std::string& steamRoot, const std::string& installDir,
                            bool enable, std::string* err, int antiAliasingLevel) {
    if (!enable) return applyBeatSaberBoostPreset(steamRoot, installDir, GameBoostPreset::Off, err);
    GameBoostPreset preset = (antiAliasingLevel >= 2) ? GameBoostPreset::Balanced : GameBoostPreset::Perf;
    return applyBeatSaberBoostPreset(steamRoot, installDir, preset, err);
}

std::string verifyBeatSaberSettingsStock(const std::string& steamRoot, const std::string& installDir) {
    for (const std::string& iniCand : candidateSettingsPaths(steamRoot, installDir)) {
        std::string backupPath = iniCand + kBackupSuffix;
        if (isFile(backupPath)) {
            return "unrestored Beat Saber SRL settings backup (" + backupPath + ")";
        }
    }
    return "";
}

std::string captureBeatSaberBackupText(const std::string& steamRoot, const std::string& installDir) {
    for (const std::string& iniCand : candidateSettingsPaths(steamRoot, installDir)) {
        std::string backupPath = iniCand + kBackupSuffix;
        std::string text;
        if (isFile(backupPath) && readFile(backupPath, text) && !text.empty()) {
            return text;
        }
    }
    return "";
}

bool restoreBeatSaberFromBackupText(const std::string& steamRoot, const std::string& installDir,
                                    const std::string& backupText) {
    SavedKeyState orig[kManagedKeyCount]{};
    if (!parseBackup(backupText, orig)) return false;
    std::string iniPath = findBeatSaberSettingsIni(steamRoot, installDir);
    if (iniPath.empty()) return true;
    std::string cur;
    if (!readFile(iniPath, cur)) return false;
    for (size_t k = 0; k < kManagedKeyCount; ++k) {
        if (!orig[k].recorded) {
            for (const std::string& rawLine : split(cur, '\n')) {
                std::string val;
                if (matchKeyLine(rawLine, kManagedKeys[k].key, &val)) {
                    orig[k].present = true;
                    orig[k].value = val;
                    break;
                }
            }
        }
    }
    std::string restored = rewriteManagedKeys(cur, orig);
    if (restored == cur) return true;
    return writeFileAtomic(iniPath, restored, 0644, nullptr);
}

}  // namespace sfhud
