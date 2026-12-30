// Opt-in privacy-scrubbed bug report & diagnostic bundle collector for SRL (sf_vr_hud).
//
// Design invariants:
//   1. Explicitly OFF on every app startup (never auto-resumed across restarts).
//   2. Hard 5-minute (300 s) active collection ceiling.
//   3. Crash-resilient & self-healing: streams scrubbed 1 Hz telemetry + per-PID /proc snapshots
//      into `<sharedHost>/bugreport_active/`; if sf_vr_hud, vrcompositor, or SteamOS crashes/reboots
//      mid-collection, the next startup keeps collection OFF, packages `*-recovered.zip` into
//      `~/Downloads`, and removes `bugreport_active/`.
//   4. Privacy-first: dynamically discovers and scrubs SteamID64, Steam3, AccountID, AccountName,
//      PersonaName, non-default home paths, emails, MACs, non-loopback IPs, hardware serials, and
//      tokens/cookies/keys before writing any archive entry. Never collects raw core memory dumps
//      or credential files.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "model.h"

namespace sfhud {

inline constexpr int kBugReportMaxDurationSec = 300;  // 5 minutes hard ceiling
inline constexpr double kBugReportMaxDurationMs = 300000.0;
inline constexpr double kBugReportSamplePeriodMs = 1000.0;

struct ScrubStats {
    uint32_t steamIds = 0;
    uint32_t userNames = 0;
    uint32_t paths = 0;
    uint32_t emails = 0;
    uint32_t ips = 0;
    uint32_t macs = 0;
    uint32_t serials = 0;
    uint32_t secrets = 0;

    uint32_t total() const {
        return steamIds + userNames + paths + emails + ips + macs + serials + secrets;
    }
};

class PrivacyScrubber {
public:
    static PrivacyScrubber fromSteamEnvironment(const HudPaths& paths);

    void addKnownSteamId64(uint64_t steamId64);
    void addKnownAccountId(uint32_t accountId);
    void addKnownSensitiveName(const std::string& name);
    void addSensitiveHomePath(const std::string& path);
    void addKnownHardwareId(const std::string& hwId);

    std::string scrub(const std::string& input, ScrubStats* stats = nullptr) const;

private:
    std::vector<std::string> steamIds64_;
    std::vector<std::string> accountIds_;
    std::vector<std::string> sensitiveNames_;
    std::vector<std::string> homePaths_;
    std::vector<std::string> hardwareIds_;
};

class ZipWriter {
public:
    void addFile(const std::string& archivePath, const std::string& content, uint64_t mtimeEpoch = 0);
    size_t fileCount() const { return entries_.size(); }
    bool writeToFile(const std::string& zipPath, size_t* outBytes = nullptr, std::string* err = nullptr) const;

private:
    struct Entry {
        std::string name;
        std::string rawData;
        uint64_t mtimeEpoch = 0;
    };
    std::vector<Entry> entries_;
};

// Reads & decompresses entries from a .zip created by ZipWriter (used by tests & verification).
bool readZipArchiveEntries(const std::string& zipPath, std::map<std::string, std::string>& outEntries,
                           std::string* err = nullptr);

struct BugReportSessionMeta {
    uint32_t schema = 1;
    uint64_t startedEpoch = 0;
    uint64_t deadlineEpoch = 0;
    int32_t ownerPid = 0;
    std::string bootId;
    uint32_t selectedAppId = 0;
    uint32_t initialActiveAppId = 0;
    std::string appVersion;
};

struct BugReportSamplePoint {
    double tElapsedSec = 0.0;
    uint64_t wallEpoch = 0;
    uint32_t activeAppId = 0;
    uint32_t activePid = 0;
    uint32_t flatAppId = 0;
    double fps = 0.0;
    double reprojPct = 0.0;
    uint32_t drops = 0;
    double appGpuMs = 0.0;
    double layerEndframeMs = 0.0;
    std::string layerMode;
    uint64_t vrsSelected = 0;
    double vphW = 0.0;
    double gpuW = 0.0;
    double cpuW = 0.0;
    double npuW = 0.0;
    double gpuMhz = 0.0;
    double gpuTempC = 0.0;
    double fanRpm = 0.0;
    bool eyetrackActive = false;
    uint32_t calibEpoch = 0;
};

struct BugReportBuildOptions {
    HudPaths paths;
    std::string reason = "manual_stop";  // manual_stop | auto_5min_limit | crash_recovered | app_shutdown | cli_snapshot
    std::string appVersion;
    uint32_t selectedAppId = 0;
    uint32_t activeAppId = 0;
    uint32_t activePid = 0;
    uint32_t flatAppId = 0;
    uint64_t startedEpoch = 0;
    uint64_t stoppedEpoch = 0;
    std::string origBootId;
    std::string outputZipOverride;
    std::string procRoot = "/proc";
    bool skipSystemCommands = false;
};

struct BugReportResult {
    bool ok = false;
    bool recovered = false;
    bool bootIdChanged = false;
    std::string zipPath;
    size_t zipBytes = 0;
    size_t fileCount = 0;
    uint64_t durationSec = 0;
    ScrubStats scrubStats{};
    std::string error;
};

std::string readCurrentBootId(const std::string& procRoot = "/proc");

bool startBugReportSession(const HudPaths& paths, uint32_t selectedAppId, uint32_t activeAppId,
                           const std::string& appVersion, BugReportSessionMeta& outMeta,
                           std::string* err = nullptr, const std::string& procRoot = "/proc");
bool readBugReportSession(const HudPaths& paths, BugReportSessionMeta& outMeta);
bool appendBugReportSample(const HudPaths& paths, const BugReportSamplePoint& pt);
bool captureBugReportProcessSnapshot(const HudPaths& paths, const PrivacyScrubber& scrubber,
                                     uint32_t appid, uint32_t pid, const std::string& procRoot = "/proc");
void cleanupBugReportStaging(const HudPaths& paths);

BugReportResult finalizeBugReportZip(const BugReportBuildOptions& opts);

}  // namespace sfhud
