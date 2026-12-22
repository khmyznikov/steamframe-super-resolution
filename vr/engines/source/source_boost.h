// Source Engine VR Mod (e.g. Half-Life 2: VR Mod, AppID 658920) configuration & VPK water adapter.
// Isolated from generic VR HUD / OpenXR / OpenVR layers so non-Source titles never couple to Source files.
#pragma once

#include <string>

namespace sfhud {

enum class GameBoostPreset : int {
    Off      = 0,
    Perf     = 1,
    Balanced = 2,
    Quality  = 3,
};

const char* gameBoostPresetId(GameBoostPreset p);
const char* gameBoostPresetLabel(GameBoostPreset p);
GameBoostPreset parseGameBoostPreset(const std::string& s, GameBoostPreset fallback = GameBoostPreset::Balanced);

std::string findSourceBoostCfgDir(const std::string& installDir);
bool isGameBoostAppliedOnDisk(const std::string& installDir);
GameBoostPreset detectGameBoostPresetOnDisk(const std::string& installDir);
bool applyGameBoostPreset(const std::string& installDir, GameBoostPreset preset, std::string* err = nullptr);
bool applyGameBoostFiles(const std::string& installDir, bool enable, std::string* err = nullptr);

// Verifies that no managed Source boost artifacts remain in installDir (returns empty string if clean, or detail).
std::string verifySourceInstallDirStock(const std::string& installDir);

}  // namespace sfhud
