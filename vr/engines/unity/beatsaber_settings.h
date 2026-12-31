// Beat Saber (AppID 620980) Proton LocalLow `settings.ini` adapter.
// Isolated under `vr/engines/unity/` so generic SRL layers and non-Beat-Saber titles never couple
// to Beat Saber config paths. Preserves all unrelated user settings (audio, room, controllers) and
// guarantees 100% stock restoration via per-key backup (`settings.ini.srl_backup`) + `--verify-stock`.
#pragma once

#include <cstdint>
#include <string>

#include "source_boost.h"

namespace sfhud {

inline constexpr uint32_t kBeatSaberAppId = 620980u;

// Locates Beat Saber's `settings.ini` inside the Proton compatdata prefix (`steamRoot` or sibling of `installDir`).
std::string findBeatSaberSettingsIni(const std::string& steamRoot, const std::string& installDir);

// Detects whether Beat Saber's SRL settings boost is currently active on disk (`Off`, `Perf`, or `Quality`).
GameBoostPreset detectBeatSaberBoostPresetOnDisk(const std::string& steamRoot, const std::string& installDir);

// Togglable Beat Saber config boost (`Off`, `Perf`, `Quality`):
//   - `Perf` / `Quality`: backs up pre-SRL stock values once into `settings.ini.srl_backup` (appending any newly
//     managed keys incrementally if an older backup exists) and writes `quality.vr_resolution_scale=1`,
//     `quality.menu_vr_resolution_scale_multiplier=1`, `quality.mirror=off`, and `quality.anti_aliasing_level=1`
//     (`Perf`, MSAA OFF for 4x4 VRS — shared by Performance & Balanced presets) or `2` (`Quality`, 2x MSAA).
//   - `Off`: restores the exact backed-up values for those 4 keys (preserving user audio/room/controller edits)
//     and removes `settings.ini.srl_backup`.
bool applyBeatSaberBoostPreset(const std::string& steamRoot, const std::string& installDir,
                               GameBoostPreset preset, std::string* err = nullptr);

bool applyBeatSaberSettings(const std::string& steamRoot, const std::string& installDir,
                            bool enable, std::string* err = nullptr, int antiAliasingLevel = 1);

// Returns empty string when 100% stock (no active `settings.ini.srl_backup`), or diagnostic detail otherwise.
std::string verifyBeatSaberSettingsStock(const std::string& steamRoot, const std::string& installDir);

// Reads raw `settings.ini.srl_backup` text before unlinking (used when disabling SRL while Beat Saber is open
// so `HudApp` can re-assert stock keys once `Beat Saber.exe` flushes `settings.ini` on `OnApplicationQuit`).
std::string captureBeatSaberBackupText(const std::string& steamRoot, const std::string& installDir);
bool restoreBeatSaberFromBackupText(const std::string& steamRoot, const std::string& installDir,
                                    const std::string& backupText);

}  // namespace sfhud
